#include <ctype.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <array>
#include <deque>
#include <filesystem>
#include <forward_list>
#include <phosg/Encoding.hh>
#include <phosg/Filesystem.hh>
#include <phosg/Random.hh>
#include <phosg/Strings.hh>
#include <phosg/Tools.hh>
#include <unordered_map>
#include <utility>

#include "ExpressionFunctions.hh"
#include "X86Emulator.hh"

namespace ResourceDASM {

// TODO: Some opcodes do not use resolve_mem_ea to compute memory addresses. Those that don't need to handle the case
// where the override segment is set to FS, since (on Windows at least) that segment is not the same as the others.

static bool can_encode_as_int8(int64_t value) {
  uint32_t masked = (value & 0xFFFFFF80);
  return (masked == 0xFFFFFF80) || (masked == 0);
}

static bool can_encode_as_int16(int64_t value) {
  uint32_t masked = (value & 0xFFFF8000);
  return (masked == 0xFFFF8000) || (masked == 0);
}

const char* X86Emulator::name_for_segment(Segment segment) {
  switch (segment) {
    case Segment::NONE:
      return nullptr;
    case Segment::CS:
      return "cs";
    case Segment::DS:
      return "ds";
    case Segment::ES:
      return "es";
    case Segment::FS:
      return "fs";
    case Segment::GS:
      return "gs";
    case Segment::SS:
      return "ss";
    default:
      throw std::logic_error("Invalid segment");
  }
}

uint8_t X86Emulator::DisassemblyState::standard_operand_size() const {
  return (this->opcode & 1) ? (this->overrides.operand_size ? 16 : 32) : 8;
}

std::string X86Emulator::DisassemblyState::annotation_for_rm_ea(
    const DecodedRM& rm, int64_t operand_size, uint8_t flags) const {
  if (this->emu && rm.has_mem_ref()) {
    uint32_t addr = this->emu->resolve_mem_ea(rm);

    std::vector<std::string> tokens;
    if (!(flags & RMF::SUPPRESS_ADDRESS_TOKEN)) {
      if (operand_size > 0) {
        std::string value_str;
        try {
          if (operand_size == 8) {
            value_str = std::format("0x{:02X}", this->emu->mem->read_u8(addr));
          } else if (operand_size == 16) {
            value_str = std::format("0x{:04X}", this->emu->mem->read_u16l(addr));
          } else if (operand_size == 32) {
            value_str = std::format("0x{:08X}", this->emu->mem->read_u32l(addr));
          } else if (operand_size == 64) {
            value_str = std::format("0x{:016X}", this->emu->mem->read_u64l(addr));
          } else {
            value_str = "DATA:" + phosg::format_data_string(this->emu->mem->read(addr, operand_size >> 3), phosg::FormatDataStringFlags::HEX_ONLY);
          }
        } catch (const std::exception& e) {
          value_str = std::format("(unreadable: {})", e.what());
        }
        tokens.emplace_back(std::format("[0x{:08X}]={}", addr, value_str));
      } else if (operand_size == 0) {
        tokens.emplace_back(std::format("[0x{:08X}]", addr));
      }
    }

    if (this->labels) {
      for (auto label_its = labels->equal_range(addr); label_its.first != label_its.second; label_its.first++) {
        tokens.emplace_back("label " + label_its.first->second);
      }
    }

    if (!tokens.empty()) {
      return " /* " + phosg::join(tokens, ", ") + " */";
    } else {
      return "";
    }

  } else {
    return "";
  }
}

std::string X86Emulator::DisassemblyState::rm_ea_str(const DecodedRM& rm, uint8_t operand_size, uint8_t flags) const {
  return rm.ea_str(operand_size, flags, this->overrides.segment) + this->annotation_for_rm_ea(rm, operand_size, flags);
}

std::string X86Emulator::DisassemblyState::rm_non_ea_str(const DecodedRM& rm, uint8_t operand_size, uint8_t flags) const {
  return rm.non_ea_str(operand_size, flags);
}

std::string X86Emulator::DisassemblyState::rm_str(const DecodedRM& rm, uint8_t operand_size, uint8_t flags) const {
  return this->rm_str(rm, operand_size, operand_size, flags);
}

std::string X86Emulator::DisassemblyState::rm_str(
    const DecodedRM& rm, uint8_t ea_operand_size, uint8_t non_ea_operand_size, uint8_t flags) const {
  std::string ea_str = this->rm_ea_str(rm, ea_operand_size, flags);
  std::string non_ea_str = this->rm_non_ea_str(rm, non_ea_operand_size, flags);
  return (flags & RMF::EA_FIRST) ? (ea_str + ", " + non_ea_str) : (non_ea_str + ", " + ea_str);
}

static uint32_t get_operand(phosg::StringReader& r, uint8_t operand_size) {
  if (operand_size == 8) {
    return r.get_u8();
  } else if (operand_size == 16) {
    return r.get_u16l();
  } else if (operand_size == 32) {
    return r.get_u32l();
  } else {
    throw std::logic_error("Invalid operand size in get_operand");
  }
}

static const std::array<const char* const, 0x10> name_for_condition_code = {
    "o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "pe", "po", "l", "ge", "le", "g"};

X86Emulator::Regs::XMMReg::XMMReg() {
  this->u64[0] = 0;
  this->u64[1] = 0;
}

X86Emulator::Regs::XMMReg::XMMReg(uint32_t v) {
  this->u32[0] = v;
  this->u32[1] = 0;
  this->u32[2] = 0;
  this->u32[3] = 0;
}

X86Emulator::Regs::XMMReg::XMMReg(uint64_t v) {
  this->u64[0] = v;
  this->u64[1] = 0;
}

X86Emulator::Regs::XMMReg& X86Emulator::Regs::XMMReg::operator=(uint32_t v) {
  this->u32[0] = v;
  this->u32[1] = 0;
  this->u32[2] = 0;
  this->u32[3] = 0;
  return *this;
}

X86Emulator::Regs::XMMReg& X86Emulator::Regs::XMMReg::operator=(uint64_t v) {
  this->u64[0] = v;
  this->u64[1] = 0;
  return *this;
}

X86Emulator::Regs::XMMReg::operator uint32_t() const {
  return this->u32[0];
}

X86Emulator::Regs::XMMReg::operator uint64_t() const {
  return this->u64[0];
}

X86Emulator::Regs::Regs() {
  for (size_t x = 0; x < 8; x++) {
    this->regs[x].u = 0;
  }
  for (size_t x = 0; x < 8; x++) {
    this->xmm[x].u64[0] = 0;
    this->xmm[x].u64[1] = 0;
  }
  // Default flags:
  // 0x00200000 (bit 21) = able to use cpuid instruction
  // 0x00000200 (bit 9) = interrupts enabled
  // 0x00000002 (bit 1) = reserved, but apparently always set in EFLAGS
  this->eflags = 0x00200202;
  this->eip = 0;
}

void X86Emulator::Regs::set_by_name(const std::string& reg_name, uint32_t value) {
  std::string lower_name = phosg::tolower(reg_name);
  if (lower_name == "al") {
    this->w_al(value);
  } else if (lower_name == "cl") {
    this->w_cl(value);
  } else if (lower_name == "dl") {
    this->w_dl(value);
  } else if (lower_name == "bl") {
    this->w_bl(value);
  } else if (lower_name == "ah") {
    this->w_ah(value);
  } else if (lower_name == "ch") {
    this->w_ch(value);
  } else if (lower_name == "dh") {
    this->w_dh(value);
  } else if (lower_name == "bh") {
    this->w_bh(value);

  } else if (lower_name == "ax") {
    this->w_ax(value);
  } else if (lower_name == "cx") {
    this->w_cx(value);
  } else if (lower_name == "dx") {
    this->w_dx(value);
  } else if (lower_name == "bx") {
    this->w_bx(value);
  } else if (lower_name == "sp") {
    this->w_sp(value);
  } else if (lower_name == "bp") {
    this->w_bp(value);
  } else if (lower_name == "si") {
    this->w_si(value);
  } else if (lower_name == "di") {
    this->w_di(value);

  } else if (lower_name == "eax") {
    this->w_eax(value);
  } else if (lower_name == "ecx") {
    this->w_ecx(value);
  } else if (lower_name == "edx") {
    this->w_edx(value);
  } else if (lower_name == "ebx") {
    this->w_ebx(value);
  } else if (lower_name == "esp") {
    this->w_esp(value);
  } else if (lower_name == "ebp") {
    this->w_ebp(value);
  } else if (lower_name == "esi") {
    this->w_esi(value);
  } else if (lower_name == "edi") {
    this->w_edi(value);

  } else if (lower_name == "eflags") {
    this->eflags = value;
  } else {
    throw std::invalid_argument("Unknown x86 register");
  }
}

uint8_t& X86Emulator::Regs::reg8(uint8_t which) {
  if (which & ~7) {
    throw std::logic_error("Invalid register index");
  }
  if (which & 4) {
    return this->regs[which & 3].u8.h;
  } else {
    return this->regs[which].u8.l;
  }
}

phosg::le_uint16_t& X86Emulator::Regs::reg16(uint8_t which) {
  if (which & ~7) {
    throw std::logic_error("Invalid register index");
  }
  return this->regs[which].u16;
}

phosg::le_uint32_t& X86Emulator::Regs::reg32(uint8_t which) {
  if (which & ~7) {
    throw std::logic_error("Invalid register index");
  }
  return this->regs[which].u;
}

const uint8_t& X86Emulator::Regs::reg8(uint8_t which) const {
  return const_cast<Regs*>(this)->reg8(which);
}
const phosg::le_uint16_t& X86Emulator::Regs::reg16(uint8_t which) const {
  return const_cast<Regs*>(this)->reg16(which);
}
const phosg::le_uint32_t& X86Emulator::Regs::reg32(uint8_t which) const {
  return const_cast<Regs*>(this)->reg32(which);
}

phosg::le_uint32_t& X86Emulator::Regs::xmm32(uint8_t which) {
  if (which & ~7) {
    throw std::logic_error("Invalid register index");
  }
  return this->xmm[which].u32[0];
}

phosg::le_uint64_t& X86Emulator::Regs::xmm64(uint8_t which) {
  if (which & ~7) {
    throw std::logic_error("Invalid register index");
  }
  return this->xmm[which].u64[0];
}

X86Emulator::Regs::XMMReg& X86Emulator::Regs::xmm128(uint8_t which) {
  if (which & ~7) {
    throw std::logic_error("Invalid register index");
  }
  return this->xmm[which];
}

const phosg::le_uint32_t& X86Emulator::Regs::xmm32(uint8_t which) const {
  return const_cast<Regs*>(this)->xmm32(which);
}
const phosg::le_uint64_t& X86Emulator::Regs::xmm64(uint8_t which) const {
  return const_cast<Regs*>(this)->xmm64(which);
}
const X86Emulator::Regs::XMMReg& X86Emulator::Regs::xmm128(uint8_t which) const {
  return const_cast<Regs*>(this)->xmm128(which);
}

uint32_t X86Emulator::Regs::read(uint8_t which, uint8_t size) const {
  if (size == 8) {
    return this->reg8(which);
  } else if (size == 16) {
    return this->reg16(which);
  } else if (size == 32) {
    return this->reg32(which);
  } else {
    throw std::logic_error("Invalid operand size");
  }
}

X86Emulator::Regs::XMMReg X86Emulator::Regs::read_xmm(uint8_t which, uint8_t size) const {
  XMMReg ret = this->xmm128(which);
  if (size == 32) {
    ret.u64[1] = 0;
    ret.u64[0] &= 0xFFFFFFFF;
  } else if (size == 64) {
    ret.u64[1] = 0;
  } else if (size != 128) {
    throw std::logic_error("Invalid xmm access size");
  }
  return ret;
}

bool X86Emulator::Regs::read_flag(uint32_t mask) {
  return this->eflags & mask;
}

void X86Emulator::Regs::replace_flag(uint32_t mask, bool value) {
  this->eflags = (this->eflags & ~mask) | (value ? mask : 0);
}

std::string X86Emulator::Regs::flags_str(uint32_t flags) {
  std::string ret;
  ret += (flags & OF) ? 'o' : '-';
  ret += (flags & DF) ? 'd' : '-';
  ret += (flags & IF) ? 'i' : '-';
  ret += (flags & SF) ? 's' : '-';
  ret += (flags & ZF) ? 'z' : '-';
  ret += (flags & AF) ? 'a' : '-';
  ret += (flags & PF) ? 'p' : '-';
  ret += (flags & CF) ? 'c' : '-';
  return ret;
}

std::string X86Emulator::Regs::flags_str() const {
  return this->flags_str(this->eflags);
}

bool X86Emulator::Regs::check_condition(uint8_t cc) {
  switch (cc) {
    case 0x00: // o
    case 0x01: // no
      return this->read_flag(OF) != (cc & 1);
    case 0x02: // b/nae/c
    case 0x03: // nb/ae/nc
      return this->read_flag(CF) != (cc & 1);
    case 0x04: // z/e
    case 0x05: // nz/ne
      return this->read_flag(ZF) != (cc & 1);
    case 0x06: // be/na
    case 0x07: // nbe/a
      return (this->read_flag(CF) || this->read_flag(ZF)) != (cc & 1);
    case 0x08: // s
    case 0x09: // ns
      return this->read_flag(SF) != (cc & 1);
    case 0x0A: // p/pe
    case 0x0B: // np/po
      return this->read_flag(PF) != (cc & 1);
    case 0x0C: // l/nge
    case 0x0D: // nl/ge
      return (this->read_flag(SF) != this->read_flag(OF)) != (cc & 1);
    case 0x0E: // le/ng
    case 0x0F: // nle/g
      return (this->read_flag(ZF) || (this->read_flag(SF) != this->read_flag(OF))) != (cc & 1);
    default:
      throw std::logic_error("Invalid condition code");
  }
}

template <typename T>
  requires(std::is_unsigned_v<T>)
void X86Emulator::Regs::set_flags_integer_result(T res, uint32_t apply_mask) {
  if (apply_mask & SF) {
    // SF should be set if the result is negative
    this->replace_flag(SF, res & phosg::msb_for_type<T>);
  }
  if (apply_mask & ZF) {
    // ZF should be set if the result is zero
    this->replace_flag(ZF, (res == 0));
  }
  if (apply_mask & PF) {
    // PF should be set if the number of ones is even. However, x86's PF apparently only applies to the least-
    // significant byte of the result.
    bool pf = true;
    for (uint8_t v = res; v != 0; v >>= 1) {
      pf ^= (v & 1);
    }
    this->replace_flag(PF, pf);
  }
}

template <typename T>
  requires(std::is_unsigned_v<T>)
void X86Emulator::Regs::set_flags_bitwise_result(T res, uint32_t apply_mask) {
  this->set_flags_integer_result(res, apply_mask);
  if (apply_mask & OF) {
    this->replace_flag(OF, false);
  }
  if (apply_mask & CF) {
    this->replace_flag(CF, false);
  }
  // The manuals say that AF is undefined for bitwise operations (so it MAY be changed). We just leave it alone here.
}

template <typename T>
  requires(std::is_unsigned_v<T>)
T X86Emulator::Regs::set_flags_integer_add(T a, T b, uint32_t apply_mask) {
  T res = a + b;

  this->set_flags_integer_result(res, apply_mask);

  if (apply_mask & OF) {
    // OF should be set if the result overflows the destination location, as if the operation was signed. Equivalently,
    // OF should be set if a and b have the same sign and the result has the opposite sign (that is, the signed result
    // has overflowed).
    this->replace_flag(OF,
        ((a & phosg::msb_for_type<T>) == (b & phosg::msb_for_type<T>)) && ((a & phosg::msb_for_type<T>) != (res & phosg::msb_for_type<T>)));
  }
  if (apply_mask & CF) {
    // CF should be set if any nonzero bits were carried out, as if the operation was unsigned. This is equivalent to
    // the condition that the result is less than either input operand, because a full wrap-around cannot occur: the
    // maximum value that can be added to any other value is one less than would result in a full wrap-around.
    this->replace_flag(CF, (res < a) || (res < b));
  }
  if (apply_mask & AF) {
    // AF should be set if any nonzero bits were carried out of the lowest nybble. The logic here is similar to the CF
    // logic, but applies only to the lowest 4 bytes.
    this->replace_flag(AF, ((res & 0x0F) < (a & 0x0F)) || ((res & 0x0F) < (b & 0x0F)));
  }

  return res;
}

template <typename T>
  requires(std::is_unsigned_v<T>)
T X86Emulator::Regs::set_flags_integer_add_with_carry(T a, T b, uint32_t apply_mask) {
  // If CF is not set, this operation is the same as a normal add. The rest of this function will assume CF was set.
  if (!this->read_flag(Regs::CF)) {
    return this->set_flags_integer_add(a, b, apply_mask);
  }

  T res = a + b + 1;

  this->set_flags_integer_result(res, apply_mask);

  if (apply_mask & OF) {
    // The same rules as for add-without-carry apply here. The edge cases that seem like they should require special
    // treatment actually do not, because adding 1 moves the result away from any critical values, as shown below. So,
    // we can use the same rule - OF = ((a and b have same sign) and (res has opposite sign as a and b)).
    // a  b  c r  OF
    // 00 00 1 01 0 (0    + 0    + 1 == 1)
    // 00 7F 1 80 1 (0    + 127  + 1 != -128)
    // 00 80 1 81 0 (0    + -128 + 1 == -127)
    // 00 FF 1 00 0 (0    + -1   + 1 == 0)
    // 7F 7F 1 FF 1 (127  + 127  + 1 != -1)
    // 7F 80 1 00 0 (127  + -128 + 1 == 0)
    // 7F FF 1 7F 0 (127  + -1   + 1 == 127)
    // 80 80 1 01 1 (-128 + -128 + 1 != 1)
    // 80 FF 1 80 0 (-128 + -1   + 1 == -128)
    // FF FF 1 FF 0 (-1   + -1   + 1 == -1)
    this->replace_flag(OF,
        ((a & phosg::msb_for_type<T>) == (b & phosg::msb_for_type<T>)) && ((a & phosg::msb_for_type<T>) != (res & phosg::msb_for_type<T>)));
  }
  if (apply_mask & CF) {
    // CF should be set if any nonzero bits were carried out, as if the operation was unsigned. This is equivalent to
    // the condition that the result is less than or equal to either input operand, because at most exactly one full
    // wrap-around can occur, and the result must be greater than at least one of the input operands since CF was set.
    this->replace_flag(CF, (res <= a) || (res <= b));
  }
  if (apply_mask & AF) {
    // AF should be set if any nonzero bits were carried out of the lowest nybble. Similar reasoning as for CF applies
    // here (about why we use <=).
    this->replace_flag(AF, ((res & 0x0F) <= (a & 0x0F)) || ((res & 0x0F) <= (b & 0x0F)));
  }

  return res;
}

template <typename T>
  requires(std::is_unsigned_v<T>)
T X86Emulator::Regs::set_flags_integer_subtract(T a, T b, uint32_t apply_mask) {
  T res = a - b;

  this->set_flags_integer_result(res, apply_mask);

  if (apply_mask & OF) {
    // OF should be set if the result overflows the destination location, as if the operation was signed. Subtraction
    // overflow logic is harder to understand than for addition, but the resulting rule is just as simple. The
    // following observations apply:
    // - If the operands are the same sign, overflow cannot occur, because there is no way to get a result far enough
    //   away from the minuend.
    // - If the operands are different signs and the result is the opposite sign as the minuend, then overflow has
    //   occurred. (If the minuend is positive, then it should have increased; if it was negative, it should have
    //   decreased.)
    // The edge cases are described in the following table:
    // a  b  r  OF
    // 00 00 00 0 (0    - 0    == 0)     ++ + 0
    // 00 7F 81 0 (0    - 127  == -127)  ++ - 0
    // 00 80 80 1 (0    - -128 != -128)  +- - 1
    // 00 FF 01 0 (0    - -1   == 1)     +- + 0
    // 7F 00 7F 0 (127  - 0    == 127)   ++ + 0
    // 7F 7F 00 0 (127  - 127  == 0)     ++ + 0
    // 7F 80 FF 1 (127  - -128 != -1)    +- - 1
    // 7F FF 80 1 (127  - -1   != -128)  +- - 1
    // 80 00 80 0 (-128 - 0    == -128)  -+ - 0
    // 80 7F 01 1 (-128 - 127  != 1)     -+ + 1
    // 80 80 00 0 (-128 - -128 == 0)     -- + 0
    // 80 FF 81 0 (-128 - -1   == -127)  -- - 0
    // FF 00 FF 0 (-1   - 0    == -1)    -+ - 0
    // FF 7F 80 0 (-1   - 127  == -128)  -+ - 0
    // FF 80 7F 0 (-1   - -128 == 127)   -- + 0
    // FF FF 00 0 (-1   - -1   == 0)     -- + 0
    this->replace_flag(OF,
        ((a & phosg::msb_for_type<T>) != (b & phosg::msb_for_type<T>)) && ((a & phosg::msb_for_type<T>) != (res & phosg::msb_for_type<T>)));
  }
  if (apply_mask & CF) {
    // CF should be set if any nonzero bits were borrowed in, as if the operation was unsigned. This is equivalent to
    // the condition that the result is greater than the input minuend operand, because a full wrap-around cannot
    // occur: the maximum value that can be subtracted from any other value is one less than would result in a full
    // wrap-around.
    this->replace_flag(CF, (res > a));
  }
  if (apply_mask & AF) {
    // AF should be set if any nonzero bits were borrowed into the lowest nybble. The logic here is similar to the CF
    // logic, but applies only to the lowest 4 bytes.
    this->replace_flag(AF, ((res & 0x0F) > (a & 0x0F)));
  }

  return res;
}

template <typename T>
  requires(std::is_unsigned_v<T>)
T X86Emulator::Regs::set_flags_integer_subtract_with_borrow(T a, T b, uint32_t apply_mask) {
  // If CF is not set, this operation is the same as a normal subtract. The rest of this function assumes CF was set.
  if (!this->read_flag(Regs::CF)) {
    return this->set_flags_integer_subtract(a, b, apply_mask);
  }

  T res = a - b - 1;

  this->set_flags_integer_result(res, apply_mask);

  if (apply_mask & OF) {
    // Perhaps surprisingly, the overflow logic is the same in the borrow case as in the non-borrow case. This table
    // summarizes the edge cases:
    // a  b  c r  OF
    // 00 00 1 FF 0 (0    - 0    - 1 == -1)    ++ - 0
    // 00 7F 1 80 0 (0    - 127  - 1 == -128)  ++ - 0
    // 00 80 1 7F 0 (0    - -128 - 1 == 127)   +- + 0
    // 00 FF 1 00 0 (0    - -1   - 1 == 0)     +- + 0
    // 7F 00 1 7E 0 (127  - 0    - 1 == 126)   ++ + 0
    // 7F 7F 1 FF 0 (127  - 127  - 1 == -1)    ++ - 0
    // 7F 80 1 FE 1 (127  - -128 - 1 != -2)    +- - 1
    // 7F FF 1 7F 0 (127  - -1   - 1 == 127)   +- + 0
    // 80 00 1 7F 1 (-128 - 0    - 1 != 127)   -+ + 1
    // 80 7F 1 00 1 (-128 - 127  - 1 != 0)     -+ + 1
    // 80 80 1 FF 0 (-128 - -128 - 1 == -1)    -- - 0
    // 80 FF 1 80 0 (-128 - -1   - 1 == -128)  -- - 0
    // FF 00 1 FE 0 (-1   - 0    - 1 == -2)    -+ - 0
    // FF 7E 1 80 0 (-1   - 126  - 1 == -128)  -+ - 0
    // FF 7F 1 7F 1 (-1   - 127  - 1 != 127)   -+ + 1
    // FF 80 1 7E 0 (-1   - -128 - 1 != 126)   -- + 0
    // FF 81 1 7D 0 (-1   - -127 - 1 != 125)   -- + 0
    // FF FF 1 FF 0 (-1   - -1   - 1 == -1)    -- - 0
    this->replace_flag(OF,
        ((a & phosg::msb_for_type<T>) != (b & phosg::msb_for_type<T>)) && ((a & phosg::msb_for_type<T>) != (res & phosg::msb_for_type<T>)));
  }
  if (apply_mask & CF) {
    // Analogously to adding with carry, we use the same condition as in the non-borrow case, but use >= instead of >.
    // This is because the result cannot logically be equal to the minuend: CF was set, so we must have subtracted at
    // least 1.
    this->replace_flag(CF, (res >= a));
  }
  if (apply_mask & AF) {
    // Again, this is analogous to the AF condition in the non-borrow case.
    this->replace_flag(AF, ((res & 0x0F) >= (a & 0x0F)));
  }

  return res;
}

void X86Emulator::Regs::import_state(FILE* stream) {
  uint8_t version = phosg::freadx<uint8_t>(stream);
  if (version > 2) {
    throw std::runtime_error("Unknown format version");
  }

  for (size_t x = 0; x < 8; x++) {
    this->regs[x].u = phosg::freadx<phosg::le_uint32_t>(stream);
  }
  this->eflags = phosg::freadx<phosg::le_uint32_t>(stream);
  this->eip = phosg::freadx<phosg::le_uint32_t>(stream);
  if (version >= 1) {
    for (size_t x = 0; x < 8; x++) {
      this->xmm[x].u64[0] = phosg::freadx<phosg::le_uint64_t>(stream);
      this->xmm[x].u64[1] = phosg::freadx<phosg::le_uint64_t>(stream);
    }
  } else {
    for (size_t x = 0; x < 8; x++) {
      this->xmm[x].u64[0] = 0;
      this->xmm[x].u64[1] = 0;
    }
  }
}

void X86Emulator::Regs::export_state(FILE* stream) const {
  phosg::fwritex<uint8_t>(stream, 1); // version

  for (size_t x = 0; x < 8; x++) {
    phosg::fwritex<phosg::le_uint32_t>(stream, this->regs[x].u);
  }
  phosg::fwritex<phosg::le_uint32_t>(stream, this->eflags);
  phosg::fwritex<phosg::le_uint32_t>(stream, this->eip);
  for (size_t x = 0; x < 8; x++) {
    phosg::fwritex<phosg::le_uint64_t>(stream, this->xmm[x].u64[0]);
    phosg::fwritex<phosg::le_uint64_t>(stream, this->xmm[x].u64[1]);
  }
}

void X86Emulator::print_state_header(FILE* stream) const {
  phosg::fwrite_fmt(stream, "\
-CYCLES-  --EAX--- --ECX--- --EDX--- --EBX--- --ESP--- --EBP--- --ESI--- --EDI---  -EFLAGS-(--BITS--) <XMM> \
@ --EIP--- = CODE\n");
}

void X86Emulator::print_state(FILE* stream) const {
  std::string xmm_str;
  for (size_t x = 0; x < 8; x++) {
    const auto& xmm = this->regs.xmm128(x);
    if ((xmm.u64[0] | xmm.u64[1]) == 0) {
      continue;
    }
    if (!xmm_str.empty()) {
      xmm_str += ", ";
    }
    xmm_str += std::format("xmm{}={:016X}{:016X}", x, xmm.u64[1].load(), xmm.u64[0].load());
  }
  if (!xmm_str.empty()) {
    xmm_str += ' ';
  }

  std::string flags_str = this->regs.flags_str();
  phosg::fwrite_fmt(stream, "\
{:08X}  {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}  \
{:08X}({}) {}@ {:08X} = ",
      this->instructions_executed,
      this->regs.reg32(0),
      this->regs.reg32(1),
      this->regs.reg32(2),
      this->regs.reg32(3),
      this->regs.reg32(4),
      this->regs.reg32(5),
      this->regs.reg32(6),
      this->regs.reg32(7),
      this->regs.read_eflags(),
      flags_str,
      xmm_str,
      this->regs.eip);

  std::string data;
  uint32_t addr = this->regs.eip;
  try {
    while (data.size() < 0x10) {
      data += this->mem->read_s8(addr++);
    }
  } catch (const std::out_of_range&) {
  }

  DisassemblyState s = {phosg::StringReader(data), this->regs.eip, true, 0, {}, this->overrides, {}, nullptr, this};
  try {
    std::string disassembly = this->disassemble_one(s);
    phosg::fwrite_fmt(stream, "{}\n", disassembly);
  } catch (const std::exception& e) {
    phosg::fwrite_fmt(stream, "(failed: {})\n", e.what());
  }
}

void X86Emulator::set_behavior_by_name(const std::string& name) {
  if (name == "specification") {
    this->behavior = Behavior::SPECIFICATION;
  } else if (name == "windows-arm-emu") {
    this->behavior = Behavior::WINDOWS_ARM_EMULATOR;
  } else {
    throw std::runtime_error("Invalid x86 behavior name");
  }
}

void X86Emulator::set_time_base(uint64_t time_base) {
  this->tsc_offset = time_base - this->instructions_executed;
}

void X86Emulator::set_time_base(const std::vector<uint64_t>& tsc_overrides) {
  this->tsc_overrides.clear();
  this->tsc_overrides.insert(this->tsc_overrides.end(), tsc_overrides.begin(), tsc_overrides.end());
}

template <typename GetU8T, typename GetU16LT, typename GetU32LT>
  requires(std::is_invocable_r_v<uint8_t, GetU8T> &&
      std::is_invocable_r_v<uint16_t, GetU16LT> &&
      std::is_invocable_r_v<uint32_t, GetU32LT>)
X86Emulator::DecodedRM X86Emulator::fetch_and_decode_rm_t(
    GetU8T&& get_u8, GetU16LT&& get_u16l, GetU32LT&& get_u32l, bool address_size_override) {
  uint8_t rm = get_u8();

  DecodedRM ret;
  ret.non_ea_reg = (rm >> 3) & 7;
  ret.ea_reg = rm & 7;
  ret.ea_index_reg = -1;
  ret.ea_index_scale = 0;
  ret.ea_disp = 0;
  ret.address_size_override = address_size_override;

  uint8_t mode = (rm >> 6) & 3;
  if (mode == 3) {
    ret.ea_index_scale = -1; // ea_reg is a register ref, not a mem ref

  } else if (address_size_override) { // 16-bit addressing
    switch (ret.ea_reg) {
      case 0: // [bx + si + (optional disp)]
        ret.ea_reg = 3; // bx
        ret.ea_index_reg = 6; // si
        ret.ea_index_scale = 1;
        break;
      case 1: // [bx + di + (optional disp)]
        ret.ea_reg = 3; // bx
        ret.ea_index_reg = 7; // di
        ret.ea_index_scale = 1;
        break;
      case 2: // [bp + si + (optional disp)]
        ret.ea_reg = 5; // bp
        ret.ea_index_reg = 6; // si
        ret.ea_index_scale = 1;
        break;
      case 3: // [bp + di + (optional disp)]
        ret.ea_reg = 5; // bp
        ret.ea_index_reg = 7; // di
        ret.ea_index_scale = 1;
        break;
      case 4: // [si + (optional disp)]
        ret.ea_reg = 6; // si
        break;
      case 5: // [di + (optional disp)]
        ret.ea_reg = 7; // di
        break;
      case 6: // [disp16] or [bp + disp]
        if (mode == 0) {
          ret.ea_reg = -1;
          ret.ea_disp = get_u16l();
          ret.disp_size = 2;
        } else {
          ret.ea_reg = 5; // bp
        }
        break;
      case 7: // [bx + (optional disp)]
        ret.ea_reg = 3; // bx
        break;
    }
    if (mode == 1) {
      ret.ea_disp = static_cast<int8_t>(get_u8());
      ret.disp_size = 1;
    } else if (mode == 2) {
      ret.ea_disp = static_cast<int16_t>(get_u16l());
      ret.disp_size = 2;
    }

  } else { // 32-bit addressing
    if ((mode == 0) && (ret.ea_reg == 5)) {
      ret.ea_reg = -1;
      ret.ea_disp = static_cast<int32_t>(get_u32l());
      ret.disp_size = 4;

    } else {
      if (ret.ea_reg == 4) {
        uint8_t sib = get_u8();
        ret.ea_reg = sib & 7;
        if ((ret.ea_reg == 5) && (mode == 0)) {
          ret.ea_reg = -1;
          ret.ea_disp = static_cast<int32_t>(get_u32l());
          ret.disp_size = 4;
        }
        ret.ea_index_reg = (sib >> 3) & 7;
        if (ret.ea_index_reg == 4) {
          ret.ea_index_reg = -1;
        } else {
          ret.ea_index_scale = 1 << ((sib >> 6) & 3);
        }
      }
      if (mode == 1) {
        ret.ea_disp = static_cast<int8_t>(get_u8());
        ret.disp_size = 1;
      } else if (mode == 2) {
        ret.ea_disp = static_cast<int32_t>(get_u32l());
        ret.disp_size = 4;
      }
    }
  }

  return ret;
}

X86Emulator::DecodedRM X86Emulator::fetch_and_decode_rm(DisassemblyState& s) {
  auto ret = X86Emulator::fetch_and_decode_rm_t(
      [&s]() -> uint8_t { return s.r.get_u8(); },
      [&s]() -> uint16_t { return s.r.get_u16l(); },
      [&s]() -> uint32_t { return s.r.get_u32l(); },
      s.overrides.address_size);
  if (ret.disp_size) {
    s.imm_offsets.emplace(std::make_pair(s.r.where() - ret.disp_size, ret.disp_size));
  }
  return ret;
}

X86Emulator::DecodedRM X86Emulator::fetch_and_decode_rm() {
  return this->fetch_and_decode_rm_t(
      [this]() -> uint8_t { return this->fetch_instruction_byte(); },
      [this]() -> uint16_t { return this->fetch_instruction_word(); },
      [this]() -> uint32_t { return this->fetch_instruction_dword(); },
      this->overrides.address_size);
}

static const char* name_for_reg(uint8_t reg, uint8_t operand_size) {
  if (reg & ~7) {
    throw std::logic_error("Invalid register index");
  }
  if (operand_size == 8) {
    static const char* const reg_names[8] = {"al", "cl", "dl", "bl", "ah", "ch", "dh", "bh"};
    return reg_names[reg];
  } else if (operand_size == 16) {
    static const char* const reg_names[8] = {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di"};
    return reg_names[reg];
  } else if (operand_size == 32) {
    static const char* const reg_names[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    return reg_names[reg];
  } else {
    throw std::logic_error("Invalid operand size");
  }
}

static const char* name_for_st_reg(uint8_t reg) {
  if (reg & ~7) {
    throw std::logic_error("Invalid register index");
  }
  static const char* const reg_names[8] = {"st0", "st1", "st2", "st3", "st4", "st5", "st6", "st7"};
  return reg_names[reg];
}

static const char* name_for_xmm_reg(uint8_t reg) {
  if (reg & ~7) {
    throw std::logic_error("Invalid register index");
  }
  static const char* const reg_names[8] = {"xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"};
  return reg_names[reg];
}

X86Emulator::DecodedRM::DecodedRM(int8_t ea_reg, int32_t ea_disp) : ea_reg(ea_reg), ea_disp(ea_disp) {}

std::string X86Emulator::DecodedRM::ea_str(uint8_t operand_size, uint8_t flags, Segment override_segment) const {
  if (this->ea_index_scale == -1) {
    if (this->ea_reg & ~7) {
      throw std::logic_error("DecodedRM has reg ref but invalid ea_reg");
    }
    if (flags & EA_XMM) {
      return name_for_xmm_reg(this->ea_reg);
    } else if (flags & EA_ST) {
      return name_for_st_reg(this->ea_reg);
    } else {
      return name_for_reg(this->ea_reg, operand_size);
    }
  }

  std::string ret;
  if (!(flags & RMF::SUPPRESS_OPERAND_SIZE)) {
    if (operand_size == 8) {
      ret = "byte ";
    } else if (operand_size == 16) {
      ret = "word ";
    } else if (operand_size == 32) {
      ret = "dword ";
    } else if (operand_size == 64) {
      ret = "qword ";
    } else if (operand_size == 80) {
      ret = "long double ";
    } else if (operand_size == 128) {
      ret = "oword ";
    } else {
      ret = std::format("<<operand size {}>> ", operand_size);
    }
  }
  if (override_segment != Segment::NONE) {
    ret += name_for_segment(override_segment);
    ret += ':';
  }

  size_t expr_start_offset = ret.size();
  if (this->ea_reg >= 0) {
    ret.push_back((ret.size() == expr_start_offset) ? '[' : ' ');
    ret += name_for_reg(this->ea_reg, this->address_size_override ? 16 : 32);
  }
  if (this->ea_index_scale > 0) {
    if (ret.size() != expr_start_offset) {
      ret += " + ";
    } else {
      ret.push_back('[');
    }
    ret += name_for_reg(this->ea_index_reg, this->address_size_override ? 16 : 32);
    if (this->ea_index_scale > 1) {
      ret += std::format(" * {}", this->ea_index_scale);
    }
  }
  // If there are no other tokens, this is likely an absolute reference, even if it is zero. Some programs do this
  // with non-default segment overrides, or these opcodes can appear when the actual offset is to be filled in later
  // (e.g. by a relocation adjustment). Unlike displacements with registers, we treat ths value as unsigned here.
  if (ret.size() == expr_start_offset) {
    return std::format("{}[0x{:08X}]", ret, static_cast<uint32_t>(this->ea_disp));
  } else if (this->ea_disp || (ret.size() == expr_start_offset)) {
    if (this->ea_disp > 0) {
      ret += std::format(" + 0x{:08X}", this->ea_disp);
    } else if (static_cast<uint32_t>(this->ea_disp) != 0x80000000) {
      ret += std::format(" - 0x{:08X}", -this->ea_disp);
    } else {
      ret += " - 0x80000000";
    }
  }
  ret.push_back(']');
  return ret;
}

std::string X86Emulator::DecodedRM::non_ea_str(uint8_t operand_size, uint8_t flags) const {
  if (flags & NON_EA_XMM) {
    return name_for_xmm_reg(this->non_ea_reg);
  } else if (flags & NON_EA_ST) {
    return name_for_st_reg(this->non_ea_reg);
  } else {
    return name_for_reg(this->non_ea_reg, operand_size);
  }
}

uint32_t X86Emulator::get_segment_offset() const {
  if (this->overrides.segment == Segment::FS) {
    try {
      return this->mem->get_symbol_addr("fs");
    } catch (const std::out_of_range&) {
      throw std::runtime_error("fs symbol not set");
    }
  }
  return 0;
}

uint32_t X86Emulator::resolve_mem_ea(const DecodedRM& rm) const {
  if (rm.ea_index_scale < 0) {
    throw std::logic_error("resolve_mem_ea called on non-memory reference");
  }

  uint32_t segment_offset = this->get_segment_offset();
  uint32_t base_component = 0;
  uint32_t index_component = 0;
  uint32_t disp_component = rm.ea_disp;
  if (rm.ea_reg >= 0) {
    base_component = rm.address_size_override ? this->regs.reg16(rm.ea_reg) : this->regs.reg32(rm.ea_reg);
  }
  if (rm.ea_index_scale > 0) {
    index_component = rm.ea_index_scale *
        (rm.address_size_override ? this->regs.reg16(rm.ea_index_reg) : this->regs.reg32(rm.ea_index_reg));
  }
  if (rm.address_size_override) {
    return segment_offset + ((base_component + index_component + disp_component) & 0xFFFF);
  } else {
    return segment_offset + base_component + index_component + disp_component;
  }
}

void X86Emulator::exec_0F_extensions(uint8_t) {
  uint8_t opcode = this->fetch_instruction_byte();
  auto fn = this->fns_0F[opcode].exec;
  if (fn) {
    (this->*fn)(opcode);
  } else {
    this->exec_0F_unimplemented(opcode);
  }
}

std::string X86Emulator::dasm_0F_extensions(DisassemblyState& s) {
  s.opcode = s.r.get_u8();
  auto fn = X86Emulator::fns_0F[s.opcode].dasm;
  return fn ? (*fn)(s) : X86Emulator::dasm_0F_unimplemented(s);
}

template <typename T>
T X86Emulator::exec_integer_math_logic(uint8_t what, T dest, T src) {
  switch (what) {
    case 0: // add
      return this->regs.set_flags_integer_add<T>(dest, src);
    case 1: // or
      dest |= src;
      this->regs.set_flags_bitwise_result<T>(dest);
      return dest;
    case 2: // adc
      return this->regs.set_flags_integer_add_with_carry<T>(dest, src);
    case 3: // sbb
      return this->regs.set_flags_integer_subtract_with_borrow<T>(dest, src);
    case 4: // and
      dest &= src;
      this->regs.set_flags_bitwise_result<T>(dest);
      return dest;
    case 5: // sub
      return this->regs.set_flags_integer_subtract<T>(dest, src);
    case 6: // xor
      dest ^= src;
      this->regs.set_flags_bitwise_result<T>(dest);
      return dest;
    case 7: // cmp
      this->regs.set_flags_integer_subtract<T>(dest, src);
      return dest;
    default:
      throw std::logic_error("Invalid operation for low-opcode integer math");
  }
}

static const std::array<const char* const, 8> integer_math_opcode_names = {
    "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"};

void X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math(uint8_t opcode) {
  uint8_t what = (opcode >> 3) & 7;
  DecodedRM rm = this->fetch_and_decode_rm();
  if (opcode & 1) {
    if (this->overrides.operand_size) {
      this->w_ea16(rm, this->exec_integer_math_logic<uint16_t>(what, this->r_ea16(rm), this->r_non_ea16(rm)));
    } else {
      this->w_ea32(rm, this->exec_integer_math_logic<uint32_t>(what, this->r_ea32(rm), this->r_non_ea32(rm)));
    }
  } else {
    this->w_ea8(rm, this->exec_integer_math_logic<uint8_t>(what, this->r_ea8(rm), this->r_non_ea8(rm)));
  }
}

std::string X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math(DisassemblyState& s) {
  DecodedRM rm = X86Emulator::fetch_and_decode_rm(s);
  auto rm_str = s.rm_str(rm, s.standard_operand_size(), RMF::EA_FIRST);
  if (!s.overrides.lock) {
    return std::format("{:<10}{}", integer_math_opcode_names[(s.opcode >> 3) & 7], rm_str);
  } else if (rm.has_mem_ref() && ((s.opcode & 0x38) != 0x38)) {
    return std::format("lock {:<5}{}", integer_math_opcode_names[(s.opcode >> 3) & 7], rm_str);
  } else {
    return std::format(".invalid  <<lock {} {}>>", integer_math_opcode_names[(s.opcode >> 3) & 7], rm_str);
  }
}

void X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math(uint8_t opcode) {
  uint8_t what = (opcode >> 3) & 7;
  DecodedRM rm = this->fetch_and_decode_rm();
  if (opcode & 1) {
    if (this->overrides.operand_size) {
      this->w_non_ea16(rm, this->exec_integer_math_logic<uint16_t>(what, this->r_non_ea16(rm), this->r_ea16(rm)));
    } else {
      this->w_non_ea32(rm, this->exec_integer_math_logic<uint32_t>(what, this->r_non_ea32(rm), this->r_ea32(rm)));
    }
  } else {
    this->w_non_ea8(rm, this->exec_integer_math_logic<uint8_t>(what, this->r_non_ea8(rm), this->r_ea8(rm)));
  }
}

std::string X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math(DisassemblyState& s) {
  DecodedRM rm = X86Emulator::fetch_and_decode_rm(s);
  const char* op_name = integer_math_opcode_names[(s.opcode >> 3) & 7];
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} {} with lock prefix>>", op_name, s.rm_str(rm, s.standard_operand_size(), 0));
  } else {
    return std::format("{:<10}{}", op_name, s.rm_str(rm, s.standard_operand_size(), 0));
  }
}

void X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math(uint8_t opcode) {
  uint8_t what = (opcode >> 3) & 7;
  if (!(opcode & 1)) {
    this->regs.w_al(this->exec_integer_math_logic<uint8_t>(what, this->regs.r_al(), this->fetch_instruction_byte()));
  } else if (this->overrides.operand_size) {
    this->regs.w_ax(this->exec_integer_math_logic<uint16_t>(what, this->regs.r_ax(), this->fetch_instruction_word()));
  } else {
    this->regs.w_eax(this->exec_integer_math_logic<uint32_t>(
        what, this->regs.r_eax(), this->fetch_instruction_dword()));
  }
}

std::string X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math(DisassemblyState& s) {
  uint8_t operand_size = s.standard_operand_size();
  s.imm_offsets.emplace(std::make_pair(s.r.where(), operand_size / 8));
  uint32_t imm = get_operand(s.r, operand_size);
  std::string imm_hex;
  if (operand_size == 8) {
    imm_hex = phosg::hex<int8_t>(imm);
  } else if (operand_size == 16) {
    imm_hex = phosg::hex<int16_t>(imm);
  } else if (operand_size == 32) {
    imm_hex = phosg::hex<int32_t>(imm);
  } else {
    throw std::logic_error("Invalid operand size");
  }
  const char* op_name = integer_math_opcode_names[(s.opcode >> 3) & 7];
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} {}, {} with lock prefix>>", op_name, name_for_reg(0, operand_size), imm_hex);
  } else {
    return std::format("{:<10}{}, {}", op_name, name_for_reg(0, operand_size), imm_hex);
  }
}

void X86Emulator::exec_06_0E_16_1E_0FA0_0FA8_push_segment_reg(uint8_t) {
  throw std::runtime_error("Segment registers are not implemented");
}

std::string X86Emulator::dasm_06_0E_16_1E_0FA0_0FA8_push_segment_reg(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<push segment register with lock prefix>>";
  }
  switch (s.opcode) {
    case 0x06:
      return s.overrides.operand_size ? "pushw     es" : "push      es";
    case 0x0E:
      return s.overrides.operand_size ? "pushw     cs" : "push      cs";
    case 0x16:
      return s.overrides.operand_size ? "pushw     ss" : "push      ss";
    case 0x1E:
      return s.overrides.operand_size ? "pushw     ds" : "push      ds";
    case 0xA0:
      return s.overrides.operand_size ? "pushw     fs" : "push      fs";
    case 0xA8:
      return s.overrides.operand_size ? "pushw     gs" : "push      gs";
    default:
      throw std::logic_error("Incorrect push segment register opcode");
  }
}

void X86Emulator::exec_07_17_1F_0FA1_0FA9_pop_segment_reg(uint8_t) {
  throw std::runtime_error("Segment registers are not implemented");
}

std::string X86Emulator::dasm_07_17_1F_0FA1_0FA9_pop_segment_reg(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<pop segment register with lock prefix>>";
  }
  switch (s.opcode) {
    case 0x07:
      return s.overrides.operand_size ? "popw      es" : "pop       es";
    case 0x17:
      return s.overrides.operand_size ? "popw      ss" : "pop       ss";
    case 0x1F:
      return s.overrides.operand_size ? "popw      ds" : "pop       ds";
    case 0xA1:
      return s.overrides.operand_size ? "popw      fs" : "pop       fs";
    case 0xA9:
      return s.overrides.operand_size ? "popw      gs" : "pop       gs";
    default:
      throw std::logic_error("Incorrect pop segment register opcode");
  }
}

void X86Emulator::exec_26_es(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.segment = Segment::ES;
}

std::string X86Emulator::dasm_26_es(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.segment = Segment::ES;
  return "";
}

void X86Emulator::exec_27_2F_daa_das(uint8_t opcode) {
  bool is_das = (opcode & 8);

  uint8_t orig_al = this->regs.r_al();
  bool orig_cf = this->regs.read_flag(Regs::CF);

  // Note: The x86 manual says CF is written during this phase as well, but it's also written in both branches of the
  // below section, so we skip the writes here.
  if (this->regs.read_flag(Regs::AF) || ((orig_al & 0x0F) > 9)) {
    this->regs.w_al(this->regs.r_al() + (is_das ? -6 : 6));
    this->regs.replace_flag(Regs::AF, 1);
  } else {
    this->regs.replace_flag(Regs::AF, 0);
  }

  if (orig_cf || (orig_al > 0x99)) {
    this->regs.w_al(this->regs.r_al() + (is_das ? -0x60 : 0x60));
    this->regs.replace_flag(Regs::CF, 1);
  } else {
    this->regs.replace_flag(Regs::CF, 0);
  }

  this->regs.set_flags_integer_result<uint8_t>(this->regs.r_al());
}

std::string X86Emulator::dasm_27_2F_daa_das(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<daa/das with lock prefix>>";
  }
  return (s.opcode & 8) ? "das" : "daa";
}

void X86Emulator::exec_2E_cs(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.segment = Segment::CS;
}

std::string X86Emulator::dasm_2E_cs(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.segment = Segment::CS;
  return "";
}

void X86Emulator::exec_36_ss(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.segment = Segment::SS;
}

std::string X86Emulator::dasm_36_ss(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.segment = Segment::SS;
  return "";
}

void X86Emulator::exec_37_3F_aaa_aas(uint8_t opcode) {
  bool is_aas = (opcode & 8);
  if (this->regs.read_flag(Regs::AF) || ((this->regs.r_al() & 0x0F) > 9)) {
    this->regs.w_ax(this->regs.r_ax() + (is_aas ? -6 : 6));
    this->regs.w_ah(this->regs.r_ah() + (is_aas ? -1 : 1));
    this->regs.replace_flag(Regs::AF, true);
    this->regs.replace_flag(Regs::CF, true);
  } else {
    this->regs.replace_flag(Regs::AF, false);
    this->regs.replace_flag(Regs::CF, false);
  }
  this->regs.w_al(this->regs.r_al() & 0x0F);
}

std::string X86Emulator::dasm_37_3F_aaa_aas(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<aaa/aas with lock prefix>>";
  }
  return (s.opcode & 8) ? "aas" : "aaa";
}

void X86Emulator::exec_3E_ds(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.segment = Segment::DS;
}

std::string X86Emulator::dasm_3E_ds(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.segment = Segment::DS;
  return "";
}

void X86Emulator::exec_40_to_47_inc(uint8_t opcode) {
  uint8_t which = opcode & 7;
  if (this->overrides.operand_size) {
    this->regs.write16(which, this->regs.set_flags_integer_add<uint16_t>(this->regs.read16(which), 1, ~Regs::CF));
  } else {
    this->regs.write32(which, this->regs.set_flags_integer_add<uint32_t>(this->regs.read32(which), 1, ~Regs::CF));
  }
}

void X86Emulator::exec_48_to_4F_dec(uint8_t opcode) {
  uint8_t which = opcode & 7;
  if (this->overrides.operand_size) {
    this->regs.write16(which, this->regs.set_flags_integer_subtract<uint16_t>(this->regs.read16(which), 1, ~Regs::CF));
  } else {
    this->regs.write32(which, this->regs.set_flags_integer_subtract<uint32_t>(this->regs.read32(which), 1, ~Regs::CF));
  }
}

std::string X86Emulator::dasm_40_to_4F_inc_dec(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<inc/dec register with lock prefix>>";
  }
  return std::format("{:<10}{}",
      (s.opcode & 8) ? "dec" : "inc", name_for_reg(s.opcode & 7, s.overrides.operand_size ? 16 : 32));
}

void X86Emulator::exec_50_to_57_push(uint8_t opcode) {
  uint8_t which = opcode & 7;
  if (this->overrides.operand_size) {
    this->push<phosg::le_uint16_t>(this->regs.read16(which));
  } else {
    this->push<phosg::le_uint32_t>(this->regs.read32(which));
  }
}

void X86Emulator::exec_58_to_5F_pop(uint8_t opcode) {
  uint8_t which = opcode & 7;
  if (this->overrides.operand_size) {
    this->regs.write16(which, this->pop<phosg::le_uint16_t>());
  } else {
    this->regs.write32(which, this->pop<phosg::le_uint32_t>());
  }
}

std::string X86Emulator::dasm_50_to_5F_push_pop(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<push/pop register with lock prefix>>";
  }
  const char* op_name = (s.opcode & 8) ? "pop" : "push";
  return std::format("{:<10}{}", op_name, name_for_reg(s.opcode & 7, s.overrides.operand_size ? 16 : 32));
}

void X86Emulator::exec_60_pushaw_pushad(uint8_t) {
  uint32_t original_esp = this->regs.r_esp();
  if (this->overrides.operand_size) {
    this->push<phosg::le_uint16_t>(this->regs.r_ax());
    this->push<phosg::le_uint16_t>(this->regs.r_cx());
    this->push<phosg::le_uint16_t>(this->regs.r_dx());
    this->push<phosg::le_uint16_t>(this->regs.r_bx());
    this->push<phosg::le_uint16_t>(original_esp & 0xFFFF);
    this->push<phosg::le_uint16_t>(this->regs.r_bp());
    this->push<phosg::le_uint16_t>(this->regs.r_si());
    this->push<phosg::le_uint16_t>(this->regs.r_di());
  } else {
    this->push<phosg::le_uint32_t>(this->regs.r_eax());
    this->push<phosg::le_uint32_t>(this->regs.r_ecx());
    this->push<phosg::le_uint32_t>(this->regs.r_edx());
    this->push<phosg::le_uint32_t>(this->regs.r_ebx());
    this->push<phosg::le_uint32_t>(original_esp);
    this->push<phosg::le_uint32_t>(this->regs.r_ebp());
    this->push<phosg::le_uint32_t>(this->regs.r_esi());
    this->push<phosg::le_uint32_t>(this->regs.r_edi());
  }
}

std::string X86Emulator::dasm_60_pushaw_pushad(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<pusha with lock prefix>>";
  }
  uint32_t operand_size = s.overrides.operand_size ? 0x80 : 0x100;
  return (s.overrides.operand_size ? "pushaw" : "pushad") +
      s.annotation_for_rm_ea(DecodedRM(4, -(operand_size >> 3)), operand_size);
}

void X86Emulator::exec_61_popaw_popad(uint8_t) {
  if (this->overrides.operand_size) {
    this->regs.w_di(this->pop<phosg::le_uint16_t>());
    this->regs.w_si(this->pop<phosg::le_uint16_t>());
    this->regs.w_bp(this->pop<phosg::le_uint16_t>());
    this->regs.w_esp(this->regs.r_esp() + 2);
    this->regs.w_bx(this->pop<phosg::le_uint16_t>());
    this->regs.w_dx(this->pop<phosg::le_uint16_t>());
    this->regs.w_cx(this->pop<phosg::le_uint16_t>());
    this->regs.w_ax(this->pop<phosg::le_uint16_t>());
  } else {
    this->regs.w_edi(this->pop<phosg::le_uint32_t>());
    this->regs.w_esi(this->pop<phosg::le_uint32_t>());
    this->regs.w_ebp(this->pop<phosg::le_uint32_t>());
    this->regs.w_esp(this->regs.r_esp() + 4);
    this->regs.w_ebx(this->pop<phosg::le_uint32_t>());
    this->regs.w_edx(this->pop<phosg::le_uint32_t>());
    this->regs.w_ecx(this->pop<phosg::le_uint32_t>());
    this->regs.w_eax(this->pop<phosg::le_uint32_t>());
  }
}

std::string X86Emulator::dasm_61_popaw_popad(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<popa with lock prefix>>";
  }
  uint32_t operand_size = s.overrides.operand_size ? 0x80 : 0x100;
  return (s.overrides.operand_size ? "popaw" : "popad") + s.annotation_for_rm_ea(DecodedRM(4, 0), operand_size);
}

void X86Emulator::exec_64_fs(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.segment = Segment::FS;
}

std::string X86Emulator::dasm_64_fs(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.segment = Segment::FS;
  return "";
}

void X86Emulator::exec_65_gs(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.segment = Segment::GS;
}

std::string X86Emulator::dasm_65_gs(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.segment = Segment::GS;
  return "";
}

void X86Emulator::exec_66_operand_size(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.operand_size = true;
}

std::string X86Emulator::dasm_66_operand_size(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.operand_size = true;
  return "";
}

void X86Emulator::exec_67_address_size(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.address_size = true;
}

std::string X86Emulator::dasm_67_address_size(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.address_size = true;
  return "";
}

void X86Emulator::exec_68_6A_push(uint8_t opcode) {
  // Unlike most opcodes, these are switched - the higher code is the 8-bit one
  uint32_t value;
  if (opcode & 2) {
    value = phosg::sign_extend<uint32_t, uint8_t>(this->fetch_instruction_byte());
  } else {
    value = this->overrides.operand_size
        ? phosg::sign_extend<uint32_t, uint16_t>(this->fetch_instruction_word())
        : this->fetch_instruction_dword();
  }
  if (this->overrides.operand_size) {
    this->push<phosg::le_uint16_t>(value);
  } else {
    this->push<phosg::le_uint32_t>(value);
  }
}

std::string X86Emulator::dasm_68_6A_push(DisassemblyState& s) {
  uint32_t value;
  std::string annotation;
  if (s.opcode & 2) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
    value = phosg::sign_extend<uint32_t, uint8_t>(s.r.get_u8());
  } else if (s.overrides.operand_size) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 2));
    value = phosg::sign_extend<uint32_t, uint16_t>(s.r.get_u16l());
  } else {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 4));
    value = s.r.get_u32l();
    annotation = s.annotation_for_rm_ea(DecodedRM(4, -4), 32);
  }
  if (s.overrides.lock) {
    return std::format(".invalid  <<push 0x{:08X} with lock prefix>>", value);
  } else {
    return std::format("{:<10}0x{:08X}{}", s.overrides.operand_size ? "pushw" : "push", value, annotation);
  }
}

void X86Emulator::exec_69_6B_imul(uint8_t) {
  this->fetch_and_decode_rm();
  throw std::runtime_error("Unimplemented opcode: imul r16/32, r/m16/32, imm");
}

std::string X86Emulator::dasm_69_6B_imul(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  int32_t imm;
  if (s.opcode & 2) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
    imm = s.r.get_s8();
  } else if (s.overrides.operand_size) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 2));
    imm = s.r.get_s16l();
  } else {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 4));
    imm = s.r.get_s32l();
  }

  uint8_t operand_size = s.overrides.operand_size ? 16 : 32;
  if (s.overrides.lock) {
    return std::format(".invalid  <<imul {}, {} with lock prefix>>", s.rm_str(rm, operand_size, 0), phosg::hex(imm));
  } else {
    return std::format("imul      {}, {}", s.rm_str(rm, operand_size, 0), phosg::hex(imm));
  }
}

void X86Emulator::exec_70_to_7F_jcc(uint8_t opcode) {
  // Always read the offset even if the condition is false, so we don't execute the offset as code immediately after.
  uint32_t offset = phosg::sign_extend<uint32_t, uint8_t>(this->fetch_instruction_byte());
  if (this->regs.check_condition(opcode & 0x0F)) {
    if (this->overrides.operand_size) {
      this->regs.eip = (this->regs.eip + offset) & 0xFFFF;
    } else {
      this->regs.eip += offset;
    }
  }
}

std::string X86Emulator::dasm_70_to_7F_jcc(DisassemblyState& s) {
  s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
  uint32_t offset = phosg::sign_extend<uint32_t, uint8_t>(s.r.get_u8());
  uint32_t dest = s.start_address + s.r.where() + offset;
  std::string op_name = "j";
  op_name += name_for_condition_code[s.opcode & 0x0F];
  if (s.overrides.operand_size) {
    op_name += "16";
    dest &= 0x0000FFFF;
  }
  s.branch_refs[dest].branch_addrs.emplace(s.start_address + s.r.where() - 2 - s.overrides.prefix_bytes);
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} 0x{:08X} with lock prefix>>", op_name, dest);
  } else if (s.overrides.segment != Segment::NONE) {
    return std::format("{} {:<7}0x{:08X}{}",
        s.overrides.overridden_segment_name(), op_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  } else {
    return std::format("{:<10}0x{:08X}{}", op_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  }
}

void X86Emulator::exec_80_to_83_imm_math(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();

  if (opcode & 1) {
    if (this->overrides.operand_size) {
      uint16_t v = (opcode & 2)
          ? phosg::sign_extend<uint16_t, uint8_t>(this->fetch_instruction_byte())
          : this->fetch_instruction_word();
      this->w_ea16(rm, this->exec_integer_math_logic<uint16_t>(rm.non_ea_reg, this->r_ea16(rm), v));

    } else {
      uint32_t v = (opcode & 2)
          ? phosg::sign_extend<uint32_t, uint8_t>(this->fetch_instruction_byte())
          : this->fetch_instruction_dword();
      this->w_ea32(rm, this->exec_integer_math_logic<uint32_t>(rm.non_ea_reg, this->r_ea32(rm), v));
    }
  } else {
    // It looks like 82 is actually identical to 80. Is this true?
    uint8_t v = this->fetch_instruction_byte();
    this->w_ea8(rm, this->exec_integer_math_logic<uint8_t>(rm.non_ea_reg, this->r_ea8(rm), v));
  }
}

std::string X86Emulator::dasm_80_to_83_imm_math(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  const char* opcode_name = integer_math_opcode_names[rm.non_ea_reg];

  if (!(s.opcode & 1)) {
    // It looks like 82 is actually identical to 80. Is this true?
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
    int8_t imm = s.r.get_u8();
    if (!s.overrides.lock) {
      return std::format("{:<10}{}, {}", opcode_name, s.rm_ea_str(rm, 8, 0), phosg::hex(imm));
    } else if (rm.has_mem_ref() && (rm.non_ea_reg != 7)) {
      return std::format("lock {:<5}{}, {}", opcode_name, s.rm_ea_str(rm, 8, 0), phosg::hex(imm));
    } else {
      return std::format(".invalid  <<lock {} {}, {}>>", opcode_name, s.rm_ea_str(rm, 8, 0), phosg::hex(imm));
    }
  } else if (s.overrides.operand_size) {
    int16_t imm;
    if (s.opcode & 2) {
      s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
      imm = phosg::sign_extend<uint16_t, uint8_t>(s.r.get_u8());
    } else {
      s.imm_offsets.emplace(std::make_pair(s.r.where(), 2));
      imm = s.r.get_u16l();
    }
    if (!s.overrides.lock) {
      return std::format("{:<10}{}, {}", opcode_name, s.rm_ea_str(rm, 16, 0), phosg::hex(imm));
    } else if (rm.has_mem_ref() && (rm.non_ea_reg != 7)) {
      return std::format("lock {:<5}{}, {}", opcode_name, s.rm_ea_str(rm, 16, 0), phosg::hex(imm));
    } else {
      return std::format(".invalid  <<lock {} {}, {}>>", opcode_name, s.rm_ea_str(rm, 16, 0), phosg::hex(imm));
    }
  } else {
    int32_t imm;
    if (s.opcode & 2) {
      s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
      imm = phosg::sign_extend<uint32_t, uint8_t>(s.r.get_u8());
    } else {
      s.imm_offsets.emplace(std::make_pair(s.r.where(), 4));
      imm = s.r.get_u32l();
    }
    if (!s.overrides.lock) {
      return std::format("{:<10}{}, {}", opcode_name, s.rm_ea_str(rm, 32, 0), phosg::hex(imm));
    } else if (rm.has_mem_ref() && (rm.non_ea_reg != 7)) {
      return std::format("lock {:<5}{}, {}", opcode_name, s.rm_ea_str(rm, 32, 0), phosg::hex(imm));
    } else {
      return std::format(".invalid  <<lock {} {}, {}>>", opcode_name, s.rm_ea_str(rm, 32, 0), phosg::hex(imm));
    }
  }
}

void X86Emulator::exec_84_85_test_rm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();
  if (!(opcode & 1)) {
    this->regs.set_flags_bitwise_result<uint8_t>(this->r_non_ea8(rm) & this->r_ea8(rm));
  } else if (this->overrides.operand_size) {
    this->regs.set_flags_bitwise_result<uint16_t>(this->r_non_ea16(rm) & this->r_ea16(rm));
  } else {
    this->regs.set_flags_bitwise_result<uint32_t>(this->r_non_ea32(rm) & this->r_ea32(rm));
  }
}

std::string X86Emulator::dasm_84_85_test_rm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  if (s.overrides.lock) {
    return std::format(".invalid  <<test {} with lock prefix>>", s.rm_str(rm, s.standard_operand_size(), RMF::EA_FIRST));
  } else {
    return "test      " + s.rm_str(rm, s.standard_operand_size(), RMF::EA_FIRST);
  }
}

void X86Emulator::exec_86_87_xchg_rm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();
  if (!(opcode & 1)) {
    uint8_t ea_v = this->r_ea8(rm);
    uint8_t non_ea_v = this->r_non_ea8(rm);
    this->w_ea8(rm, non_ea_v);
    this->w_non_ea8(rm, ea_v);
  } else if (this->overrides.operand_size) {
    uint16_t ea_v = this->r_ea16(rm);
    uint16_t non_ea_v = this->r_non_ea16(rm);
    this->w_ea16(rm, non_ea_v);
    this->w_non_ea16(rm, ea_v);
  } else {
    uint32_t ea_v = this->r_ea32(rm);
    uint32_t non_ea_v = this->r_non_ea32(rm);
    this->w_ea32(rm, non_ea_v);
    this->w_non_ea32(rm, ea_v);
  }
}

std::string X86Emulator::dasm_86_87_xchg_rm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  auto rm_str = s.rm_str(
      rm, s.standard_operand_size(), (rm.has_mem_ref() || (rm.ea_reg < rm.non_ea_reg)) ? RMF::EA_FIRST : 0);
  if (!s.overrides.lock) {
    return "xchg      " + rm_str;
  } else if (rm.has_mem_ref()) {
    return "lock xchg " + rm_str;
  } else {
    return std::format(".invalid  <<xchg {} with lock prefix>>", rm_str);
  }
}

void X86Emulator::exec_88_to_8B_mov_rm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();

  if (!(opcode & 1)) {
    if (opcode & 2) {
      this->w_non_ea8(rm, this->r_ea8(rm));
    } else {
      this->w_ea8(rm, this->r_non_ea8(rm));
    }
  } else if (this->overrides.operand_size) {
    if (opcode & 2) {
      this->w_non_ea16(rm, this->r_ea16(rm));
    } else {
      this->w_ea16(rm, this->r_non_ea16(rm));
    }
  } else {
    if (opcode & 2) {
      this->w_non_ea32(rm, this->r_ea32(rm));
    } else {
      this->w_ea32(rm, this->r_non_ea32(rm));
    }
  }
}

std::string X86Emulator::dasm_88_to_8B_mov_rm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  auto rm_str = s.rm_str(rm, s.standard_operand_size(), (s.opcode & 2) ? 0 : RMF::EA_FIRST);
  if (s.overrides.lock) {
    return std::format(".invalid  <<mov {} with lock prefix>>", rm_str);
  } else {
    return "mov       " + rm_str;
  }
}

void X86Emulator::exec_8D_lea(uint8_t) {
  // TODO: What's supposed to happen if either override is set?
  if (this->overrides.operand_size || this->overrides.address_size) {
    throw std::runtime_error("lea with size overrides is not implemented");
  }
  auto rm = this->fetch_and_decode_rm();
  if (rm.ea_index_scale < 0) {
    throw std::runtime_error("lea effective address is a register");
  }
  this->overrides.segment = Segment::NONE;
  this->w_non_ea32(rm, this->resolve_mem_ea(rm));
}

std::string X86Emulator::dasm_8D_lea(DisassemblyState& s) {
  if (s.overrides.operand_size || s.overrides.address_size) {
    return ".unknown  <<lea+override>> // unimplemented";
  }
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  if (rm.ea_index_scale < 0) {
    return ".invalid  <<lea with non-memory reference>>";
  }
  auto rm_str = s.rm_str(rm, 32, RMF::SUPPRESS_OPERAND_SIZE | RMF::SUPPRESS_ADDRESS_TOKEN);
  if (s.overrides.lock) {
    return std::format(".invalid  <<lea {} with lock prefix>>", rm_str);
  } else {
    return "lea       " + rm_str;
  }
}

void X86Emulator::exec_8F_pop_rm(uint8_t) {
  // TODO: pop [esp] and pop [esp+...] may have special considerations here, e.g. the EA should be computed after esp
  // has been incremented. Check the docs and implement these behaviors correctly.
  auto rm = this->fetch_and_decode_rm();
  if (rm.non_ea_reg) {
    throw std::runtime_error("Invalid pop r/m with non_ea_reg != 0");
  }

  if (this->overrides.operand_size) {
    this->w_ea16(rm, this->pop<phosg::le_uint16_t>());
  } else {
    this->w_ea32(rm, this->pop<phosg::le_uint32_t>());
  }
}

std::string X86Emulator::dasm_8F_pop_rm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  if (rm.non_ea_reg) {
    return ".invalid  <<pop r/m with non_ea_reg != 0>>";
  }
  uint8_t operand_size = s.overrides.operand_size ? 16 : 32;
  auto rm_ea_str = s.rm_ea_str(rm, operand_size, 0);
  if (s.overrides.lock) {
    return std::format(".invalid  <<pop {} with lock prefix>>", rm_ea_str);
  } else {
    return std::format("pop       {}{}", rm_ea_str, s.annotation_for_rm_ea(DecodedRM(4, 0), operand_size));
  }
}

void X86Emulator::exec_90_to_97_xchg_eax(uint8_t opcode) {
  if (opcode == 0x90) {
    return; // nop
  }

  uint8_t which = opcode & 7;
  if (this->overrides.operand_size) {
    uint16_t a = this->regs.r_ax();
    this->regs.w_ax(this->regs.read16(which));
    this->regs.write16(which, a);
  } else {
    uint32_t a = this->regs.r_eax();
    this->regs.w_eax(this->regs.read32(which));
    this->regs.write32(which, a);
  }
}

std::string X86Emulator::dasm_90_to_97_xchg_eax(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<xchg al/ax/eax, reg with lock prefix>>";
  }
  if (s.overrides.operand_size) {
    return std::format("xchg      ax, {}", name_for_reg(s.opcode & 7, 16));
  } else if (s.opcode == 0x90) {
    return "nop";
  } else {
    return std::format("xchg      eax, {}", name_for_reg(s.opcode & 7, 32));
  }
}

void X86Emulator::exec_98_cbw_cwde(uint8_t) {
  if (this->overrides.operand_size) {
    this->regs.w_ah((this->regs.r_al() & 0x80) ? 0xFF : 0x00);
  } else {
    uint32_t a = this->regs.r_eax();
    if (a & 0x00008000) {
      this->regs.w_eax(a | 0xFFFF0000);
    } else {
      this->regs.w_eax(a & 0x0000FFFF);
    }
  }
}

std::string X86Emulator::dasm_98_cbw_cwde(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<cbw/cwde with lock prefix>>";
  } else {
    return s.overrides.operand_size ? "cbw" : "cwde";
  }
}

void X86Emulator::exec_99_cwd_cdq(uint8_t) {
  if (this->overrides.operand_size) {
    this->regs.w_dx((this->regs.r_ax() & 0x8000) ? 0xFFFF : 0x0000);
  } else {
    this->regs.w_edx((this->regs.r_eax() & 0x80000000) ? 0xFFFFFFFF : 0x00000000);
  }
}

std::string X86Emulator::dasm_99_cwd_cdq(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<cwd/cdq with lock prefix>>";
  } else {
    return s.overrides.operand_size ? "cwd" : "cdq";
  }
}

void X86Emulator::exec_9C_pushfw_pushfd(uint8_t) {
  if (this->overrides.operand_size) {
    this->push<phosg::le_uint16_t>(this->regs.read_eflags() & 0xFFFF);
  } else {
    // Mask out the RF and VM bits
    this->push<phosg::le_uint32_t>(this->regs.read_eflags() & 0x00FCFFFF);
  }
}

std::string X86Emulator::dasm_9C_pushfw_pushfd(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<pushf with lock prefix>>";
  }
  uint8_t operand_size = s.overrides.operand_size ? 16 : 32;
  return (s.overrides.operand_size ? "pushfw   " : "pushfd   ") +
      s.annotation_for_rm_ea(DecodedRM(4, -(operand_size >> 3)), operand_size);
}

void X86Emulator::exec_9D_popfw_popfd(uint8_t) {
  if (this->overrides.operand_size) {
    static constexpr uint32_t mask = 0x00004DD5;
    this->regs.write_eflags((this->regs.read_eflags() & ~mask) | (this->pop<phosg::le_uint16_t>() & mask));
  } else {
    static constexpr uint32_t mask = 0x00244DD5;
    this->regs.write_eflags((this->regs.read_eflags() & ~mask) | (this->pop<phosg::le_uint32_t>() & mask));
  }
  this->regs.replace_flag(0x00010000, false); // clear RF
}

std::string X86Emulator::dasm_9D_popfw_popfd(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<popf with lock prefix>>";
  }
  uint8_t operand_size = s.overrides.operand_size ? 16 : 32;
  return (s.overrides.operand_size ? "popfw    " : "popfd    ") +
      s.annotation_for_rm_ea(DecodedRM(4, 0), operand_size);
}

void X86Emulator::exec_9F_lahf(uint8_t) {
  // Mask out bits that are always 0 in FLAGS, and set the reserved bit (2)
  this->regs.w_ah((this->regs.read_eflags() & 0xD5) | 2);
}

std::string X86Emulator::dasm_9F_lahf(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<lahf with lock prefix>>" : "lahf";
}

void X86Emulator::exec_A0_A1_A2_A3_mov_eax_memabs(uint8_t opcode) {
  uint32_t addr = this->get_segment_offset() + (this->overrides.address_size ? this->fetch_instruction_word() : this->fetch_instruction_dword());
  if (!(opcode & 1)) {
    if (opcode & 2) {
      this->w_mem<uint8_t>(addr, this->regs.r_al());
    } else {
      this->regs.w_al(this->r_mem<uint8_t>(addr));
    }
  } else if (this->overrides.operand_size) {
    if (opcode & 2) {
      this->w_mem<phosg::le_uint16_t>(addr, this->regs.r_ax());
    } else {
      this->regs.w_ax(this->r_mem<phosg::le_uint16_t>(addr));
    }
  } else {
    if (opcode & 2) {
      this->w_mem<phosg::le_uint32_t>(addr, this->regs.r_eax());
    } else {
      this->regs.w_eax(this->r_mem<phosg::le_uint32_t>(addr));
    }
  }
}

std::string X86Emulator::dasm_A0_A1_A2_A3_mov_eax_memabs(DisassemblyState& s) {
  s.imm_offsets.emplace(std::make_pair(s.r.where(), s.overrides.address_size ? 2 : 4));
  uint32_t addr = s.overrides.address_size ? s.r.get_u16l() : s.r.get_u32l();

  std::string seg_name_str;
  const char* seg_name = s.overrides.overridden_segment_name();
  if (seg_name) {
    seg_name_str = std::format("{}:", seg_name);
  }

  uint8_t operand_size;
  const char* reg_name;
  const char* operand_size_str;
  if (!(s.opcode & 1)) {
    reg_name = "al";
    operand_size_str = "byte";
    operand_size = 8;
  } else if (s.overrides.operand_size) {
    reg_name = "ax";
    operand_size_str = "word";
    operand_size = 16;
  } else {
    reg_name = "eax";
    operand_size_str = "dword";
    operand_size = 32;
  }

  auto mem_str = std::format("{} {}[0x{:08X}]", operand_size_str, seg_name_str, addr);
  auto annotation = s.annotation_for_rm_ea(DecodedRM(-1, addr), operand_size);
  if (s.overrides.lock) {
    return std::format(".invalid  <<mov {}, {} with lock prefix>>", (s.opcode & 2) ? mem_str : reg_name, (s.opcode & 2) ? reg_name : mem_str);
  } else {
    return std::format("mov       {}, {}{}", (s.opcode & 2) ? mem_str : reg_name, (s.opcode & 2) ? reg_name : mem_str, annotation);
  }
}

template <typename T, typename LET>
void X86Emulator::exec_string_op_logic(uint8_t opcode) {
  // Note: We ignore the segment registers here. Technically we should be reading from ds:esi (ds may be overridden by
  // another prefix) and writing to es:edi (es may NOT be overridden). But on modern OSes, these segment registers
  // point to the same location in protected mode, so we ignore them.
  // TODO: Properly handle the case where the override segment is FS (this is probably extremely rare)

  // BYTES = OPCODE = [EDI] = [ESI] = EQUIVALENT INSTRUCTION
  // A4/A5 = movs   = write = read  = mov es:[edi], ds:[esi]
  // A6/A7 = cmps   = read  = read  = cmp ds:[esi], es:[edi]
  // AA/AB = stos   = write =       = mov es:[edi], al/ax/eax
  // AC/AD = lods   =       = read  = mov al/ax/eax, ds:[esi]
  // AE/AF = scas   = read  =       = cmp al/ax/eax, es:[edi] (yes, edi)

  uint32_t edi_delta = this->regs.read_flag(Regs::DF) ? static_cast<uint32_t>(-sizeof(T)) : sizeof(T);
  uint32_t esi_delta = edi_delta;

  uint8_t what = (opcode & 0x0E);
  switch (what) {
    case 0x04: { // movs
      uint32_t esi_addr = this->get_segment_offset() + (this->overrides.address_size ? this->regs.r_si() : this->regs.r_esi());
      uint32_t edi_addr = this->overrides.address_size ? this->regs.r_di() : this->regs.r_edi();
      this->w_mem<LET>(edi_addr, this->r_mem<LET>(esi_addr));
      break;
    }
    case 0x06: { // cmps
      uint32_t esi_addr = this->get_segment_offset() + (this->overrides.address_size ? this->regs.r_si() : this->regs.r_esi());
      uint32_t edi_addr = this->overrides.address_size ? this->regs.r_di() : this->regs.r_edi();
      this->regs.set_flags_integer_subtract<T>(this->r_mem<LET>(esi_addr), this->r_mem<LET>(edi_addr));
      break;
    }
    case 0x0A: { // stos
      uint32_t edi_addr = this->overrides.address_size ? this->regs.r_di() : this->regs.r_edi();
      this->w_mem<LET>(edi_addr, this->regs.r_eax());
      esi_delta = 0;
      break;
    }
    case 0x0C: { // lods
      uint32_t esi_addr = this->get_segment_offset() + (this->overrides.address_size ? this->regs.r_si() : this->regs.r_esi());
      uint64_t mask = (1ULL << phosg::bits_for_type<T>)-1;
      uint64_t prev_eax = this->regs.r_eax();
      uint64_t value = this->r_mem<LET>(esi_addr);
      this->regs.w_eax((prev_eax & (~mask)) | (value & mask));
      edi_delta = 0;
      break;
    }
    case 0x0E: { // scas
      uint32_t edi_addr = this->overrides.address_size ? this->regs.r_di() : this->regs.r_edi();
      uint64_t mask = (1ULL << phosg::bits_for_type<T>)-1;
      uint64_t eax = this->regs.r_eax();
      uint64_t value = this->r_mem<LET>(edi_addr);
      this->regs.set_flags_integer_subtract<T>(eax & mask, value & mask);
      esi_delta = 0;
      break;
    }
    default:
      throw std::logic_error("Unhandled string opcode");
  }

  if (this->overrides.address_size) {
    this->regs.w_di(this->regs.r_di() + edi_delta);
    this->regs.w_si(this->regs.r_si() + esi_delta);
  } else {
    this->regs.w_edi(this->regs.r_edi() + edi_delta);
    this->regs.w_esi(this->regs.r_esi() + esi_delta);
  }
}

template <typename T, typename LET>
void X86Emulator::exec_rep_string_op_logic(uint8_t opcode) {
  // If the count is zero already, do nothing
  if ((this->overrides.address_size ? this->regs.r_cx() : this->regs.r_ecx()) == 0) {
    return;
  }

  if ((opcode & 0x06) == 6) { // cmps or scas
    bool expected_zf = this->overrides.repeat_z ? true : false;
    this->regs.replace_flag(Regs::ZF, expected_zf);
    if (this->overrides.address_size) {
      for (;
          this->regs.r_cx() && (this->regs.read_flag(Regs::ZF) == expected_zf);
          this->regs.w_cx(this->regs.r_cx() - 1)) {
        this->exec_string_op_logic<T, LET>(opcode);
      }
    } else {
      for (;
          this->regs.r_ecx() && (this->regs.read_flag(Regs::ZF) == expected_zf);
          this->regs.w_ecx(this->regs.r_ecx() - 1)) {
        this->exec_string_op_logic<T, LET>(opcode);
      }
    }
  } else {
    if (this->overrides.repeat_nz) {
      throw std::runtime_error("Invalid repne prefix on string operation");
    }
    if (this->overrides.address_size) {
      for (; this->regs.r_cx(); this->regs.w_cx(this->regs.r_cx() - 1)) {
        this->exec_string_op_logic<T, LET>(opcode);
      }
    } else {
      for (; this->regs.r_ecx(); this->regs.w_ecx(this->regs.r_ecx() - 1)) {
        this->exec_string_op_logic<T, LET>(opcode);
      }
    }
  }
}

void X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops(uint8_t opcode) {
  if (this->overrides.address_size) {
    throw std::runtime_error("String operation with overridden address size is not implemented");
  }

  if (!(opcode & 1)) {
    if (this->overrides.repeat_nz || this->overrides.repeat_z) {
      this->exec_rep_string_op_logic<uint8_t>(opcode);
    } else {
      this->exec_string_op_logic<uint8_t>(opcode);
    }
  } else if (this->overrides.operand_size) {
    if (this->overrides.repeat_nz || this->overrides.repeat_z) {
      this->exec_rep_string_op_logic<uint16_t>(opcode);
    } else {
      this->exec_string_op_logic<uint16_t>(opcode);
    }
  } else {
    if (this->overrides.repeat_nz || this->overrides.repeat_z) {
      this->exec_rep_string_op_logic<uint32_t>(opcode);
    } else {
      this->exec_string_op_logic<uint32_t>(opcode);
    }
  }
}

std::string X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops(DisassemblyState& s) {
  if (s.overrides.address_size) {
    return ".unknown  <<string operation with overridden address size>> // unimplemented";
  }
  if (s.overrides.lock) {
    return ".invalid  <<string operation with lock prefix>>";
  }

  std::string ret;
  const char* src_segment_name = s.overrides.overridden_segment_name();
  if (src_segment_name) {
    ret += std::format("{} ", src_segment_name);
  }

  if ((s.opcode & 6) == 6) { // cmps or scas
    if (s.overrides.repeat_z) {
      ret += "repz ";
    } else if (s.overrides.repeat_nz) {
      ret += "repnz ";
    }
  } else {
    if (s.overrides.repeat_z || s.overrides.repeat_nz) {
      ret += "rep ";
    }
  }

  static const char* opcode_names[8] = {nullptr, nullptr, "movs", "cmps", nullptr, "stos", "lods", "scas"};
  ret += opcode_names[(s.opcode >> 1) & 7];
  if (!(s.opcode & 1)) {
    ret += "b";
  } else if (s.overrides.operand_size) {
    ret += "w";
  } else {
    ret += "d";
  }
  return ret;
}

void X86Emulator::exec_A8_A9_test_eax_imm(uint8_t opcode) {
  if (!(opcode & 1)) {
    uint8_t v = this->fetch_instruction_byte();
    this->regs.set_flags_bitwise_result<uint8_t>(this->regs.r_al() & v);
  } else if (this->overrides.operand_size) {
    uint16_t v = this->fetch_instruction_word();
    this->regs.set_flags_bitwise_result<uint16_t>(this->regs.r_ax() & v);
  } else {
    uint32_t v = this->fetch_instruction_dword();
    this->regs.set_flags_bitwise_result<uint32_t>(this->regs.r_eax() & v);
  }
}

std::string X86Emulator::dasm_A8_A9_test_eax_imm(DisassemblyState& s) {
  if (!(s.opcode & 1)) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
    if (s.overrides.lock) {
      return std::format(".invalid  <<test al, 0x{:08X} with lock prefix>>", s.r.get_u8());
    } else {
      return std::format("test      al, 0x{:08X}", s.r.get_u8());
    }
  } else if (s.overrides.operand_size) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 2));
    if (s.overrides.lock) {
      return std::format(".invalid  <<test ax, 0x{:08X} with lock prefix>>", s.r.get_u16l());
    } else {
      return std::format("test      ax, 0x{:08X}", s.r.get_u16l());
    }
  } else {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 4));
    if (s.overrides.lock) {
      return std::format(".invalid  <<test eax, 0x{:08X} with lock prefix>>", s.r.get_u32l());
    } else {
      return std::format("test      eax, 0x{:08X}", s.r.get_u32l());
    }
  }
}

void X86Emulator::exec_B0_to_BF_mov_imm(uint8_t opcode) {
  uint8_t which = opcode & 7;
  if (!(opcode & 8)) {
    this->regs.write8(which, this->fetch_instruction_byte());
  } else if (this->overrides.operand_size) {
    this->regs.write16(which, this->fetch_instruction_word());
  } else {
    this->regs.write32(which, this->fetch_instruction_dword());
  }
}

std::string X86Emulator::dasm_B0_to_BF_mov_imm(DisassemblyState& s) {
  const char* reg_name;
  uint32_t value;
  uint8_t hex_places;
  if (!(s.opcode & 8)) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
    reg_name = name_for_reg(s.opcode & 7, 8);
    value = s.r.get_u8();
    hex_places = 2;
  } else if (s.overrides.operand_size) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 2));
    reg_name = name_for_reg(s.opcode & 7, 16);
    value = s.r.get_u16l();
    hex_places = 4;
  } else {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 4));
    reg_name = name_for_reg(s.opcode & 7, 32);
    value = s.r.get_u32l();
    hex_places = 8;
  }
  if (s.overrides.lock) {
    return std::format(".invalid  <<mov {}, 0x{:0{}X} with lock prefix>>", reg_name, value, hex_places);
  } else {
    return std::format("mov       {}, 0x{:0{}X}", reg_name, value, hex_places);
  }
}

template <typename T>
T X86Emulator::exec_bit_shifts_logic(
    uint8_t what,
    T value,
    uint8_t distance,
    bool distance_is_cl) {
  switch (what) {
    case 0: // rol
    case 1: // ror
      // Note: The x86 manual says if size=8 or size=16, then the distance is ANDed with 0x1F, then MOD'ed by 8 or 16.
      // Even though this is logically the same as ANDing with a smaller mask, the AND result is used for checking if a
      // shift needs to be done at all (and flags should be modified), and then the MOD result is used to actually do
      // the shift. This means that, for example, when rotating a 16-bit register by 16 bits, the register's value is
      // unchanged but CF SHOULD be overwritten (and maybe OF too, depending on which undefined behavior we're doing).
      distance &= 0x1F;
      if (distance) {
        uint8_t shift_distance = distance & (phosg::bits_for_type<T> - 1);
        value = what
            ? (value >> shift_distance) | (value << (phosg::bits_for_type<T> - shift_distance))
            : (value << shift_distance) | (value >> (phosg::bits_for_type<T> - shift_distance));
        // The Windows ARM emulator has some odd behavior with the CF and OF flags here which doesn't seem to conform
        // to the manual. Specifically, it doesn't set CF if the distance is immediate (not from cl) and the shift
        // distance is zero (which can happen when e.g. shifting a 16-bit register by 0x10).
        if (this->behavior != Behavior::WINDOWS_ARM_EMULATOR || distance_is_cl || (shift_distance != 0)) {
          this->regs.replace_flag(Regs::CF, what ? (!!(value & phosg::msb_for_type<T>)) : (value & 1));
        }
        if ((shift_distance == 1) ||
            (distance != 0 && this->behavior == Behavior::WINDOWS_ARM_EMULATOR && distance_is_cl)) {
          this->regs.replace_flag(Regs::OF, what ? (!!((value ^ (value << 1)) & phosg::msb_for_type<T>)) : (((value >> (phosg::bits_for_type<T> - 1)) ^ value) & 1));
        }
      }
      break;
    case 2: // rcl
    case 3: { // rcr
      bool is_rcr = (what & 1);
      bool cf = this->regs.read_flag(Regs::CF);
      distance &= 0x1F;
      uint8_t shift_distance = distance % (phosg::bits_for_type<T> + 1);
      if (is_rcr &&
          ((shift_distance == 1) ||
              ((distance != 0) && (this->behavior == Behavior::WINDOWS_ARM_EMULATOR) && distance_is_cl))) {
        this->regs.replace_flag(Regs::OF, (!!(value & phosg::msb_for_type<T>) != cf));
      }
      for (uint8_t c = shift_distance; c; c--) {
        bool temp_cf = is_rcr ? (value & 1) : (!!(value & phosg::msb_for_type<T>));
        value = is_rcr ? ((value >> 1) | (cf << (phosg::bits_for_type<T> - 1))) : ((value << 1) | cf);
        cf = temp_cf;
      }
      this->regs.replace_flag(Regs::CF, cf);
      if (!is_rcr &&
          ((shift_distance == 1) ||
              ((distance != 0) && (this->behavior == Behavior::WINDOWS_ARM_EMULATOR) && distance_is_cl))) {
        this->regs.replace_flag(Regs::OF, (!!(value & phosg::msb_for_type<T>) != cf));
      }
      break;
    }
    case 4: // shl/sal
    case 5: // shr
    case 6: // sal/shl
    case 7: { // sar
      bool is_right_shift = (what & 1);
      bool is_signed = (what & 2);
      bool cf = this->regs.read_flag(Regs::CF);
      T orig_value = value;
      uint8_t shift_distance = distance & 0x1F;
      for (uint8_t c = shift_distance; c; c--) {
        if (!is_right_shift) {
          cf = !!(value & phosg::msb_for_type<T>);
          value <<= 1;
        } else {
          cf = value & 1;
          value >>= 1;
          if (is_signed && (value & ((phosg::msb_for_type<T>) >> 1))) {
            value |= phosg::msb_for_type<T>;
          }
        }
      }
      this->regs.replace_flag(Regs::CF, cf);
      // If the distance came from cl, the Windows ARM emulator writes OF if the distance is nonzero. But if the
      // distance didn't come from cl, it writes different values (below).
      if ((shift_distance == 1) ||
          ((shift_distance != 0) && (this->behavior == Behavior::WINDOWS_ARM_EMULATOR) && distance_is_cl)) {
        if (!is_right_shift) {
          this->regs.replace_flag(Regs::OF, !!(value & phosg::msb_for_type<T>) != cf);
        } else {
          if (is_signed) {
            this->regs.replace_flag(Regs::OF, false);
          } else {
            this->regs.replace_flag(Regs::OF, !!(orig_value & phosg::msb_for_type<T>));
          }
        }
      } else if ((shift_distance != 0) && (this->behavior == Behavior::WINDOWS_ARM_EMULATOR) && !distance_is_cl) {
        if (!is_right_shift) {
          this->regs.replace_flag(Regs::OF, !!(value & phosg::msb_for_type<T>) != cf);
        } else {
          this->regs.replace_flag(Regs::OF, false);
        }
      }
      if (distance & 0x1F) {
        this->regs.set_flags_integer_result<T>(value);
      }
      // Technically AF is undefined here. We just leave it alone.
      break;
    }
    default:
      throw std::logic_error("non_ea_reg is not valid");
  }
  return value;
}

static const std::array<const char* const, 8> bit_shift_opcode_names = {
    "rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar"};

void X86Emulator::exec_C0_C1_bit_shifts(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();
  uint8_t distance = this->fetch_instruction_byte();

  if (!(opcode & 1)) {
    this->w_ea8(rm, this->exec_bit_shifts_logic<uint8_t>(rm.non_ea_reg, this->r_ea8(rm), distance, false));
  } else if (this->overrides.operand_size) {
    this->w_ea16(rm, this->exec_bit_shifts_logic<uint16_t>(rm.non_ea_reg, this->r_ea16(rm), distance, false));
  } else {
    this->w_ea32(rm, this->exec_bit_shifts_logic<uint32_t>(rm.non_ea_reg, this->r_ea32(rm), distance, false));
  }
}

std::string X86Emulator::dasm_C0_C1_bit_shifts(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
  uint8_t distance = s.r.get_u8();
  const char* op_name = bit_shift_opcode_names[rm.non_ea_reg];
  auto rm_ea_str = s.rm_ea_str(rm, s.standard_operand_size(), 0);
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} {}, {} with lock prefix>>", op_name, rm_ea_str, distance);
  } else {
    return std::format("{:<10}{}, {}", op_name, rm_ea_str, distance);
  }
}

void X86Emulator::exec_C2_C3_CA_CB_ret(uint8_t opcode) {
  if (opcode & 8) {
    throw std::runtime_error("Far return is not implemented");
  }
  uint32_t new_eip = this->overrides.operand_size ? this->pop<phosg::le_uint16_t>() : this->pop<phosg::le_uint32_t>();
  if (!(opcode & 1)) {
    this->regs.w_esp(this->regs.r_esp() + this->fetch_instruction_word());
  }
  this->regs.eip = new_eip;
}

std::string X86Emulator::dasm_C2_C3_CA_CB_ret(DisassemblyState& s) {
  if (s.overrides.lock) {
    return ".invalid  <<ret/retw/retf with lock prefix>>";
  }
  std::string op_name = "ret";
  if (s.opcode & 8) {
    op_name += "f";
  }
  if (s.overrides.operand_size) {
    op_name += "w";
  }
  auto annotation = s.annotation_for_rm_ea(DecodedRM(4, 0), 32);
  if (s.opcode & 1) {
    return annotation.empty() ? op_name : std::format("{:<9}{}", op_name, annotation);
  } else {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 2));
    return std::format("{:<10}0x{:04X}{}", op_name, s.r.get_u16l(), s.annotation_for_rm_ea(DecodedRM(4, 0), 32));
  }
}

void X86Emulator::exec_C6_C7_mov_rm_imm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();
  if (rm.non_ea_reg != 0) {
    throw std::runtime_error("Invalid mov r/m, imm with non_ea_reg != 0");
  }

  if (!(opcode & 1)) {
    this->w_ea8(rm, this->fetch_instruction_byte());
  } else if (this->overrides.operand_size) {
    this->w_ea16(rm, this->fetch_instruction_word());
  } else {
    this->w_ea32(rm, this->fetch_instruction_dword());
  }
}

std::string X86Emulator::dasm_C6_C7_mov_rm_imm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  if (rm.non_ea_reg != 0) {
    return ".invalid  <<mov r/m, imm with non_ea_reg != 0>>";
  }
  uint8_t operand_size = s.standard_operand_size();
  s.imm_offsets.emplace(std::make_pair(s.r.where(), operand_size / 8));
  auto rm_ea_str = s.rm_ea_str(rm, operand_size, 0);
  std::string imm_str;
  if (operand_size == 8) {
    imm_str = phosg::hex<uint8_t>(get_operand(s.r, operand_size));
  } else if (operand_size == 16) {
    imm_str = phosg::hex<uint16_t>(get_operand(s.r, operand_size));
  } else if (operand_size == 32) {
    imm_str = phosg::hex<uint32_t>(get_operand(s.r, operand_size));
  } else {
    throw std::logic_error("Invalid operand size");
  }
  if (s.overrides.lock) {
    return std::format(".invalid  <<mov {}, {} with lock prefix>>", rm_ea_str, imm_str);
  } else {
    return std::format("mov       {}, {}", rm_ea_str, imm_str);
  }
}

void X86Emulator::exec_C8_enter(uint8_t) {
  uint16_t size = this->fetch_instruction_word();
  uint8_t nest_level = this->fetch_instruction_byte();
  // TODO: Be unlazy and write this opcode
  throw std::runtime_error(std::format("Unimplemented opcode: enter 0x{:04X} 0x{:02X}", size, nest_level));
}

std::string X86Emulator::dasm_C8_enter(DisassemblyState& s) {
  s.imm_offsets.emplace(std::make_pair(s.r.where(), 2));
  uint16_t size = s.r.get_u16l();
  s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
  uint8_t nest_level = s.r.get_u8();
  if (s.overrides.lock) {
    return std::format(".invalid  <<enter 0x{:04X}, 0x{:02X} with lock prefix>>", size, nest_level);
  } else {
    return std::format("enter{:c}    0x{:04X}, 0x{:02X}", s.overrides.operand_size ? 'w' : ' ', size, nest_level);
  }
}

void X86Emulator::exec_C9_leave(uint8_t) {
  this->regs.w_esp(this->regs.r_ebp());
  if (this->overrides.operand_size) {
    this->regs.w_bp(this->pop<phosg::le_uint16_t>());
  } else {
    this->regs.w_ebp(this->pop<phosg::le_uint32_t>());
  }
}

std::string X86Emulator::dasm_C9_leave(DisassemblyState& s) {
  // TODO: Add annotations for ESP reads here
  if (s.overrides.lock) {
    return ".invalid  <<leave with lock prefix>>";
  } else if (s.overrides.operand_size) {
    return "leavew";
  } else {
    return "leave";
  }
}

void X86Emulator::exec_CC_CD_int(uint8_t opcode) {
  uint8_t int_num = (opcode & 1) ? this->fetch_instruction_byte() : 3;
  if (this->syscall_handler) {
    this->syscall_handler(*this, int_num);
  } else {
    this->exec_unimplemented(opcode);
  }
}

std::string X86Emulator::dasm_CC_CD_int(DisassemblyState& s) {
  if (!(s.opcode & 1)) {
    return s.overrides.lock ? ".invalid  <<int 0x03 with lock prefix>>" : "int       0x03";
  } else {
    uint8_t int_num = s.r.get_u8();
    return s.overrides.lock
        ? std::format(".invalid  <<int 0x{:02X} with lock prefix>>", int_num)
        : std::format("int       0x{:02X}", int_num);
  }
}

void X86Emulator::exec_CE_into(uint8_t) {
  throw std::runtime_error("into opcode is not implemented");
}

std::string X86Emulator::dasm_CE_into(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<into with lock prefix>>" : "into";
}

void X86Emulator::exec_CF_iret(uint8_t) {
  throw std::runtime_error("iret opcode is not implemented");
}

std::string X86Emulator::dasm_CF_iret(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<iret with lock prefix>>" : "iret";
}

void X86Emulator::exec_D0_to_D3_bit_shifts(uint8_t opcode) {
  bool distance_is_cl = (opcode & 2);
  uint8_t distance = distance_is_cl ? this->regs.r_cl() : 1;
  auto rm = this->fetch_and_decode_rm();
  if (!(opcode & 1)) {
    this->w_ea8(rm, this->exec_bit_shifts_logic<uint8_t>(rm.non_ea_reg, this->r_ea8(rm), distance, distance_is_cl));
  } else if (this->overrides.operand_size) {
    this->w_ea16(rm, this->exec_bit_shifts_logic<uint16_t>(rm.non_ea_reg, this->r_ea16(rm), distance, distance_is_cl));
  } else {
    this->w_ea32(rm, this->exec_bit_shifts_logic<uint32_t>(rm.non_ea_reg, this->r_ea32(rm), distance, distance_is_cl));
  }
}

std::string X86Emulator::dasm_D0_to_D3_bit_shifts(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  const char* op_name = bit_shift_opcode_names[rm.non_ea_reg];
  auto rm_ea_str = s.rm_ea_str(rm, s.standard_operand_size(), 0);
  const char* dist_str = ((s.opcode & 2) ? "cl" : "1");
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} {}, {} with lock prefix>>", op_name, rm_ea_str, dist_str);
  } else {
    return std::format("{:<10}{}, {}", op_name, rm_ea_str, dist_str);
  }
}

void X86Emulator::exec_D4_amx_aam(uint8_t) {
  uint8_t base = this->fetch_instruction_byte();
  if (base == 0) {
    throw std::runtime_error("Division by zero in amx/aam");
  }
  this->regs.w_ah(this->regs.r_al() / base);
  this->regs.w_al(this->regs.r_al() % base);
  this->regs.set_flags_integer_result<uint8_t>(this->regs.r_al());
}

std::string X86Emulator::dasm_D4_amx_aam(DisassemblyState& s) {
  uint8_t base = s.r.get_u8();
  if (base == 10) {
    return s.overrides.lock ? ".invalid  <<aam with lock prefix>>" : "aam";
  } else {
    return s.overrides.lock
        ? std::format(".invalid  <<amx {} with lock prefix>>", base)
        : std::format("amx       {} // unofficial mnemonic (aam with non-10 base)", base);
  }
}

void X86Emulator::exec_D5_adx_aad(uint8_t) {
  uint8_t base = this->fetch_instruction_byte();
  this->regs.w_al(this->regs.r_al() + (this->regs.r_ah() * base));
  this->regs.w_ah(0);
  this->regs.set_flags_integer_result<uint8_t>(this->regs.r_al());
}

std::string X86Emulator::dasm_D5_adx_aad(DisassemblyState& s) {
  uint8_t base = s.r.get_u8();
  if (base == 10) {
    return s.overrides.lock ? ".invalid  <<aad with lock prefix>>" : "aad";
  } else {
    return s.overrides.lock
        ? std::format(".invalid  <<adx {} with lock prefix>>", base)
        : std::format("adx       {} // unofficial mnemonic (aad with non-10 base)", base);
  }
}

void X86Emulator::exec_D8_DC_float_basic_math(uint8_t) {
  throw std::runtime_error("Floating-point opcodes are not implemented");
}

std::string X86Emulator::dasm_D8_DC_float_basic_math(DisassemblyState& s) {
  bool is_DC = (s.opcode == 0xDC);
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  if (s.overrides.lock) {
    return std::format(".invalid  <<D8/DC {} with lock prefix>>", s.rm_ea_str(rm, 64, RMF::EA_ST | RMF::SUPPRESS_OPERAND_SIZE));
  }

  switch (rm.non_ea_reg) {
    case 0:
    case 1:
      if (!is_DC || rm.has_mem_ref()) {
        return std::format("{:<10}st0, {}",
            (rm.non_ea_reg == 1 ? "fmul" : "fadd"), s.rm_ea_str(rm, is_DC ? 64 : 32, RMF::EA_ST));
      } else {
        return std::format("{:<10}{}, st0", (rm.non_ea_reg == 1 ? "fmul" : "fadd"), s.rm_ea_str(rm, 80, RMF::EA_ST));
      }
    case 2:
    case 3:
      return std::format("{:<10}st0, {}",
          (rm.non_ea_reg == 3 ? "fcomp" : "fcom"), s.rm_ea_str(rm, is_DC ? 64 : 32, RMF::EA_ST));
    case 4:
    case 5:
    case 6:
    case 7: {
      bool is_r = (rm.has_mem_ref() ? 0 : is_DC) ^ (rm.non_ea_reg & 1);
      std::string name = std::format("f{}{}", ((rm.non_ea_reg & 2) ? "div" : "sub"), (is_r ? 'r' : ' '));
      if (!is_DC || rm.has_mem_ref()) {
        return std::format("{:<10}st0, {}", name, s.rm_ea_str(rm, is_DC ? 64 : 32, RMF::EA_ST));
      } else {
        return std::format("{:<10}{}, st0", name, s.rm_ea_str(rm, 80, RMF::EA_ST));
      }
    }
    default:
      throw std::logic_error("Invalid subopcode number");
  }
}

void X86Emulator::exec_D9_DD_float_moves_and_analytical_math(uint8_t) {
  throw std::runtime_error("Floating-point opcodes are not implemented");
}

std::string X86Emulator::dasm_D9_DD_float_moves_and_analytical_math(DisassemblyState& s) {
  bool is_DD = (s.opcode == 0xDD);
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  if (s.overrides.lock) {
    return std::format(".invalid  <<DD {} with lock prefix>>", s.rm_ea_str(rm, 64, RMF::EA_ST | RMF::SUPPRESS_OPERAND_SIZE));
  }

  switch (rm.non_ea_reg) {
    case 0:
      if (!is_DD || rm.has_mem_ref()) {
        uint8_t operand_size = is_DD ? 64 : 32;
        return "fld       st0, " + s.rm_ea_str(rm, operand_size, RMF::EA_ST);
      } else {
        return "ffree     " + s.rm_ea_str(rm, 80, RMF::EA_ST);
      }
    case 1:
      if (!rm.has_mem_ref()) {
        return "fxch      st0, " + s.rm_ea_str(rm, 80, RMF::EA_ST);
      } else if (is_DD) {
        return "fisttp    " + s.rm_ea_str(rm, 64, 0) + ", st0";
      } else {
        return ".invalid  <<D9/1>>";
      }
    case 2:
      if (rm.has_mem_ref()) {
        return "fst       " + s.rm_ea_str(rm, (is_DD ? 64 : 32), RMF::EA_ST) + ", st0";
      } else if (!is_DD) {
        if (rm.ea_reg != 0) {
          return ".invalid  <<fst with non-st0 as dest arg>>";
        } else {
          return "fnop";
        }
      } else if (rm.ea_reg != 0) {
        return "fst       " + s.rm_ea_str(rm, 80, RMF::EA_ST) + ", st0";
      } else {
        return "fnop";
      }
    case 3:
      if (rm.has_mem_ref()) {
        return "fstp      " + s.rm_ea_str(rm, (is_DD ? 64 : 32), RMF::EA_ST) + ", st0";
      } else if (!is_DD) {
        if (rm.ea_reg != 0) {
          return ".invalid  <<fstp with non-st0 as dest arg>>";
        } else {
          return "fstp      st0, st0";
        }
      } else {
        return "fstp      " + s.rm_ea_str(rm, 80, RMF::EA_ST) + ", st0";
      }
    case 4:
      if (is_DD) {
        if (rm.has_mem_ref()) {
          return "frstor    " + s.rm_ea_str(rm, 0, RMF::SUPPRESS_OPERAND_SIZE);
        } else {
          return "fucom     st0, " + s.rm_ea_str(rm, 0, RMF::EA_ST);
        }
      } else {
        if (rm.has_mem_ref()) {
          return "fldenv    " + s.rm_ea_str(rm, 0, RMF::SUPPRESS_OPERAND_SIZE);
        } else if (rm.ea_reg == 0) {
          return "fchs      st0";
        } else if (rm.ea_reg == 1) {
          return "fabs      st0";
        } else if (rm.ea_reg == 4) {
          return "ftst      st0";
        } else if (rm.ea_reg == 5) {
          return "fxam      st0";
        } else {
          return ".invalid  <<fldenv meta variants>>";
        }
      }
    case 5:
      if (is_DD) {
        if (rm.has_mem_ref()) {
          return ".invalid  <<fucomp with memory reference>>";
        } else {
          return "fucomp    st0, " + s.rm_ea_str(rm, 0, RMF::EA_ST);
        }
      } else {
        if (rm.has_mem_ref()) {
          return "fldcw     " + s.rm_ea_str(rm, 16, 0);
        } else {
          static const char* names[8] = {
              "fld1      st0",
              "fldl2t    st0",
              "fldl2e    st0",
              "fldpi     st0",
              "fldlg2    st0",
              "fldln2    st0",
              "fldz      st0",
              ".invalid  <<load float constant>>",
          };
          return names[rm.ea_reg];
        }
      }
    case 6:
      if (is_DD) {
        if (rm.has_mem_ref()) {
          return "fnsave    " + s.rm_ea_str(rm, 0, RMF::SUPPRESS_OPERAND_SIZE);
        } else {
          return ".invalid  <<fnsave with register reference>>";
        }
      } else {
        if (rm.has_mem_ref()) {
          return "fnstenv   " + s.rm_ea_str(rm, 0, RMF::SUPPRESS_OPERAND_SIZE);
        } else {
          static const char* names[8] = {
              "f2xm1     st0",
              "fyl2x     st1, st0",
              "fptan     st0",
              "fpatan    st1, st0",
              "fxtract   st0",
              "fprem1    st0, st1",
              "fdecstp",
              "fincstp",
          };
          return names[rm.ea_reg];
        }
      }
    case 7:
      if (is_DD) {
        if (rm.has_mem_ref()) {
          return "fnstsw    " + s.rm_ea_str(rm, 16, 0);
        } else {
          return ".invalid  <<fnsave with register reference>>";
        }
      } else {
        if (rm.has_mem_ref()) {
          return "fnstcw    " + s.rm_ea_str(rm, 16, 0);
        } else {
          static const char* names[8] = {
              "fprem     st0, st1",
              "fyl2xp1   st1, st0",
              "fsqrt     st0",
              "fsincos   st0",
              "frndint   st0",
              "fscale    st0, st1",
              "fsin      st0",
              "fcos      st0",
          };
          return names[rm.ea_reg];
        }
      }
    default:
      throw std::logic_error("Invalid subopcode number");
  }
}

void X86Emulator::exec_DA_DB_float_cmov_and_int_math(uint8_t) {
  throw std::runtime_error("Floating-point opcodes are not implemented");
}

std::string X86Emulator::dasm_DA_DB_float_cmov_and_int_math(DisassemblyState& s) {
  bool is_DB = (s.opcode & 1);
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  if (s.overrides.lock) {
    return std::format(".invalid  <<DA/DB {} with lock prefix>>", s.rm_ea_str(rm, 64, RMF::EA_ST | RMF::SUPPRESS_OPERAND_SIZE));
  }

  switch (rm.non_ea_reg) {
    case 0:
      if (rm.has_mem_ref()) {
        return std::string(is_DB ? "fild      " : "fiadd     ") + "st0, " + s.rm_ea_str(rm, 32, 0);
      } else {
        return std::string(is_DB ? "fcmovnb   " : "fcmovb    ") + "st0, " + s.rm_ea_str(rm, 32, RMF::EA_ST);
      }
    case 1:
      if (rm.has_mem_ref()) {
        if (is_DB) {
          return "fisttp    " + s.rm_ea_str(rm, 32, 0) + ", st0";
        } else {
          return "fimul     st0, " + s.rm_ea_str(rm, 32, 0);
        }
      } else {
        return std::string(is_DB ? "fcmovne   " : "fcmove    ") + "st0, " + s.rm_ea_str(rm, 32, RMF::EA_ST);
      }
    case 2:
    case 3: {
      bool is_3 = (rm.non_ea_reg & 1);
      if (rm.has_mem_ref()) {
        if (is_DB) {
          return (is_3 ? "fistp     " : "fist      ") + s.rm_ea_str(rm, 32, 0) + ", st0";
        } else {
          return (is_3 ? "ficomp    st0, " : "ficom     st0, ") + s.rm_ea_str(rm, 32, 0);
        }
      } else {
        const char* name = is_3
            ? (is_DB ? "fcmovnu   st0, " : "fcmovu    st0, ")
            : (is_DB ? "fcmovnbe  st0, " : "fcmovbe   st0, ");
        return name + s.rm_ea_str(rm, 32, RMF::EA_ST);
      }
    }
    case 4:
    case 5: {
      bool is_5 = (rm.non_ea_reg & 1);
      if (is_DB) {
        if (is_5) {
          return (rm.has_mem_ref() ? "fld       st0, " : "fucomi    st0, ") + s.rm_ea_str(rm, 80, RMF::EA_ST);
        } else if (rm.has_mem_ref()) {
          return ".invalid  <<fneni variant with memory reference>>";
        } else {
          static const char* names[8] = {
              "fneni",
              "fndisi",
              "fnclex",
              "fninit",
              "fnsetpm",
              "frstpm",
              ".invalid  <<fneni variant 6>>",
              ".invalid  <<fneni variant 7>>",
          };
          return names[rm.ea_reg];
        }
      } else {
        if (rm.has_mem_ref()) {
          return (is_5 ? "fisubr    st0, " : "fisub     st0, ") + s.rm_ea_str(rm, 32, 0);
        } else if (rm.ea_reg == 1 && rm.non_ea_reg == 5 && !rm.has_mem_ref()) { // r/m byte == E9
          return "fucompp   st0, st1";
        } else {
          return ".invalid  <<fsubr/fucompp variant>>";
        }
      }
    }
    case 6:
    case 7: {
      bool is_7 = (rm.non_ea_reg & 1);
      if (is_DB) {
        if (is_7) {
          if (!rm.has_mem_ref()) {
            return ".invalid  <<fstp with register reference>>";
          } else {
            return "fstp      " + s.rm_ea_str(rm, 80, 0) + ", st0";
          }
        } else {
          if (rm.has_mem_ref()) {
            return ".invalid  <<fcomi with memory reference>>";
          } else {
            return "fcomi     st0, " + s.rm_ea_str(rm, 80, RMF::EA_ST);
          }
        }
      } else {
        if (!rm.has_mem_ref()) {
          return ".invalid  <<fidiv/fidivr with register reference>>";
        } else {
          return (is_7 ? "fidivr    st0, " : "fidiv     st0, ") + s.rm_ea_str(rm, 32, 0);
        }
      }
    }
    default:
      throw std::logic_error("Invalid subopcode number");
  }
}

void X86Emulator::exec_DE_float_misc1(uint8_t) {
  throw std::runtime_error("Floating-point opcodes are not implemented");
}

std::string X86Emulator::dasm_DE_float_misc1(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  if (s.overrides.lock) {
    return std::format(".invalid  <<DE {} with lock prefix>>", s.rm_ea_str(rm, 64, RMF::EA_ST | RMF::SUPPRESS_OPERAND_SIZE));
  }

  switch (rm.non_ea_reg) {
    case 0:
    case 1: {
      std::string op = (rm.non_ea_reg & 1) ? "mul" : "add";
      if (rm.has_mem_ref()) {
        return "fi" + op + "     st0, " + s.rm_ea_str(rm, 16, 0);
      } else {
        return "f" + op + "p     " + s.rm_ea_str(rm, 16, RMF::EA_ST) + ", st0";
      }
    }
    case 2:
    case 3: {
      if (rm.has_mem_ref()) {
        std::string op = (rm.non_ea_reg & 1) ? "p" : " ";
        return "ficom" + op + "    st0, " + s.rm_ea_str(rm, 16, 0);
      } else if ((rm.non_ea_reg == 3) && (rm.ea_reg == 1)) {
        return "fcompp    st0, st1";
      } else {
        return ".invalid  <<ficom/fcompp variant>>";
      }
    }
    case 4:
    case 5:
    case 6:
    case 7:
      if (rm.has_mem_ref()) {
        static const char* names[4] = {"fisub     st0, ", "fisubr    st0, ", "fidiv     st0, ", "fidivr    st0, "};
        return names[rm.non_ea_reg - 4] + s.rm_ea_str(rm, 16, 0);
      } else {
        static const char* names[4] = {"fsubrp    ", "fsubp     ", "fdivrp    ", "fdivp     "};
        return names[rm.non_ea_reg - 4] + s.rm_ea_str(rm, 16, RMF::EA_ST) + ", st0";
      }
    default:
      throw std::logic_error("Invalid subopcode number");
  }
}

void X86Emulator::exec_DF_float_misc2(uint8_t) {
  throw std::runtime_error("Floating-point opcodes are not implemented");
}

std::string X86Emulator::dasm_DF_float_misc2(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  if (s.overrides.lock) {
    return std::format(".invalid  <<DF {} with lock prefix>>", s.rm_ea_str(rm, 64, RMF::EA_ST | RMF::SUPPRESS_OPERAND_SIZE));
  }

  switch (rm.non_ea_reg) {
    case 0:
      if (rm.has_mem_ref()) {
        return "fild      st0, " + s.rm_ea_str(rm, 16, 0);
      } else {
        return "ffreep    " + s.rm_ea_str(rm, 0, RMF::EA_ST);
      }
    case 1:
      if (rm.has_mem_ref()) {
        return "fisttp    " + s.rm_ea_str(rm, 16, 0) + ", st0";
      } else {
        return "fxch7     st0, " + s.rm_ea_str(rm, 0, RMF::EA_ST);
      }
    case 2:
    case 3:
      if (rm.has_mem_ref()) {
        return ((rm.non_ea_reg & 1) ? "fistp     " : "fist      ") + s.rm_ea_str(rm, 16, 0) + ", st0";
      } else {
        return ".invalid  <<fist/fistp with register reference>>";
      }
    case 4:
      if (rm.has_mem_ref()) {
        return "fbld      st0, " + s.rm_ea_str(rm, 80, 0);
      } else if (rm.ea_reg == 0) {
        return "fnstsw    ax";
      } else {
        return ".invalid  <<fist/fistp with register reference>>";
      }
    case 5:
      if (rm.has_mem_ref()) {
        return "fild      st0, " + s.rm_ea_str(rm, 64, 0);
      } else {
        return "fucomip   st0, " + s.rm_ea_str(rm, 80, RMF::EA_ST);
      }
    case 6:
      if (rm.has_mem_ref()) {
        return "fbstp     " + s.rm_ea_str(rm, 80, 0) + ", st0";
      } else {
        return "fcomip    st0, " + s.rm_ea_str(rm, 80, RMF::EA_ST);
      }
    case 7:
      if (rm.has_mem_ref()) {
        return "fistp     " + s.rm_ea_str(rm, 64, 0) + ", st0";
      } else {
        return ".invalid  <<fistp with register reference>>";
      }
    default:
      throw std::logic_error("Invalid subopcode number");
  }
}

void X86Emulator::exec_E0_to_E3_jecx_loop_mnemonics(uint8_t) {
  throw std::runtime_error("jecx/loop opcodes not implemented");
}

std::string X86Emulator::dasm_E0_to_E3_jecx_loop_mnemonics(DisassemblyState& s) {
  static constexpr std::array<const char*, 4> op_names32ecx{"loopnz", "loopz", "loop", "jecxz"}; // No overrides
  static constexpr std::array<const char*, 4> op_names32cx{"loopnzcx", "loopzcx", "loopcx", "jcxz"}; // Address override
  static constexpr std::array<const char*, 4> op_names16ecx{"loopnz16", "loopz16", "loop16", "jecxz16"}; // Operand size override
  static constexpr std::array<const char*, 4> op_names16cx{"loopnzcx16", "loopzcx16", "loopcx16", "jcxz16"}; // Both overrides
  const char* op_name = s.overrides.address_size
      ? (s.overrides.operand_size ? op_names16cx[s.opcode & 3] : op_names32cx[s.opcode & 3])
      : (s.overrides.operand_size ? op_names16ecx[s.opcode & 3] : op_names32ecx[s.opcode & 3]);
  s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
  uint32_t offset = phosg::sign_extend<uint32_t, uint8_t>(s.r.get_u8());
  uint32_t dest = s.start_address + s.r.where() + offset;
  if (s.overrides.operand_size) {
    dest &= 0x0000FFFF;
  }
  s.branch_refs[dest].branch_addrs.emplace(s.start_address + s.r.where() - 2 - s.overrides.prefix_bytes);
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} 0x{:08X} with lock prefix>>", op_name, dest);
  } else if (s.overrides.segment != Segment::NONE) {
    return std::format("{} {:<7}0x{:08X}{}",
        s.overrides.overridden_segment_name(), op_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  } else {
    return std::format("{:<10}0x{:08X}{}", op_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  }
}

void X86Emulator::exec_E4_E5_EC_ED_in(uint8_t) {
  throw std::runtime_error("Port I/O is not implemented");
}

std::string X86Emulator::dasm_E4_E5_EC_ED_in(DisassemblyState& s) {
  uint8_t operand_size = s.standard_operand_size();
  if (s.opcode & 8) {
    if (s.overrides.lock) {
      return std::format(".invalid  <<in {}, dx with lock prefix>>", name_for_reg(0, operand_size));
    } else {
      return std::format("in        {}, dx", name_for_reg(0, operand_size));
    }
  } else {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
    if (s.overrides.lock) {
      return std::format(".invalid  <<in {}, 0x{:02X} with lock prefix>>", name_for_reg(0, operand_size), s.r.get_u8());
    } else {
      return std::format("in        {}, 0x{:02X}", name_for_reg(0, operand_size), s.r.get_u8());
    }
  }
}

void X86Emulator::exec_E6_E7_EE_EF_out(uint8_t) {
  throw std::runtime_error("Port I/O is not implemented");
}

std::string X86Emulator::dasm_E6_E7_EE_EF_out(DisassemblyState& s) {
  uint8_t operand_size = s.standard_operand_size();
  if (s.opcode & 8) {
    if (s.overrides.lock) {
      return std::format(".invalid  <<out dx, {} with lock prefix>>", name_for_reg(0, operand_size));
    } else {
      return std::format("out       dx, {}", name_for_reg(0, operand_size));
    }
  } else {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
    if (s.overrides.lock) {
      return std::format(".invalid  <<out 0x{:02X}, {} with lock prefix>>", s.r.get_u8(), name_for_reg(0, operand_size));
    } else {
      return std::format("out       0x{:02X}, {}", s.r.get_u8(), name_for_reg(0, operand_size));
    }
  }
}

void X86Emulator::exec_E8_E9_call_jmp(uint8_t opcode) {
  uint32_t offset = this->overrides.operand_size ? this->fetch_instruction_word() : this->fetch_instruction_dword();

  if (!(opcode & 1)) {
    if (this->overrides.operand_size) {
      this->push<phosg::le_uint16_t>(this->regs.eip);
    } else {
      this->push<phosg::le_uint32_t>(this->regs.eip);
    }
  }
  if (this->overrides.operand_size) {
    this->regs.eip = (this->regs.eip + offset) & 0xFFFF;
  } else {
    this->regs.eip += offset;
  }
}

std::string X86Emulator::dasm_E8_E9_call_jmp(DisassemblyState& s) {
  uint32_t src_addr = s.start_address + s.r.where() - 1 - s.overrides.prefix_bytes;
  s.imm_offsets.emplace(std::make_pair(s.r.where(), s.overrides.operand_size ? 2 : 4));
  uint32_t offset = s.overrides.operand_size ? phosg::sign_extend<uint32_t, uint16_t>(s.r.get_u16l()) : s.r.get_u32l();

  const char* opcode_name = (s.opcode & 1)
      ? (s.overrides.operand_size ? "jmpw" : "jmp")
      : (s.overrides.operand_size ? "callw" : "call");
  uint32_t dest = s.start_address + s.r.where() + offset;
  if (s.overrides.operand_size) {
    dest &= 0x0000FFFF;
  }
  if (s.opcode & 1) {
    s.branch_refs[dest].branch_addrs.emplace(src_addr);
  } else {
    s.branch_refs[dest].call_addrs.emplace(src_addr);
  }

  if (s.overrides.lock) {
    return std::format(".invalid  <<{} 0x{:08X} with lock prefix>>", opcode_name, dest);
  } else if (s.overrides.segment != Segment::NONE) {
    return std::format("{} {:<7}0x{:08X}{}",
        s.overrides.overridden_segment_name(), opcode_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  } else {
    return std::format("{:<10}0x{:08X}{}", opcode_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  }
}

void X86Emulator::exec_EB_jmp(uint8_t) {
  uint32_t delta = phosg::sign_extend<uint32_t, uint8_t>(this->fetch_instruction_byte());
  if (this->overrides.operand_size) {
    this->regs.eip = (this->regs.eip + delta) & 0xFFFF;
  } else {
    this->regs.eip += delta;
  }
}

std::string X86Emulator::dasm_EB_jmp(DisassemblyState& s) {
  s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
  uint32_t offset = phosg::sign_extend<uint32_t, uint8_t>(s.r.get_u8());
  uint32_t dest = s.start_address + s.r.where() + offset;
  if (s.overrides.operand_size) {
    dest &= 0x0000FFFF;
  }
  s.branch_refs[dest].branch_addrs.emplace(s.start_address + s.r.where() - 2 - s.overrides.prefix_bytes);
  const char* op_name = s.overrides.operand_size ? "jmpw" : "jmp";
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} 0x{:08X} with lock prefix>>", op_name, dest);
  } else if (s.overrides.segment != Segment::NONE) {
    return std::format("{} {:<7}0x{:08X}{}",
        s.overrides.overridden_segment_name(), op_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  } else {
    return std::format("{:<10}0x{:08X}{}", op_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  }
}

void X86Emulator::exec_F0_lock(uint8_t) {
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.lock = true;
}

std::string X86Emulator::dasm_F0_lock(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.lock = true;
  return "";
}

void X86Emulator::exec_F2_F3_repz_repnz(uint8_t opcode) {
  if (this->overrides.repeat_nz || this->overrides.repeat_z) {
    throw std::runtime_error("Multiple repeat prefixes on opcode");
  }
  this->overrides.should_clear = false;
  this->overrides.prefix_bytes++;
  this->overrides.repeat_z = (opcode & 1);
  this->overrides.repeat_nz = !this->overrides.repeat_z;
}

std::string X86Emulator::dasm_F2_F3_repz_repnz(DisassemblyState& s) {
  s.overrides.should_clear = false;
  s.overrides.prefix_bytes++;
  s.overrides.repeat_z = (s.opcode & 1);
  s.overrides.repeat_nz = !s.overrides.repeat_z;
  return "";
}

void X86Emulator::exec_F5_cmc(uint8_t) {
  this->regs.replace_flag(Regs::CF, !this->regs.read_flag(Regs::CF));
}

std::string X86Emulator::dasm_F5_cmc(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<cmc with lock prefix>>" : "cmc";
}

template <typename T, typename LET>
T X86Emulator::exec_F6_F7_misc_math_logic(uint8_t what, T value) {
  switch (what) {
    case 0: // test
    case 1: { // test (this case is documented by AMD but not Intel)
      T imm = this->fetch_instruction_data<LET>();
      this->regs.set_flags_bitwise_result<T>(value & imm);
      break;
    }
    case 2: // not
      // Note: Unlike all the other opcodes here, this one doesn't set any flags
      value = ~value;
      break;
    case 3: // neg
      // TODO: We assume that this opcode is equivalent to `sub 0, value`. Is this the correct treatment for the
      // resulting flags?
      value = this->regs.set_flags_integer_subtract<T>(0, value, ~Regs::CF);
      this->regs.replace_flag(Regs::CF, (value != 0));
      break;
    case 4: { // mul (to edx:eax)
      bool of_cf = false;
      // TODO: This is kind of bad. Use templates appropriately here.
      if (phosg::bits_for_type<T> == 8) {
        uint16_t res = this->regs.r_al() * value;
        this->regs.w_ax(res);
        of_cf = ((res & 0xFF00) != 0);
      } else if (phosg::bits_for_type<T> == 16) {
        uint32_t res = this->regs.r_ax() * value;
        this->regs.w_dx(res >> 16);
        this->regs.w_ax(res);
        of_cf = ((res & 0xFFFF0000) != 0);
      } else if (phosg::bits_for_type<T> == 32) {
        uint64_t res = static_cast<uint64_t>(this->regs.r_eax()) * value;
        this->regs.w_edx(res >> 32);
        this->regs.w_eax(res);
        of_cf = ((res & 0xFFFFFFFF00000000) != 0);
      } else {
        throw std::logic_error("Invalid operand size");
      }
      this->regs.replace_flag(Regs::OF, of_cf);
      this->regs.replace_flag(Regs::CF, of_cf);
      break;
    }
    case 5: { // imul (to edx:eax)
      bool of_cf = false;
      // TODO: This is kind of bad. Use templates appropriately here.
      if (phosg::bits_for_type<T> == 8) {
        int16_t res = static_cast<int8_t>(this->regs.r_al()) * static_cast<int8_t>(value);
        this->regs.w_ax(res);
        of_cf = (res != phosg::sign_extend<int16_t, uint8_t>(res & 0x00FF));
      } else if (phosg::bits_for_type<T> == 16) {
        int32_t res = static_cast<int16_t>(this->regs.r_ax()) * static_cast<int16_t>(value);
        this->regs.w_dx(res >> 16);
        this->regs.w_ax(res);
        of_cf = (res != phosg::sign_extend<int32_t, uint16_t>(res & 0x0000FFFF));
      } else if (phosg::bits_for_type<T> == 32) {
        int64_t res = static_cast<int64_t>(static_cast<int32_t>(this->regs.r_eax())) * static_cast<int32_t>(value);
        this->regs.w_edx(res >> 32);
        this->regs.w_eax(res);
        of_cf = (res != phosg::sign_extend<int64_t, uint32_t>(res & 0x00000000FFFFFFFF));
      } else {
        throw std::logic_error("Invalid operand size");
      }
      // NOTE: The other forms of imul may have different treatments for these flags! Don't copy this implementation
      // blindly.
      this->regs.replace_flag(Regs::OF, of_cf);
      this->regs.replace_flag(Regs::CF, of_cf);
      break;
    }
    case 6: // div (to edx:eax)
      if (value == 0) {
        throw std::runtime_error("Division by zero");
      }
      if (phosg::bits_for_type<T> == 8) {
        uint16_t dividend = this->regs.r_ax();
        uint16_t quotient = dividend / value;
        if (quotient > 0xFF) {
          throw std::runtime_error("Quotient too large");
        }
        this->regs.w_al(quotient);
        this->regs.w_ah(dividend % value);
      } else if (phosg::bits_for_type<T> == 16) {
        uint32_t dividend = (this->regs.r_dx() << 16) | this->regs.r_ax();
        uint32_t quotient = dividend / value;
        if (quotient > 0xFFFF) {
          throw std::runtime_error("Quotient too large");
        }
        this->regs.w_ax(quotient);
        this->regs.w_dx(dividend % value);
      } else if (phosg::bits_for_type<T> == 32) {
        uint64_t dividend = (static_cast<uint64_t>(this->regs.r_edx()) << 32) | this->regs.r_eax();
        uint64_t quotient = dividend / value;
        if (quotient > 0xFFFFFFFFULL) {
          throw std::runtime_error("Quotient too large");
        }
        this->regs.w_eax(quotient);
        this->regs.w_edx(dividend % value);
      } else {
        throw std::logic_error("Invalid operand size");
      }
      // Note: this operation sets a bunch of flags, but they're all undefined, so we just don't modify any of them.
      break;
    case 7: // idiv (to edx:eax)
      if (value == 0) {
        throw std::runtime_error("Division by zero");
      }
      if (phosg::bits_for_type<T> == 8) {
        int16_t dividend = static_cast<int16_t>(this->regs.r_ax());
        int16_t quotient = dividend / static_cast<int8_t>(value);
        if (quotient < -0x80 || quotient > 0x7F) {
          throw std::runtime_error("Quotient too large");
        }
        this->regs.w_al(quotient);
        this->regs.w_ah(dividend % static_cast<int8_t>(value));
      } else if (phosg::bits_for_type<T> == 16) {
        int32_t dividend = (this->regs.r_dx() << 16) | this->regs.r_ax();
        int32_t quotient = dividend / static_cast<int16_t>(value);
        if (quotient < -0x8000 || quotient > 0x7FFF) {
          throw std::runtime_error("Quotient too large");
        }
        this->regs.w_ax(quotient);
        this->regs.w_dx(dividend % static_cast<int16_t>(value));
      } else if (phosg::bits_for_type<T> == 32) {
        int64_t dividend = (static_cast<int64_t>(this->regs.r_edx()) << 32) | this->regs.r_eax();
        int64_t quotient = dividend / static_cast<int32_t>(value);
        if (quotient < -0x80000000LL || quotient > 0x7FFFFFFFLL) {
          throw std::runtime_error("Quotient too large");
        }
        this->regs.w_eax(quotient);
        this->regs.w_edx(dividend % static_cast<int32_t>(value));
      } else {
        throw std::logic_error("Invalid operand size");
      }
      // Note: this operation sets a bunch of flags, but they're all undefined, so we just don't modify any of them.
      break;
    default:
      throw std::logic_error("Invalid misc math operation");
  }
  return value;
}

void X86Emulator::exec_F6_F7_misc_math(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();

  // Note: only 2 and 3 (not and neg) write to ea; the others don't
  if ((rm.non_ea_reg & 6) == 2) {
    if (!(opcode & 1)) {
      this->w_ea8(rm, this->exec_F6_F7_misc_math_logic<uint8_t>(rm.non_ea_reg, this->r_ea8(rm)));
    } else if (this->overrides.operand_size) {
      this->w_ea16(rm, this->exec_F6_F7_misc_math_logic<uint16_t>(rm.non_ea_reg, this->r_ea16(rm)));
    } else {
      this->w_ea32(rm, this->exec_F6_F7_misc_math_logic<uint32_t>(rm.non_ea_reg, this->r_ea32(rm)));
    }
  } else if (!(opcode & 1)) {
    this->exec_F6_F7_misc_math_logic<uint8_t>(rm.non_ea_reg, this->r_ea8(rm));
  } else if (this->overrides.operand_size) {
    this->exec_F6_F7_misc_math_logic<uint16_t>(rm.non_ea_reg, this->r_ea16(rm));
  } else {
    this->exec_F6_F7_misc_math_logic<uint32_t>(rm.non_ea_reg, this->r_ea32(rm));
  }
}

std::string X86Emulator::dasm_F6_F7_misc_math(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  uint8_t operand_size = s.standard_operand_size();
  if (rm.non_ea_reg < 2) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), operand_size / 8));
    if (s.overrides.lock) {
      return std::format(".invalid  <<test {}, 0x{:08X} with lock prefix>>", s.rm_ea_str(rm, operand_size, 0), get_operand(s.r, operand_size));
    } else {
      return std::format("test      {}, 0x{:08X}", s.rm_ea_str(rm, operand_size, 0), get_operand(s.r, operand_size));
    }
  } else {
    static constexpr const char* opcode_names[8] = {"test", "test", "not", "neg", "mul", "imul", "div", "idiv"};
    const char* op_name = opcode_names[rm.non_ea_reg];
    auto rm_ea_str = s.rm_ea_str(rm, operand_size, 0);
    if (!s.overrides.lock) {
      return std::format("{:<10}{}", op_name, rm_ea_str);
    } else if ((rm.non_ea_reg < 4) && rm.has_mem_ref()) {
      return std::format("lock {:<5}{}", op_name, rm_ea_str);
    } else {
      return std::format(".invalid  <<{} {} with lock prefix>>", op_name, rm_ea_str);
    }
  }
}

void X86Emulator::exec_F8_clc(uint8_t) {
  this->regs.replace_flag(Regs::CF, false);
}

std::string X86Emulator::dasm_F8_clc(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<clc with lock prefix>>" : "clc";
}

void X86Emulator::exec_F9_stc(uint8_t) {
  this->regs.replace_flag(Regs::CF, true);
}

std::string X86Emulator::dasm_F9_stc(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<stc with lock prefix>>" : "stc";
}

void X86Emulator::exec_FA_cli(uint8_t) {
  throw std::runtime_error("IF cannot be modified within the emulator");
}

std::string X86Emulator::dasm_FA_cli(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<cli with lock prefix>>" : "cli";
}

void X86Emulator::exec_FB_sti(uint8_t) {
  throw std::runtime_error("IF cannot be modified within the emulator");
}

std::string X86Emulator::dasm_FB_sti(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<sti with lock prefix>>" : "sti";
}

void X86Emulator::exec_FC_cld(uint8_t) {
  this->regs.replace_flag(Regs::DF, false);
}

std::string X86Emulator::dasm_FC_cld(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<cld with lock prefix>>" : "cld";
}

void X86Emulator::exec_FD_std(uint8_t) {
  this->regs.replace_flag(Regs::DF, true);
}

std::string X86Emulator::dasm_FD_std(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<std with lock prefix>>" : "std";
}

void X86Emulator::exec_FE_FF_inc_dec_misc(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();

  if (opcode & 1) {
    switch (rm.non_ea_reg) {
      case 0: // inc
        if (this->overrides.operand_size) {
          this->w_ea16(rm, this->regs.set_flags_integer_add<uint16_t>(this->r_ea16(rm), 1, ~Regs::CF));
        } else {
          this->w_ea32(rm, this->regs.set_flags_integer_add<uint32_t>(this->r_ea32(rm), 1, ~Regs::CF));
        }
        break;
      case 1: // dec
        if (this->overrides.operand_size) {
          this->w_ea16(rm, this->regs.set_flags_integer_subtract<uint16_t>(this->r_ea16(rm), 1, ~Regs::CF));
        } else {
          this->w_ea32(rm, this->regs.set_flags_integer_subtract<uint32_t>(this->r_ea32(rm), 1, ~Regs::CF));
        }
        break;
      case 2: { // call
        uint32_t target = this->overrides.operand_size ? this->r_ea16(rm) : this->r_ea32(rm);
        if (this->overrides.operand_size) {
          this->push<phosg::le_uint16_t>(this->regs.eip);
        } else {
          this->push<phosg::le_uint32_t>(this->regs.eip);
        }
        this->regs.eip = target;
        break;
      }
      case 4: // jmp
        this->regs.eip = this->overrides.operand_size ? this->r_ea16(rm) : this->r_ea32(rm);
        break;
      case 3: // call (far)
      case 5: // jmp (far)
        throw std::runtime_error("Far call/jmp is not implemented");
      case 6: // push
        if (this->overrides.operand_size) {
          this->push<phosg::le_uint16_t>(this->r_ea16(rm));
        } else {
          this->push<phosg::le_uint32_t>(this->r_ea32(rm));
        }
        break;
      case 7:
        throw std::runtime_error("Invalid opcode");
      default:
        throw std::logic_error("Invalid misc operation");
    }
  } else {
    if (rm.non_ea_reg > 1) {
      throw std::runtime_error("Invalid opcode");
    }
    if (!(rm.non_ea_reg & 1)) {
      this->w_ea8(rm, this->regs.set_flags_integer_add<uint8_t>(this->r_ea8(rm), 1, ~Regs::CF));
    } else {
      this->w_ea8(rm, this->regs.set_flags_integer_subtract<uint8_t>(this->r_ea8(rm), 1, ~Regs::CF));
    }
  }
}

std::string X86Emulator::dasm_FE_FF_inc_dec_misc(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  uint8_t operand_size = s.standard_operand_size();
  if (rm.non_ea_reg < 2) {
    const char* op_name = rm.non_ea_reg ? "dec" : "inc";
    if (!s.overrides.lock) {
      return std::format("{:<10}{}", op_name, s.rm_ea_str(rm, operand_size, 0));
    } else if (rm.has_mem_ref()) {
      return std::format("lock {:<5}{}", op_name, s.rm_ea_str(rm, operand_size, 0));
    } else {
      return std::format(".invalid  <<{} {} with lock prefix>>", op_name, s.rm_ea_str(rm, operand_size, 0));
    }
  }

  if (!(s.opcode & 1)) {
    return ".invalid  <<inc/dec/misc>>";
  }
  if (s.overrides.lock) {
    return ".invalid  <<inc/dec/misc with lock prefix>>";
  }

  switch (rm.non_ea_reg) {
    case 2: // call
    case 4: { // jmp
      std::string op_name = (rm.non_ea_reg == 2) ? "call" : "jmp";
      if (operand_size == 16) {
        op_name += "w";
      }
      return std::format("{:<10}{}", op_name, s.rm_ea_str(rm, operand_size, 0));
    }
    case 3: // call (far)
    case 5: // jmp (far)
      return ".unknown  <<far call/jmp>> // unimplemented";
    case 6: // push
      return "push      " + s.rm_ea_str(rm, operand_size, 0);
    case 7:
      return ".invalid  <<misc/7>>";
    default:
      throw std::logic_error("Invalid misc operation");
  }
}

void X86Emulator::exec_0F_10_11_mov_xmm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();

  if (opcode & 1) { // xmm/mem <- xmm
    if (this->overrides.repeat_z) { // movss
      this->w_ea_xmm32(rm, this->r_non_ea_xmm32(rm));
    } else if (this->overrides.repeat_nz) { // movsd
      this->w_ea_xmm64(rm, this->r_non_ea_xmm64(rm));
    } else { // movups/movupd (TODO: Why are these different opcodes?)
      this->w_ea_xmm128(rm, this->r_non_ea_xmm128(rm));
    }
  } else { // xmm <- xmm/mem
    if (rm.has_mem_ref()) {
      this->w_non_ea_xmm128(rm, Regs::XMMReg());
    }
    if (this->overrides.repeat_z) { // movss
      this->w_non_ea_xmm32(rm, this->r_ea_xmm32(rm));
    } else if (this->overrides.repeat_nz) { // movsd
      this->w_non_ea_xmm64(rm, this->r_ea_xmm64(rm));
    } else { // movups/movupd (TODO: Why are these different opcodes?)
      this->w_non_ea_xmm128(rm, this->r_ea_xmm128(rm));
    }
  }
}

std::string X86Emulator::dasm_0F_10_11_mov_xmm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  const char* opcode_name;
  uint8_t operand_size;
  if (s.overrides.repeat_z) {
    opcode_name = "movss";
    operand_size = 32;
  } else if (s.overrides.repeat_nz) {
    opcode_name = "movsd";
    operand_size = 64;
  } else if (s.overrides.operand_size) {
    opcode_name = "movupd";
    operand_size = 128;
  } else {
    opcode_name = "movups";
    operand_size = 128;
  }

  auto rm_str = s.rm_str(rm, operand_size, ((s.opcode & 1) ? RMF::EA_FIRST : 0) | RMF::EA_XMM | RMF::NON_EA_XMM);
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} {} with lock prefix>>", opcode_name, rm_str);
  } else {
    return std::format("{:<10}{}", opcode_name, rm_str);
  }
}

void X86Emulator::exec_0F_18_to_1F_prefetch_or_nop(uint8_t) {
  this->fetch_and_decode_rm();
  // Technically we should do a read cycle here in case of the prefetch opcodes, but I'm lazy
}

std::string X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  if (s.overrides.lock) {
    return std::format(".invalid  <<prefetch/nop {} with lock prefix>>", s.rm_ea_str(rm, 8, 0));
  }

  std::string opcode_name = "nop       ";
  if (s.opcode == 0x18) {
    if ((rm.non_ea_reg < 4) && !rm.has_mem_ref()) {
      return ".invalid  <<prefetch with non-memory reference>>";
    }
    if (rm.non_ea_reg == 0) {
      opcode_name = "prefetchnta ";
    } else if (rm.non_ea_reg == 1) {
      opcode_name = "prefetcht0 ";
    } else if (rm.non_ea_reg == 2) {
      opcode_name = "prefetcht1 ";
    } else if (rm.non_ea_reg == 3) {
      opcode_name = "prefetcht2 ";
    }
  }
  return opcode_name + s.rm_ea_str(rm, 8, 0);
}

void X86Emulator::exec_0F_31_rdtsc(uint8_t) {
  uint64_t res;
  if (this->tsc_overrides.empty()) {
    res = this->instructions_executed + this->tsc_offset;
  } else {
    res = this->tsc_overrides.front();
    this->tsc_overrides.pop_front();
  }
  this->regs.w_edx(res >> 32);
  this->regs.w_eax(res);
}

std::string X86Emulator::dasm_0F_31_rdtsc(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<rdtsc with lock prefix>>" : "rdtsc";
}

void X86Emulator::exec_0F_40_to_4F_cmov_rm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();

  // Technically there should be a read cycle even if the condition is false. We don't do that because it could cause
  // annoying fake connections in the data dependency graph. This emulator isn't cycle-accurate anyway.
  if (this->regs.check_condition(opcode & 0x0F)) {
    if (this->overrides.operand_size) {
      this->w_non_ea16(rm, this->r_ea16(rm));
    } else {
      this->w_non_ea32(rm, this->r_ea32(rm));
    }
  }
}

std::string X86Emulator::dasm_0F_40_to_4F_cmov_rm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  const char* cond_code = name_for_condition_code[s.opcode & 0x0F];
  auto rm_str = s.rm_str(rm, s.overrides.operand_size ? 16 : 32, 0);
  if (s.overrides.lock) {
    return std::format(".invalid  <<cmov{} {} with lock prefix>>", cond_code, rm_str);
  } else {
    return std::format("cmov{:<6}{}", cond_code, rm_str);
  }
}

void X86Emulator::exec_0F_7E_7F_mov_xmm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();

  if (this->overrides.repeat_nz) {
    throw std::runtime_error("Invalid 0F 7E/7F with repeat_nz");
  }

  if (opcode & 1) { // all xmm/mem <- xmm
    if (this->overrides.repeat_z || this->overrides.operand_size) { // movdqu/movdqa
      this->w_ea_xmm128(rm, this->r_non_ea_xmm128(rm));
    } else { // movq
      throw std::runtime_error("mm registers are not supported");
    }
  } else { // all xmm/mem <- xmm EXCEPT for movq, which is the opposite (why?!)
    uint64_t v = this->overrides.repeat_z ? this->r_ea_xmm64(rm) : this->r_non_ea_xmm32(rm);
    if (this->overrides.repeat_z) { // movq
      this->regs.xmm128(rm.non_ea_reg).clear();
      this->w_non_ea_xmm64(rm, v);
    } else { // movd
      this->w_ea32(rm, v);
    }
  }
}

std::string X86Emulator::dasm_0F_7E_7F_mov_xmm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  if (s.opcode & 1) {
    std::string opcode_name;
    if (s.overrides.operand_size) {
      opcode_name = "movdqa";
    } else if (s.overrides.repeat_z) {
      opcode_name = "movdqu";
    } else {
      return std::format(".unknown  0x0F{:02X} // mm registers are not supported", s.opcode);
    }
    auto rm_str = s.rm_str(rm, 128, RMF::EA_FIRST | RMF::EA_XMM | RMF::NON_EA_XMM);
    if (s.overrides.lock) {
      return std::format(".invalid  <<{} {} with lock prefix>>", opcode_name, rm_str);
    } else {
      return std::format("{:<10}{}", opcode_name, rm_str);
    }
  } else {
    if (s.overrides.repeat_z) {
      auto rm_str = rm.has_mem_ref()
          ? s.rm_str(rm, 64, RMF::NON_EA_XMM)
          : s.rm_str(rm, 64, RMF::NON_EA_XMM | RMF::EA_XMM);
      if (s.overrides.lock) {
        return std::format(".invalid  <<movq {} with lock prefix>>", rm_str);
      } else {
        return std::format("movq      {}", rm_str);
      }
    } else {
      auto rm_str = s.rm_str(rm, 32, RMF::EA_FIRST | RMF::NON_EA_XMM);
      if (s.overrides.lock) {
        return std::format(".invalid  <<movd {} with lock prefix>>", rm_str);
      } else if (s.overrides.operand_size) {
        return std::format("movd      {}", rm_str);
      } else {
        return std::format(".unknown  0x0F{:02X} // mm registers are not supported", s.opcode);
      }
    }
  }
}

void X86Emulator::exec_0F_80_to_8F_jcc(uint8_t opcode) {
  // Always read the offset even if the condition is false, so we don't execute the offset as code immediately after.
  uint32_t offset = this->overrides.operand_size
      ? phosg::sign_extend<uint32_t, uint16_t>(this->fetch_instruction_word())
      : this->fetch_instruction_dword();
  if (this->regs.check_condition(opcode & 0x0F)) {
    if (this->overrides.operand_size) {
      this->regs.eip = (this->regs.eip + offset) & 0xFFFF;
    } else {
      this->regs.eip += offset;
    }
  }
}

std::string X86Emulator::dasm_0F_80_to_8F_jcc(DisassemblyState& s) {
  uint32_t src_addr = s.start_address + s.r.where() - 2 - s.overrides.prefix_bytes;
  s.imm_offsets.emplace(std::make_pair(s.r.where(), s.overrides.operand_size ? 2 : 4));
  uint32_t offset = s.overrides.operand_size ? phosg::sign_extend<uint32_t, uint16_t>(s.r.get_u16l()) : s.r.get_u32l();
  uint32_t dest = s.start_address + s.r.where() + offset;

  std::string op_name = "j";
  op_name += name_for_condition_code[s.opcode & 0x0F];
  if (s.overrides.operand_size) {
    op_name += "16";
    dest &= 0x0000FFFF;
  }

  s.branch_refs[dest].branch_addrs.emplace(src_addr);
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} 0x{:08X} with lock prefix>>", op_name, dest);
  } else if (s.overrides.segment != Segment::NONE) {
    return std::format("{} {:<7}0x{:08X}{}",
        s.overrides.overridden_segment_name(), op_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  } else {
    return std::format("{:<10}0x{:08X}{}", op_name, dest, s.annotation_for_rm_ea(DecodedRM(-1, dest), -1));
  }
}

void X86Emulator::exec_0F_90_to_9F_setcc_rm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();
  this->w_ea8(rm, this->regs.check_condition(opcode & 0x0F) ? 1 : 0);
}

std::string X86Emulator::dasm_0F_90_to_9F_setcc_rm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  if (s.overrides.lock) {
    return std::format(".invalid  <<set{} {} with lock prefix>>", name_for_condition_code[s.opcode & 0x0F], s.rm_ea_str(rm, 8, 0));
  } else {
    return std::format("set{:<7}{}", name_for_condition_code[s.opcode & 0x0F], s.rm_ea_str(rm, 8, 0));
  }
}

template <typename T>
T X86Emulator::exec_shld_shrd_logic(
    bool is_right_shift, T dest_value, T incoming_value, uint8_t distance, bool distance_is_cl) {
  if ((distance & 0x1F) == 0) {
    return dest_value;
  }

  uint8_t shift_distance = distance & 0x1F;

  T orig_sign = dest_value & phosg::msb_for_type<T>;
  bool cf = (this->behavior == Behavior::WINDOWS_ARM_EMULATOR) ? false : this->regs.read_flag(Regs::CF);
  for (uint8_t c = shift_distance; c; c--) {
    if (!is_right_shift) {
      cf = !!(dest_value & phosg::msb_for_type<T>);
      dest_value = (dest_value << 1) | ((incoming_value & phosg::msb_for_type<T>) ? 1 : 0);
      incoming_value <<= 1;
    } else {
      cf = dest_value & 1;
      dest_value = (dest_value >> 1) | ((incoming_value & 1) ? phosg::msb_for_type<T> : static_cast<T>(0));
      incoming_value >>= 1;
    }
  }

  this->regs.set_flags_integer_result<T>(dest_value);
  this->regs.replace_flag(Regs::CF, cf);

  if (shift_distance == 1) {
    this->regs.replace_flag(Regs::OF, (orig_sign != (dest_value & phosg::msb_for_type<T>)));
  } else if (distance != 0 && this->behavior == Behavior::WINDOWS_ARM_EMULATOR) {
    if (distance_is_cl) {
      this->regs.replace_flag(Regs::OF, (orig_sign != (dest_value & phosg::msb_for_type<T>)));
    } else {
      this->regs.replace_flag(Regs::OF, false);
    }
  }
  return dest_value;
}

void X86Emulator::exec_0F_A2_cpuid(uint8_t) {
  // TODO: There are a lot of possible branches here; we probably should implement behavior like a real CPU here
  // instead of just guessing at what reasonable constants would be here
  switch (this->regs.r_eax()) {
    case 0:
      this->regs.w_eax(4);
      this->regs.w_ecx(0x6C65746E);
      this->regs.w_edx(0x49656E69);
      this->regs.w_ebx(0x756E6547);
      break;
    case 1:
      if (this->behavior == Behavior::WINDOWS_ARM_EMULATOR) {
        this->regs.w_eax(0x00000F4A);
        this->regs.w_ecx(0x02880203);
        this->regs.w_edx(0x17808111);
        this->regs.w_ebx(0x00040000);
      } else {
        this->regs.w_eax(0x000005F0); // Intel Xeon 5100
        this->regs.w_ecx(0x00000000); // nothing
        this->regs.w_edx(0x06808001); // SSE, SSE2, MMX, cmov, x87
        this->regs.w_ebx(0x00000000);
      }
      break;
    default:
      throw std::runtime_error("Unsupported cpuid request");
  }
}

std::string X86Emulator::dasm_0F_A2_cpuid(DisassemblyState& s) {
  return s.overrides.lock ? ".invalid  <<cpuid with lock prefix>>" : "cpuid";
}

void X86Emulator::exec_0F_A4_A5_AC_AD_shld_shrd(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();
  bool distance_is_cl = (opcode & 1);
  uint8_t distance = distance_is_cl ? this->regs.r_cl() : this->fetch_instruction_byte();

  if (this->overrides.operand_size) {
    this->w_ea16(rm, this->exec_shld_shrd_logic<uint16_t>(opcode & 8, this->r_ea16(rm), this->r_non_ea16(rm), distance, distance_is_cl));
  } else {
    this->w_ea32(rm, this->exec_shld_shrd_logic<uint32_t>(opcode & 8, this->r_ea32(rm), this->r_non_ea32(rm), distance, distance_is_cl));
  }
}

std::string X86Emulator::dasm_0F_A4_A5_AC_AD_shld_shrd(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  if (!(s.opcode & 1)) {
    s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
  }
  std::string distance_str = (s.opcode & 1) ? "cl" : std::format("0x{:02X}", s.r.get_u8());
  auto rm_str = s.rm_str(rm, s.overrides.operand_size ? 16 : 32, RMF::EA_FIRST);
  const char* op_name = (s.opcode & 8) ? "shrd" : "shld";
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} {}, {} with lock prefix>>", op_name, rm_str, distance_str);
  } else {
    return std::format("{:<10}{}, {}", op_name, rm_str, distance_str);
  }
}

void X86Emulator::exec_0F_AF_imul(uint8_t) {
  this->fetch_and_decode_rm();
  throw std::runtime_error("Unimplemented opcode: imul r16/32, r/m16/32");
}

std::string X86Emulator::dasm_0F_AF_imul(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  if (s.overrides.lock) {
    return std::format(".invalid  <<imul {} with lock prefix>>", s.rm_str(rm, s.overrides.operand_size ? 16 : 32, 0));
  } else {
    return "imul      " + s.rm_str(rm, s.overrides.operand_size ? 16 : 32, 0);
  }
}

template <typename T>
T X86Emulator::exec_bit_test_ops_logic(uint8_t what, T v, uint8_t bit_number) {
  uint32_t mask = (1 << bit_number);
  this->regs.replace_flag(Regs::CF, v & mask);
  switch (what) {
    case 0: // bt (bit test)
      return v; // Nothing to do (we already tested it above)
    case 1: // bts (bit test and set)
      return v | mask;
    case 2: // btr (bit test and reset)
      return v & ~mask;
    case 3: // btc (bit test and complement)
      return v ^ mask;
    default:
      throw std::logic_error("Invalid bit test operation");
  }
}

static const std::array<const char* const, 4> bit_test_opcode_names = {"bt", "bts", "btr", "btc"};

void X86Emulator::exec_0F_A3_AB_B3_BB_bit_tests(uint8_t opcode) {
  DecodedRM rm = this->fetch_and_decode_rm();
  uint8_t what = (opcode >> 3) & 3;

  if (rm.ea_index_scale < 0) { // Bit field is in register
    if (this->overrides.operand_size) {
      uint8_t bit_number = this->r_non_ea16(rm) & 0x0F;
      uint16_t v = this->exec_bit_test_ops_logic<uint16_t>(what, this->r_ea16(rm), bit_number);
      if (what != 0) {
        this->w_ea16(rm, v);
      }
    } else {
      uint8_t bit_number = this->r_non_ea16(rm) & 0x1F;
      uint32_t v = this->exec_bit_test_ops_logic<uint32_t>(what, this->r_ea32(rm), bit_number);
      if (what != 0) {
        this->w_ea32(rm, v);
      }
    }

  } else { // Bit field is in memory
    int32_t bit_number = this->overrides.operand_size
        ? phosg::sign_extend<int32_t, uint16_t>(this->r_non_ea16(rm))
        : static_cast<int32_t>(this->r_non_ea32(rm));
    uint32_t addr = this->resolve_mem_ea(rm) + (bit_number >> 3);
    uint8_t v = this->exec_bit_test_ops_logic<uint8_t>(what, this->r_mem<uint8_t>(addr), (bit_number & 7));
    if (what != 0) {
      this->w_mem<uint8_t>(addr, v);
    }
  }
}

std::string X86Emulator::dasm_0F_A3_AB_B3_BB_bit_tests(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  auto rm_str = s.rm_str(rm, s.overrides.operand_size ? 16 : 32, RMF::EA_FIRST);
  const char* op_name = bit_test_opcode_names[(s.opcode >> 3) & 3];
  if (!s.overrides.lock) {
    return std::format("{:<10}{}", op_name, rm_str);
  } else if ((s.opcode != 0xA3) && rm.has_mem_ref()) {
    return std::format("lock {:<5}{}", op_name, rm_str);
  } else {
    return std::format(".invalid  <<{} {} with lock prefix>>", op_name, rm_str);
  }
}

void X86Emulator::exec_0F_B6_B7_BE_BF_movzx_movsx(uint8_t opcode) {
  DecodedRM rm = this->fetch_and_decode_rm();

  uint32_t v = (opcode & 1) ? this->r_ea16(rm) : this->r_ea8(rm);
  if (opcode & 8) { // movsx
    v = (opcode & 1) ? phosg::sign_extend<uint32_t, uint16_t>(v) : phosg::sign_extend<uint32_t, uint8_t>(v);
  } else { // movzx
    v &= (opcode & 1) ? 0x0000FFFF : 0x000000FF;
  }

  if (this->overrides.operand_size) {
    // Intel's docs imply that the operand size prefix is ignored in this case (but don't explicitly state this).
    if (opcode & 1) {
      throw std::runtime_error("Operand size prefix on movsx/movzx r32 r/m16");
    }
    this->w_non_ea16(rm, v);
  } else {
    this->w_non_ea32(rm, v);
  }
}

std::string X86Emulator::dasm_0F_B6_B7_BE_BF_movzx_movsx(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  const char* opcode_name = (s.opcode & 8) ? "movsx" : "movzx";
  auto rm_str = s.rm_str(rm, (s.opcode & 1) ? 16 : 8, s.overrides.operand_size ? 16 : 32, 0);
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} {} with lock prefix>>", opcode_name, rm_str);
  } else {
    return std::format("{:<10}{}", opcode_name, rm_str);
  }
}

void X86Emulator::exec_0F_BA_bit_tests(uint8_t) {
  DecodedRM rm = this->fetch_and_decode_rm();
  if (!(rm.non_ea_reg & 4)) {
    throw std::runtime_error("Invalid opcode 0F BA");
  }
  uint8_t what = rm.non_ea_reg & 3;
  // TODO: Is this supposed to be signed? The manual doesn't specify :(
  int8_t bit_number = static_cast<int8_t>(this->fetch_instruction_byte());

  if (rm.ea_index_scale < 0) { // Bit field is in register
    // TODO: Docs seem to say that the mask is 7 (not 0x0F) for a 16-bit operand, but that seems... wrong. Verify the
    // correct behavior.
    if (this->overrides.operand_size) {
      uint16_t v = this->exec_bit_test_ops_logic<uint16_t>(what, this->r_ea16(rm), bit_number & 0x0F);
      if (what != 0) {
        this->w_ea16(rm, v);
      }
    } else {
      uint32_t v = this->exec_bit_test_ops_logic<uint32_t>(what, this->r_ea32(rm), bit_number & 0x1F);
      if (what != 0) {
        this->w_ea32(rm, v);
      }
    }

  } else if (this->overrides.operand_size) { // Bit field is a word in memory
    uint32_t addr = this->resolve_mem_ea(rm);
    uint16_t v = this->exec_bit_test_ops_logic<uint16_t>(what, this->r_mem<uint16_t>(addr), (bit_number & 0x0F));
    if (what != 0) {
      this->w_mem<uint16_t>(addr, v);
    }

  } else { // Bit field is a dword in memory
    uint32_t addr = this->resolve_mem_ea(rm);
    uint32_t v = this->exec_bit_test_ops_logic<uint32_t>(what, this->r_mem<uint32_t>(addr), (bit_number & 0x1F));
    if (what != 0) {
      this->w_mem<uint32_t>(addr, v);
    }
  }
}

std::string X86Emulator::dasm_0F_BA_bit_tests(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  if (!(rm.non_ea_reg & 4)) {
    return ".invalid  <<bit test with subopcode 0-3>>";
  }
  s.imm_offsets.emplace(std::make_pair(s.r.where(), 1));
  uint8_t bit_number = s.r.get_u8();

  auto rm_ea_str = s.rm_ea_str(rm, s.overrides.operand_size ? 16 : 32, 0);
  const char* op_name = bit_test_opcode_names[rm.non_ea_reg & 3];
  if (!s.overrides.lock) {
    return std::format("{:<10}{}, 0x{:02X}", op_name, rm_ea_str, bit_number);
  } else if ((rm.non_ea_reg != 4) && rm.has_mem_ref()) {
    return std::format("lock {:<5}{}, 0x{:02X}", op_name, rm_ea_str, bit_number);
  } else {
    return std::format(".invalid  <<{} {}, 0x{:02X} with lock prefix>>", op_name, rm_ea_str, bit_number);
  }
}

void X86Emulator::exec_0F_BC_BD_bsf_bsr(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();

  uint32_t value = this->overrides.operand_size ? this->r_ea16(rm) : this->r_ea32(rm);
  uint32_t orig_value = value;

  if (value == 0) {
    this->regs.replace_flag(Regs::ZF, true);
  } else {
    this->regs.replace_flag(Regs::ZF, false);

    uint32_t result;
    if (opcode & 1) { // bsr
      result = 31;
      for (; !(value & 0x80000000); result--, value <<= 1) {
      }
    } else { // bsf
      result = 0;
      for (; !(value & 1); result++, value >>= 1) {
      }
    }

    if (this->overrides.operand_size) {
      this->w_non_ea16(rm, result);
    } else {
      this->w_non_ea32(rm, result);
    }
  }

  if (this->behavior == Behavior::WINDOWS_ARM_EMULATOR) {
    this->regs.replace_flag(Regs::OF, false);
    this->regs.replace_flag(Regs::SF, !this->overrides.operand_size && (orig_value & 0x80000000));
    this->regs.replace_flag(Regs::CF, true);
  }
}

std::string X86Emulator::dasm_0F_BC_BD_bsf_bsr(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  const char* op_name = (s.opcode & 1) ? "bsr" : "bsf";
  auto rm_str = s.rm_str(rm, s.overrides.operand_size ? 16 : 32, 0);
  if (s.overrides.lock) {
    return std::format(".invalid  <<{} {} with lock prefix>>", op_name, rm_str);
  } else {
    return std::format("{:<10}{}", op_name, rm_str);
  }
}

void X86Emulator::exec_0F_C0_C1_xadd_rm(uint8_t opcode) {
  auto rm = this->fetch_and_decode_rm();
  if (opcode & 1) {
    if (this->overrides.operand_size) {
      uint16_t a = this->r_non_ea16(rm);
      uint16_t b = this->r_ea16(rm);
      if (!rm.has_mem_ref()) {
        this->w_non_ea16(rm, b);
        this->w_ea16(rm, this->regs.set_flags_integer_add<uint16_t>(a, b));
      } else {
        this->w_ea16(rm, this->regs.set_flags_integer_add<uint16_t>(a, b));
        this->w_non_ea16(rm, b);
      }
    } else {
      uint32_t a = this->r_non_ea32(rm);
      uint32_t b = this->r_ea32(rm);
      if (!rm.has_mem_ref()) {
        this->w_non_ea32(rm, b);
        this->w_ea32(rm, this->regs.set_flags_integer_add<uint32_t>(a, b));
      } else {
        this->w_ea32(rm, this->regs.set_flags_integer_add<uint32_t>(a, b));
        this->w_non_ea32(rm, b);
      }
    }
  } else {
    uint8_t a = this->r_non_ea8(rm);
    uint8_t b = this->r_ea8(rm);
    if (!rm.has_mem_ref()) {
      this->w_non_ea8(rm, b);
      this->w_ea8(rm, this->regs.set_flags_integer_add<uint8_t>(a, b));
    } else {
      this->w_ea8(rm, this->regs.set_flags_integer_add<uint8_t>(a, b));
      this->w_non_ea8(rm, b);
    }
  }
}

std::string X86Emulator::dasm_0F_C0_C1_xadd_rm(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);
  auto rm_str = s.rm_str(rm, s.standard_operand_size(), RMF::EA_FIRST);
  if (!s.overrides.lock) {
    return "xadd      " + rm_str;
  } else if (rm.has_mem_ref()) {
    return "lock xadd " + rm_str;
  } else {
    return std::format(".invalid  <<xadd {} with lock prefix>>", rm_str);
  }
}

void X86Emulator::exec_0F_C8_to_CF_bswap(uint8_t opcode) {
  uint8_t which = opcode & 7;
  if (this->overrides.operand_size) {
    // If the bswap instruction references a 16-bit register, the result is undefined. According to the manual, you're
    // supposed to use something like xchg ah, al to byteswap 16-bit values instead. We implement reasonable behavior
    // here, but the Windows emulator seems to zero the register instead. (That might be what real CPUs do as well.)
    if (this->behavior == Behavior::WINDOWS_ARM_EMULATOR) {
      this->regs.write16(which, 0);
    } else {
      this->regs.write16(which, phosg::bswap16(this->regs.read16(which)));
    }
  } else {
    this->regs.write32(which, phosg::bswap32(this->regs.read32(which)));
  }
}

std::string X86Emulator::dasm_0F_C8_to_CF_bswap(DisassemblyState& s) {
  const char* reg_name = name_for_reg(s.opcode & 7, s.overrides.operand_size ? 16 : 32);
  if (s.overrides.lock) {
    return std::format(".invalid  <<bswap {} with lock prefix>>", reg_name);
  } else {
    return std::format("bswap     {}", reg_name);
  }
}

void X86Emulator::exec_0F_D6_movq_variants(uint8_t) {
  auto rm = this->fetch_and_decode_rm();

  if (!this->overrides.operand_size || this->overrides.repeat_z || this->overrides.repeat_nz) {
    throw std::runtime_error("mm registers are not supported");
  }

  uint64_t v = this->r_non_ea_xmm64(rm);
  if (!rm.has_mem_ref()) {
    this->w_ea_xmm128(rm, Regs::XMMReg());
  }
  this->w_ea_xmm64(rm, v);
}

std::string X86Emulator::dasm_0F_D6_movq_variants(DisassemblyState& s) {
  auto rm = X86Emulator::fetch_and_decode_rm(s);

  if (!s.overrides.operand_size || s.overrides.repeat_z || s.overrides.repeat_nz) {
    return std::format(".unknown  0x0FD6 // mm registers are not supported", s.opcode);
  } else if (s.overrides.lock) {
    return std::format(".invalid  <<movq {} with lock prefix>>", s.rm_str(rm, 64, RMF::EA_FIRST | RMF::EA_XMM | RMF::NON_EA_XMM));
  } else {
    return std::format("movq      {}", s.rm_str(rm, 64, RMF::EA_FIRST | RMF::EA_XMM | RMF::NON_EA_XMM));
  }
}

void X86Emulator::exec_unimplemented(uint8_t opcode) {
  throw std::runtime_error(std::format("Unimplemented opcode: {:02X}", opcode));
}

std::string X86Emulator::dasm_unimplemented(DisassemblyState& s) {
  return std::format(".unknown  0x{:02X}", s.opcode);
}

void X86Emulator::exec_0F_unimplemented(uint8_t opcode) {
  throw std::runtime_error(std::format("Unimplemented opcode: 0F {:02X}", opcode));
}

std::string X86Emulator::dasm_0F_unimplemented(DisassemblyState& s) {
  return std::format(".unknown  0x0F{:02X}", s.opcode);
}

X86Emulator::X86Emulator(std::shared_ptr<MemoryContext> mem)
    : EmulatorBase(mem), behavior(Behavior::SPECIFICATION), tsc_offset(0) {}

const X86Emulator::OpcodeImplementation X86Emulator::fns[0x100] = {
    /* 00 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 01 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 02 */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 03 */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 04 */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 05 */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 06 */ {&X86Emulator::exec_06_0E_16_1E_0FA0_0FA8_push_segment_reg, &X86Emulator::dasm_06_0E_16_1E_0FA0_0FA8_push_segment_reg},
    /* 07 */ {&X86Emulator::exec_07_17_1F_0FA1_0FA9_pop_segment_reg, &X86Emulator::dasm_07_17_1F_0FA1_0FA9_pop_segment_reg},
    /* 08 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 09 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 0A */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 0B */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 0C */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 0D */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 0E */ {&X86Emulator::exec_06_0E_16_1E_0FA0_0FA8_push_segment_reg, &X86Emulator::dasm_06_0E_16_1E_0FA0_0FA8_push_segment_reg},
    /* 0F */ {&X86Emulator::exec_0F_extensions, &X86Emulator::dasm_0F_extensions},
    /* 10 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 11 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 12 */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 13 */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 14 */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 15 */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 16 */ {&X86Emulator::exec_06_0E_16_1E_0FA0_0FA8_push_segment_reg, &X86Emulator::dasm_06_0E_16_1E_0FA0_0FA8_push_segment_reg},
    /* 17 */ {&X86Emulator::exec_07_17_1F_0FA1_0FA9_pop_segment_reg, &X86Emulator::dasm_07_17_1F_0FA1_0FA9_pop_segment_reg},
    /* 18 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 19 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 1A */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 1B */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 1C */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 1D */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 1E */ {&X86Emulator::exec_06_0E_16_1E_0FA0_0FA8_push_segment_reg, &X86Emulator::dasm_06_0E_16_1E_0FA0_0FA8_push_segment_reg},
    /* 1F */ {&X86Emulator::exec_07_17_1F_0FA1_0FA9_pop_segment_reg, &X86Emulator::dasm_07_17_1F_0FA1_0FA9_pop_segment_reg},
    /* 20 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 21 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 22 */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 23 */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 24 */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 25 */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 26 */ {&X86Emulator::exec_26_es, &X86Emulator::dasm_26_es},
    /* 27 */ {&X86Emulator::exec_27_2F_daa_das, &X86Emulator::dasm_27_2F_daa_das},
    /* 28 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 29 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 2A */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 2B */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 2C */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 2D */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 2E */ {&X86Emulator::exec_2E_cs, &X86Emulator::dasm_2E_cs},
    /* 2F */ {&X86Emulator::exec_27_2F_daa_das, &X86Emulator::dasm_27_2F_daa_das},
    /* 30 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 31 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 32 */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 33 */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 34 */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 35 */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 36 */ {&X86Emulator::exec_36_ss, &X86Emulator::dasm_36_ss},
    /* 37 */ {&X86Emulator::exec_37_3F_aaa_aas, &X86Emulator::dasm_37_3F_aaa_aas},
    /* 38 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 39 */ {&X86Emulator::exec_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math, &X86Emulator::dasm_0x_1x_2x_3x_x0_x1_x8_x9_mem_reg_math},
    /* 3A */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 3B */ {&X86Emulator::exec_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math, &X86Emulator::dasm_0x_1x_2x_3x_x2_x3_xA_xB_reg_mem_math},
    /* 3C */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 3D */ {&X86Emulator::exec_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math, &X86Emulator::dasm_0x_1x_2x_3x_x4_x5_xC_xD_eax_imm_math},
    /* 3E */ {&X86Emulator::exec_3E_ds, &X86Emulator::dasm_3E_ds},
    /* 3F */ {&X86Emulator::exec_37_3F_aaa_aas, &X86Emulator::dasm_37_3F_aaa_aas},
    /* 40 */ {&X86Emulator::exec_40_to_47_inc, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 41 */ {&X86Emulator::exec_40_to_47_inc, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 42 */ {&X86Emulator::exec_40_to_47_inc, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 43 */ {&X86Emulator::exec_40_to_47_inc, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 44 */ {&X86Emulator::exec_40_to_47_inc, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 45 */ {&X86Emulator::exec_40_to_47_inc, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 46 */ {&X86Emulator::exec_40_to_47_inc, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 47 */ {&X86Emulator::exec_40_to_47_inc, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 48 */ {&X86Emulator::exec_48_to_4F_dec, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 49 */ {&X86Emulator::exec_48_to_4F_dec, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 4A */ {&X86Emulator::exec_48_to_4F_dec, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 4B */ {&X86Emulator::exec_48_to_4F_dec, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 4C */ {&X86Emulator::exec_48_to_4F_dec, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 4D */ {&X86Emulator::exec_48_to_4F_dec, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 4E */ {&X86Emulator::exec_48_to_4F_dec, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 4F */ {&X86Emulator::exec_48_to_4F_dec, &X86Emulator::dasm_40_to_4F_inc_dec},
    /* 50 */ {&X86Emulator::exec_50_to_57_push, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 51 */ {&X86Emulator::exec_50_to_57_push, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 52 */ {&X86Emulator::exec_50_to_57_push, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 53 */ {&X86Emulator::exec_50_to_57_push, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 54 */ {&X86Emulator::exec_50_to_57_push, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 55 */ {&X86Emulator::exec_50_to_57_push, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 56 */ {&X86Emulator::exec_50_to_57_push, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 57 */ {&X86Emulator::exec_50_to_57_push, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 58 */ {&X86Emulator::exec_58_to_5F_pop, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 59 */ {&X86Emulator::exec_58_to_5F_pop, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 5A */ {&X86Emulator::exec_58_to_5F_pop, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 5B */ {&X86Emulator::exec_58_to_5F_pop, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 5C */ {&X86Emulator::exec_58_to_5F_pop, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 5D */ {&X86Emulator::exec_58_to_5F_pop, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 5E */ {&X86Emulator::exec_58_to_5F_pop, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 5F */ {&X86Emulator::exec_58_to_5F_pop, &X86Emulator::dasm_50_to_5F_push_pop},
    /* 60 */ {&X86Emulator::exec_60_pushaw_pushad, &X86Emulator::dasm_60_pushaw_pushad},
    /* 61 */ {&X86Emulator::exec_61_popaw_popad, &X86Emulator::dasm_61_popaw_popad},
    /* 62 */ {},
    /* 63 */ {},
    /* 64 */ {&X86Emulator::exec_64_fs, &X86Emulator::dasm_64_fs},
    /* 65 */ {&X86Emulator::exec_65_gs, &X86Emulator::dasm_65_gs},
    /* 66 */ {&X86Emulator::exec_66_operand_size, &X86Emulator::dasm_66_operand_size},
    /* 67 */ {&X86Emulator::exec_67_address_size, &X86Emulator::dasm_67_address_size},
    /* 68 */ {&X86Emulator::exec_68_6A_push, &X86Emulator::dasm_68_6A_push},
    /* 69 */ {&X86Emulator::exec_69_6B_imul, &X86Emulator::dasm_69_6B_imul},
    /* 6A */ {&X86Emulator::exec_68_6A_push, &X86Emulator::dasm_68_6A_push},
    /* 6B */ {&X86Emulator::exec_69_6B_imul, &X86Emulator::dasm_69_6B_imul},
    /* 6C */ {},
    /* 6D */ {},
    /* 6E */ {},
    /* 6F */ {},
    /* 70 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 71 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 72 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 73 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 74 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 75 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 76 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 77 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 78 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 79 */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 7A */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 7B */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 7C */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 7D */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 7E */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 7F */ {&X86Emulator::exec_70_to_7F_jcc, &X86Emulator::dasm_70_to_7F_jcc},
    /* 80 */ {&X86Emulator::exec_80_to_83_imm_math, &X86Emulator::dasm_80_to_83_imm_math},
    /* 81 */ {&X86Emulator::exec_80_to_83_imm_math, &X86Emulator::dasm_80_to_83_imm_math},
    /* 82 */ {&X86Emulator::exec_80_to_83_imm_math, &X86Emulator::dasm_80_to_83_imm_math},
    /* 83 */ {&X86Emulator::exec_80_to_83_imm_math, &X86Emulator::dasm_80_to_83_imm_math},
    /* 84 */ {&X86Emulator::exec_84_85_test_rm, &X86Emulator::dasm_84_85_test_rm},
    /* 85 */ {&X86Emulator::exec_84_85_test_rm, &X86Emulator::dasm_84_85_test_rm},
    /* 86 */ {&X86Emulator::exec_86_87_xchg_rm, &X86Emulator::dasm_86_87_xchg_rm},
    /* 87 */ {&X86Emulator::exec_86_87_xchg_rm, &X86Emulator::dasm_86_87_xchg_rm},
    /* 88 */ {&X86Emulator::exec_88_to_8B_mov_rm, &X86Emulator::dasm_88_to_8B_mov_rm},
    /* 89 */ {&X86Emulator::exec_88_to_8B_mov_rm, &X86Emulator::dasm_88_to_8B_mov_rm},
    /* 8A */ {&X86Emulator::exec_88_to_8B_mov_rm, &X86Emulator::dasm_88_to_8B_mov_rm},
    /* 8B */ {&X86Emulator::exec_88_to_8B_mov_rm, &X86Emulator::dasm_88_to_8B_mov_rm},
    /* 8C */ {},
    /* 8D */ {&X86Emulator::exec_8D_lea, &X86Emulator::dasm_8D_lea},
    /* 8E */ {},
    /* 8F */ {&X86Emulator::exec_8F_pop_rm, &X86Emulator::dasm_8F_pop_rm},
    /* 90 */ {&X86Emulator::exec_90_to_97_xchg_eax, &X86Emulator::dasm_90_to_97_xchg_eax},
    /* 91 */ {&X86Emulator::exec_90_to_97_xchg_eax, &X86Emulator::dasm_90_to_97_xchg_eax},
    /* 92 */ {&X86Emulator::exec_90_to_97_xchg_eax, &X86Emulator::dasm_90_to_97_xchg_eax},
    /* 93 */ {&X86Emulator::exec_90_to_97_xchg_eax, &X86Emulator::dasm_90_to_97_xchg_eax},
    /* 94 */ {&X86Emulator::exec_90_to_97_xchg_eax, &X86Emulator::dasm_90_to_97_xchg_eax},
    /* 95 */ {&X86Emulator::exec_90_to_97_xchg_eax, &X86Emulator::dasm_90_to_97_xchg_eax},
    /* 96 */ {&X86Emulator::exec_90_to_97_xchg_eax, &X86Emulator::dasm_90_to_97_xchg_eax},
    /* 97 */ {&X86Emulator::exec_90_to_97_xchg_eax, &X86Emulator::dasm_90_to_97_xchg_eax},
    /* 98 */ {&X86Emulator::exec_98_cbw_cwde, &X86Emulator::dasm_98_cbw_cwde},
    /* 99 */ {&X86Emulator::exec_99_cwd_cdq, &X86Emulator::dasm_99_cwd_cdq},
    /* 9A */ {},
    /* 9B */ {},
    /* 9C */ {&X86Emulator::exec_9C_pushfw_pushfd, &X86Emulator::dasm_9C_pushfw_pushfd},
    /* 9D */ {&X86Emulator::exec_9D_popfw_popfd, &X86Emulator::dasm_9D_popfw_popfd},
    /* 9E */ {},
    /* 9F */ {&X86Emulator::exec_9F_lahf, &X86Emulator::dasm_9F_lahf},
    /* A0 */ {&X86Emulator::exec_A0_A1_A2_A3_mov_eax_memabs, &X86Emulator::dasm_A0_A1_A2_A3_mov_eax_memabs},
    /* A1 */ {&X86Emulator::exec_A0_A1_A2_A3_mov_eax_memabs, &X86Emulator::dasm_A0_A1_A2_A3_mov_eax_memabs},
    /* A2 */ {&X86Emulator::exec_A0_A1_A2_A3_mov_eax_memabs, &X86Emulator::dasm_A0_A1_A2_A3_mov_eax_memabs},
    /* A3 */ {&X86Emulator::exec_A0_A1_A2_A3_mov_eax_memabs, &X86Emulator::dasm_A0_A1_A2_A3_mov_eax_memabs},
    /* A4 */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* A5 */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* A6 */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* A7 */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* A8 */ {&X86Emulator::exec_A8_A9_test_eax_imm, &X86Emulator::dasm_A8_A9_test_eax_imm},
    /* A9 */ {&X86Emulator::exec_A8_A9_test_eax_imm, &X86Emulator::dasm_A8_A9_test_eax_imm},
    /* AA */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* AB */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* AC */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* AD */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* AE */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* AF */ {&X86Emulator::exec_A4_to_A7_AA_to_AF_string_ops, &X86Emulator::dasm_A4_to_A7_AA_to_AF_string_ops},
    /* B0 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B1 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B2 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B3 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B4 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B5 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B6 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B7 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B8 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* B9 */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* BA */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* BB */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* BC */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* BD */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* BE */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* BF */ {&X86Emulator::exec_B0_to_BF_mov_imm, &X86Emulator::dasm_B0_to_BF_mov_imm},
    /* C0 */ {&X86Emulator::exec_C0_C1_bit_shifts, &X86Emulator::dasm_C0_C1_bit_shifts},
    /* C1 */ {&X86Emulator::exec_C0_C1_bit_shifts, &X86Emulator::dasm_C0_C1_bit_shifts},
    /* C2 */ {&X86Emulator::exec_C2_C3_CA_CB_ret, &X86Emulator::dasm_C2_C3_CA_CB_ret},
    /* C3 */ {&X86Emulator::exec_C2_C3_CA_CB_ret, &X86Emulator::dasm_C2_C3_CA_CB_ret},
    /* C4 */ {},
    /* C5 */ {},
    /* C6 */ {&X86Emulator::exec_C6_C7_mov_rm_imm, &X86Emulator::dasm_C6_C7_mov_rm_imm},
    /* C7 */ {&X86Emulator::exec_C6_C7_mov_rm_imm, &X86Emulator::dasm_C6_C7_mov_rm_imm},
    /* C8 */ {&X86Emulator::exec_C8_enter, &X86Emulator::dasm_C8_enter},
    /* C9 */ {&X86Emulator::exec_C9_leave, &X86Emulator::dasm_C9_leave},
    /* CA */ {&X86Emulator::exec_C2_C3_CA_CB_ret, &X86Emulator::dasm_C2_C3_CA_CB_ret},
    /* CB */ {&X86Emulator::exec_C2_C3_CA_CB_ret, &X86Emulator::dasm_C2_C3_CA_CB_ret},
    /* CC */ {&X86Emulator::exec_CC_CD_int, &X86Emulator::dasm_CC_CD_int},
    /* CD */ {&X86Emulator::exec_CC_CD_int, &X86Emulator::dasm_CC_CD_int},
    /* CE */ {&X86Emulator::exec_CE_into, &X86Emulator::dasm_CE_into},
    /* CF */ {&X86Emulator::exec_CF_iret, &X86Emulator::dasm_CF_iret},
    /* D0 */ {&X86Emulator::exec_D0_to_D3_bit_shifts, &X86Emulator::dasm_D0_to_D3_bit_shifts},
    /* D1 */ {&X86Emulator::exec_D0_to_D3_bit_shifts, &X86Emulator::dasm_D0_to_D3_bit_shifts},
    /* D2 */ {&X86Emulator::exec_D0_to_D3_bit_shifts, &X86Emulator::dasm_D0_to_D3_bit_shifts},
    /* D3 */ {&X86Emulator::exec_D0_to_D3_bit_shifts, &X86Emulator::dasm_D0_to_D3_bit_shifts},
    /* D4 */ {&X86Emulator::exec_D4_amx_aam, &X86Emulator::dasm_D4_amx_aam},
    /* D5 */ {&X86Emulator::exec_D5_adx_aad, &X86Emulator::dasm_D5_adx_aad},
    /* D6 */ {},
    /* D7 */ {},
    /* D8 */ {&X86Emulator::exec_D8_DC_float_basic_math, &X86Emulator::dasm_D8_DC_float_basic_math},
    /* D9 */ {&X86Emulator::exec_D9_DD_float_moves_and_analytical_math, &X86Emulator::dasm_D9_DD_float_moves_and_analytical_math},
    /* DA */ {&X86Emulator::exec_DA_DB_float_cmov_and_int_math, &X86Emulator::dasm_DA_DB_float_cmov_and_int_math},
    /* DB */ {&X86Emulator::exec_DA_DB_float_cmov_and_int_math, &X86Emulator::dasm_DA_DB_float_cmov_and_int_math},
    /* DC */ {&X86Emulator::exec_D8_DC_float_basic_math, &X86Emulator::dasm_D8_DC_float_basic_math},
    /* DD */ {&X86Emulator::exec_D9_DD_float_moves_and_analytical_math, &X86Emulator::dasm_D9_DD_float_moves_and_analytical_math},
    /* DE */ {&X86Emulator::exec_DE_float_misc1, &X86Emulator::dasm_DE_float_misc1},
    /* DF */ {&X86Emulator::exec_DF_float_misc2, &X86Emulator::dasm_DF_float_misc2},
    /* E0 */ {&X86Emulator::exec_E0_to_E3_jecx_loop_mnemonics, &X86Emulator::dasm_E0_to_E3_jecx_loop_mnemonics},
    /* E1 */ {&X86Emulator::exec_E0_to_E3_jecx_loop_mnemonics, &X86Emulator::dasm_E0_to_E3_jecx_loop_mnemonics},
    /* E2 */ {&X86Emulator::exec_E0_to_E3_jecx_loop_mnemonics, &X86Emulator::dasm_E0_to_E3_jecx_loop_mnemonics},
    /* E3 */ {&X86Emulator::exec_E0_to_E3_jecx_loop_mnemonics, &X86Emulator::dasm_E0_to_E3_jecx_loop_mnemonics},
    /* E4 */ {&X86Emulator::exec_E4_E5_EC_ED_in, &X86Emulator::dasm_E4_E5_EC_ED_in},
    /* E5 */ {&X86Emulator::exec_E4_E5_EC_ED_in, &X86Emulator::dasm_E4_E5_EC_ED_in},
    /* E6 */ {&X86Emulator::exec_E6_E7_EE_EF_out, &X86Emulator::dasm_E6_E7_EE_EF_out},
    /* E7 */ {&X86Emulator::exec_E6_E7_EE_EF_out, &X86Emulator::dasm_E6_E7_EE_EF_out},
    /* E8 */ {&X86Emulator::exec_E8_E9_call_jmp, &X86Emulator::dasm_E8_E9_call_jmp},
    /* E9 */ {&X86Emulator::exec_E8_E9_call_jmp, &X86Emulator::dasm_E8_E9_call_jmp},
    /* EA */ {},
    /* EB */ {&X86Emulator::exec_EB_jmp, &X86Emulator::dasm_EB_jmp},
    /* EC */ {&X86Emulator::exec_E4_E5_EC_ED_in, &X86Emulator::dasm_E4_E5_EC_ED_in},
    /* ED */ {&X86Emulator::exec_E4_E5_EC_ED_in, &X86Emulator::dasm_E4_E5_EC_ED_in},
    /* EE */ {&X86Emulator::exec_E6_E7_EE_EF_out, &X86Emulator::dasm_E6_E7_EE_EF_out},
    /* EF */ {&X86Emulator::exec_E6_E7_EE_EF_out, &X86Emulator::dasm_E6_E7_EE_EF_out},
    /* F0 */ {&X86Emulator::exec_F0_lock, &X86Emulator::dasm_F0_lock},
    /* F1 */ {},
    /* F2 */ {&X86Emulator::exec_F2_F3_repz_repnz, &X86Emulator::dasm_F2_F3_repz_repnz},
    /* F3 */ {&X86Emulator::exec_F2_F3_repz_repnz, &X86Emulator::dasm_F2_F3_repz_repnz},
    /* F4 */ {},
    /* F5 */ {&X86Emulator::exec_F5_cmc, &X86Emulator::dasm_F5_cmc},
    /* F6 */ {&X86Emulator::exec_F6_F7_misc_math, &X86Emulator::dasm_F6_F7_misc_math},
    /* F7 */ {&X86Emulator::exec_F6_F7_misc_math, &X86Emulator::dasm_F6_F7_misc_math},
    /* F8 */ {&X86Emulator::exec_F8_clc, &X86Emulator::dasm_F8_clc},
    /* F9 */ {&X86Emulator::exec_F9_stc, &X86Emulator::dasm_F9_stc},
    /* FA */ {&X86Emulator::exec_FA_cli, &X86Emulator::dasm_FA_cli},
    /* FB */ {&X86Emulator::exec_FB_sti, &X86Emulator::dasm_FB_sti},
    /* FC */ {&X86Emulator::exec_FC_cld, &X86Emulator::dasm_FC_cld},
    /* FD */ {&X86Emulator::exec_FD_std, &X86Emulator::dasm_FD_std},
    /* FE */ {&X86Emulator::exec_FE_FF_inc_dec_misc, &X86Emulator::dasm_FE_FF_inc_dec_misc},
    /* FF */ {&X86Emulator::exec_FE_FF_inc_dec_misc, &X86Emulator::dasm_FE_FF_inc_dec_misc},
};

const X86Emulator::OpcodeImplementation X86Emulator::fns_0F[0x100] = {
    /* 0F00 */ {},
    /* 0F01 */ {},
    /* 0F02 */ {},
    /* 0F03 */ {},
    /* 0F04 */ {},
    /* 0F05 */ {},
    /* 0F06 */ {},
    /* 0F07 */ {},
    /* 0F08 */ {},
    /* 0F09 */ {},
    /* 0F0A */ {},
    /* 0F0B */ {},
    /* 0F0C */ {},
    /* 0F0D */ {},
    /* 0F0E */ {},
    /* 0F0F */ {},
    /* 0F10 */ {&X86Emulator::exec_0F_10_11_mov_xmm, &X86Emulator::dasm_0F_10_11_mov_xmm},
    /* 0F11 */ {&X86Emulator::exec_0F_10_11_mov_xmm, &X86Emulator::dasm_0F_10_11_mov_xmm},
    /* 0F12 */ {},
    /* 0F13 */ {},
    /* 0F14 */ {},
    /* 0F15 */ {},
    /* 0F16 */ {},
    /* 0F17 */ {},
    /* 0F18 */ {&X86Emulator::exec_0F_18_to_1F_prefetch_or_nop, &X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop},
    /* 0F19 */ {&X86Emulator::exec_0F_18_to_1F_prefetch_or_nop, &X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop},
    /* 0F1A */ {&X86Emulator::exec_0F_18_to_1F_prefetch_or_nop, &X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop},
    /* 0F1B */ {&X86Emulator::exec_0F_18_to_1F_prefetch_or_nop, &X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop},
    /* 0F1C */ {&X86Emulator::exec_0F_18_to_1F_prefetch_or_nop, &X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop},
    /* 0F1D */ {&X86Emulator::exec_0F_18_to_1F_prefetch_or_nop, &X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop},
    /* 0F1E */ {&X86Emulator::exec_0F_18_to_1F_prefetch_or_nop, &X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop},
    /* 0F1F */ {&X86Emulator::exec_0F_18_to_1F_prefetch_or_nop, &X86Emulator::dasm_0F_18_to_1F_prefetch_or_nop},
    /* 0F20 */ {},
    /* 0F21 */ {},
    /* 0F22 */ {},
    /* 0F23 */ {},
    /* 0F24 */ {},
    /* 0F25 */ {},
    /* 0F26 */ {},
    /* 0F27 */ {},
    /* 0F28 */ {},
    /* 0F29 */ {},
    /* 0F2A */ {},
    /* 0F2B */ {},
    /* 0F2C */ {},
    /* 0F2D */ {},
    /* 0F2E */ {},
    /* 0F2F */ {},
    /* 0F30 */ {},
    /* 0F31 */ {&X86Emulator::exec_0F_31_rdtsc, &X86Emulator::dasm_0F_31_rdtsc},
    /* 0F32 */ {},
    /* 0F33 */ {},
    /* 0F34 */ {},
    /* 0F35 */ {},
    /* 0F36 */ {},
    /* 0F37 */ {},
    /* 0F38 */ {},
    /* 0F39 */ {},
    /* 0F3A */ {},
    /* 0F3B */ {},
    /* 0F3C */ {},
    /* 0F3D */ {},
    /* 0F3E */ {},
    /* 0F3F */ {},
    /* 0F40 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F41 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F42 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F43 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F44 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F45 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F46 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F47 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F48 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F49 */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F4A */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F4B */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F4C */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F4D */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F4E */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F4F */ {&X86Emulator::exec_0F_40_to_4F_cmov_rm, &X86Emulator::dasm_0F_40_to_4F_cmov_rm},
    /* 0F50 */ {},
    /* 0F51 */ {},
    /* 0F52 */ {},
    /* 0F53 */ {},
    /* 0F54 */ {},
    /* 0F55 */ {},
    /* 0F56 */ {},
    /* 0F57 */ {},
    /* 0F58 */ {},
    /* 0F59 */ {},
    /* 0F5A */ {},
    /* 0F5B */ {},
    /* 0F5C */ {},
    /* 0F5D */ {},
    /* 0F5E */ {},
    /* 0F5F */ {},
    /* 0F60 */ {},
    /* 0F61 */ {},
    /* 0F62 */ {},
    /* 0F63 */ {},
    /* 0F64 */ {},
    /* 0F65 */ {},
    /* 0F66 */ {},
    /* 0F67 */ {},
    /* 0F68 */ {},
    /* 0F69 */ {},
    /* 0F6A */ {},
    /* 0F6B */ {},
    /* 0F6C */ {},
    /* 0F6D */ {},
    /* 0F6E */ {},
    /* 0F6F */ {},
    /* 0F70 */ {},
    /* 0F71 */ {},
    /* 0F72 */ {},
    /* 0F73 */ {},
    /* 0F74 */ {},
    /* 0F75 */ {},
    /* 0F76 */ {},
    /* 0F77 */ {},
    /* 0F78 */ {},
    /* 0F79 */ {},
    /* 0F7A */ {},
    /* 0F7B */ {},
    /* 0F7C */ {},
    /* 0F7D */ {},
    /* 0F7E */ {&X86Emulator::exec_0F_7E_7F_mov_xmm, &X86Emulator::dasm_0F_7E_7F_mov_xmm},
    /* 0F7F */ {&X86Emulator::exec_0F_7E_7F_mov_xmm, &X86Emulator::dasm_0F_7E_7F_mov_xmm},
    /* 0F80 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F81 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F82 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F83 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F84 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F85 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F86 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F87 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F88 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F89 */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F8A */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F8B */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F8C */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F8D */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F8E */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F8F */ {&X86Emulator::exec_0F_80_to_8F_jcc, &X86Emulator::dasm_0F_80_to_8F_jcc},
    /* 0F90 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F91 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F92 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F93 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F94 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F95 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F96 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F97 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F98 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F99 */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F9A */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F9B */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F9C */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F9D */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F9E */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0F9F */ {&X86Emulator::exec_0F_90_to_9F_setcc_rm, &X86Emulator::dasm_0F_90_to_9F_setcc_rm},
    /* 0FA0 */ {&X86Emulator::exec_06_0E_16_1E_0FA0_0FA8_push_segment_reg, &X86Emulator::dasm_06_0E_16_1E_0FA0_0FA8_push_segment_reg},
    /* 0FA1 */ {&X86Emulator::exec_07_17_1F_0FA1_0FA9_pop_segment_reg, &X86Emulator::dasm_07_17_1F_0FA1_0FA9_pop_segment_reg},
    /* 0FA2 */ {&X86Emulator::exec_0F_A2_cpuid, &X86Emulator::dasm_0F_A2_cpuid},
    /* 0FA3 */ {&X86Emulator::exec_0F_A3_AB_B3_BB_bit_tests, &X86Emulator::dasm_0F_A3_AB_B3_BB_bit_tests},
    /* 0FA4 */ {&X86Emulator::exec_0F_A4_A5_AC_AD_shld_shrd, &X86Emulator::dasm_0F_A4_A5_AC_AD_shld_shrd},
    /* 0FA5 */ {&X86Emulator::exec_0F_A4_A5_AC_AD_shld_shrd, &X86Emulator::dasm_0F_A4_A5_AC_AD_shld_shrd},
    /* 0FA6 */ {},
    /* 0FA7 */ {},
    /* 0FA8 */ {&X86Emulator::exec_06_0E_16_1E_0FA0_0FA8_push_segment_reg, &X86Emulator::dasm_06_0E_16_1E_0FA0_0FA8_push_segment_reg},
    /* 0FA9 */ {&X86Emulator::exec_07_17_1F_0FA1_0FA9_pop_segment_reg, &X86Emulator::dasm_07_17_1F_0FA1_0FA9_pop_segment_reg},
    /* 0FAA */ {},
    /* 0FAB */ {&X86Emulator::exec_0F_A3_AB_B3_BB_bit_tests, &X86Emulator::dasm_0F_A3_AB_B3_BB_bit_tests},
    /* 0FAC */ {&X86Emulator::exec_0F_A4_A5_AC_AD_shld_shrd, &X86Emulator::dasm_0F_A4_A5_AC_AD_shld_shrd},
    /* 0FAD */ {&X86Emulator::exec_0F_A4_A5_AC_AD_shld_shrd, &X86Emulator::dasm_0F_A4_A5_AC_AD_shld_shrd},
    /* 0FAE */ {},
    /* 0FAF */ {&X86Emulator::exec_0F_AF_imul, &X86Emulator::dasm_0F_AF_imul},
    /* 0FB0 */ {},
    /* 0FB1 */ {},
    /* 0FB2 */ {},
    /* 0FB3 */ {&X86Emulator::exec_0F_A3_AB_B3_BB_bit_tests, &X86Emulator::dasm_0F_A3_AB_B3_BB_bit_tests},
    /* 0FB4 */ {},
    /* 0FB5 */ {},
    /* 0FB6 */ {&X86Emulator::exec_0F_B6_B7_BE_BF_movzx_movsx, &X86Emulator::dasm_0F_B6_B7_BE_BF_movzx_movsx},
    /* 0FB7 */ {&X86Emulator::exec_0F_B6_B7_BE_BF_movzx_movsx, &X86Emulator::dasm_0F_B6_B7_BE_BF_movzx_movsx},
    /* 0FB8 */ {},
    /* 0FB9 */ {},
    /* 0FBA */ {&X86Emulator::exec_0F_BA_bit_tests, &X86Emulator::dasm_0F_BA_bit_tests},
    /* 0FBB */ {&X86Emulator::exec_0F_A3_AB_B3_BB_bit_tests, &X86Emulator::dasm_0F_A3_AB_B3_BB_bit_tests},
    /* 0FBC */ {&X86Emulator::exec_0F_BC_BD_bsf_bsr, &X86Emulator::dasm_0F_BC_BD_bsf_bsr},
    /* 0FBD */ {&X86Emulator::exec_0F_BC_BD_bsf_bsr, &X86Emulator::dasm_0F_BC_BD_bsf_bsr},
    /* 0FBE */ {&X86Emulator::exec_0F_B6_B7_BE_BF_movzx_movsx, &X86Emulator::dasm_0F_B6_B7_BE_BF_movzx_movsx},
    /* 0FBF */ {&X86Emulator::exec_0F_B6_B7_BE_BF_movzx_movsx, &X86Emulator::dasm_0F_B6_B7_BE_BF_movzx_movsx},
    /* 0FC0 */ {&X86Emulator::exec_0F_C0_C1_xadd_rm, &X86Emulator::dasm_0F_C0_C1_xadd_rm},
    /* 0FC1 */ {&X86Emulator::exec_0F_C0_C1_xadd_rm, &X86Emulator::dasm_0F_C0_C1_xadd_rm},
    /* 0FC2 */ {},
    /* 0FC3 */ {},
    /* 0FC4 */ {},
    /* 0FC5 */ {},
    /* 0FC6 */ {},
    /* 0FC7 */ {},
    /* 0FC8 */ {&X86Emulator::exec_0F_C8_to_CF_bswap, &X86Emulator::dasm_0F_C8_to_CF_bswap},
    /* 0FC9 */ {&X86Emulator::exec_0F_C8_to_CF_bswap, &X86Emulator::dasm_0F_C8_to_CF_bswap},
    /* 0FCA */ {&X86Emulator::exec_0F_C8_to_CF_bswap, &X86Emulator::dasm_0F_C8_to_CF_bswap},
    /* 0FCB */ {&X86Emulator::exec_0F_C8_to_CF_bswap, &X86Emulator::dasm_0F_C8_to_CF_bswap},
    /* 0FCC */ {&X86Emulator::exec_0F_C8_to_CF_bswap, &X86Emulator::dasm_0F_C8_to_CF_bswap},
    /* 0FCD */ {&X86Emulator::exec_0F_C8_to_CF_bswap, &X86Emulator::dasm_0F_C8_to_CF_bswap},
    /* 0FCE */ {&X86Emulator::exec_0F_C8_to_CF_bswap, &X86Emulator::dasm_0F_C8_to_CF_bswap},
    /* 0FCF */ {&X86Emulator::exec_0F_C8_to_CF_bswap, &X86Emulator::dasm_0F_C8_to_CF_bswap},
    /* 0FD0 */ {},
    /* 0FD1 */ {},
    /* 0FD2 */ {},
    /* 0FD3 */ {},
    /* 0FD4 */ {},
    /* 0FD5 */ {},
    /* 0FD6 */ {&X86Emulator::exec_0F_D6_movq_variants, &X86Emulator::dasm_0F_D6_movq_variants},
    /* 0FD7 */ {},
    /* 0FD8 */ {},
    /* 0FD9 */ {},
    /* 0FDA */ {},
    /* 0FDB */ {},
    /* 0FDC */ {},
    /* 0FDD */ {},
    /* 0FDE */ {},
    /* 0FDF */ {},
    /* 0FE0 */ {},
    /* 0FE1 */ {},
    /* 0FE2 */ {},
    /* 0FE3 */ {},
    /* 0FE4 */ {},
    /* 0FE5 */ {},
    /* 0FE6 */ {},
    /* 0FE7 */ {},
    /* 0FE8 */ {},
    /* 0FE9 */ {},
    /* 0FEA */ {},
    /* 0FEB */ {},
    /* 0FEC */ {},
    /* 0FED */ {},
    /* 0FEE */ {},
    /* 0FEF */ {},
    /* 0FF0 */ {},
    /* 0FF1 */ {},
    /* 0FF2 */ {},
    /* 0FF3 */ {},
    /* 0FF4 */ {},
    /* 0FF5 */ {},
    /* 0FF6 */ {},
    /* 0FF7 */ {},
    /* 0FF8 */ {},
    /* 0FF9 */ {},
    /* 0FFA */ {},
    /* 0FFB */ {},
    /* 0FFC */ {},
    /* 0FFD */ {},
    /* 0FFE */ {},
    /* 0FFF */ {},
};

std::string X86Emulator::Overrides::str() const {
  std::vector<const char*> tokens;
  const char* segment_name = this->overridden_segment_name();
  if (segment_name) {
    tokens.emplace_back(segment_name);
  }
  if (this->operand_size) {
    tokens.emplace_back("operand_size");
  }
  if (this->address_size) {
    tokens.emplace_back("address_size");
  }
  if (this->wait) {
    tokens.emplace_back("wait");
  }
  if (this->lock) {
    tokens.emplace_back("lock");
  }
  if (this->repeat_nz) {
    tokens.emplace_back("repeat_nz");
  }
  if (this->repeat_z) {
    tokens.emplace_back("repeat_z");
  }
  if (tokens.empty()) {
    return "(none)";
  } else {
    return "(" + phosg::join(tokens, ",") + ")";
  }
}

void X86Emulator::Overrides::on_opcode_complete() {
  if (!this->should_clear) {
    this->should_clear = true;
  } else {
    this->prefix_bytes = 0;
    this->segment = Segment::NONE;
    this->operand_size = false;
    this->address_size = false;
    this->wait = false;
    this->lock = false;
    this->repeat_nz = false;
    this->repeat_z = false;
  }
}

const char* X86Emulator::Overrides::overridden_segment_name() const {
  return name_for_segment(this->segment);
}

void X86Emulator::execute_one() {
  // This is a loop because prefix bytes are implemented as separate opcodes, so we want to call the prefix handler and
  // the opcode handler as if they were a single opcode.
  for (bool should_execute_again = true; (this->exit_count == 0) && should_execute_again;) {
    uint8_t opcode = this->fetch_instruction_byte();
    auto fn = this->fns[opcode].exec;
    if (fn) {
      (this->*fn)(opcode);
    } else {
      this->exec_unimplemented(opcode);
    }
    should_execute_again = !this->overrides.should_clear;
    this->overrides.on_opcode_complete();
  }
}

std::string X86Emulator::disassemble_one(DisassemblyState& s) {
  size_t start_offset = s.r.where();

  std::string dasm;
  while (dasm.empty()) {
    try {
      s.opcode = s.r.get_u8();
      auto dasm_fn = X86Emulator::fns[s.opcode].dasm;
      dasm = dasm_fn ? dasm_fn(s) : X86Emulator::dasm_unimplemented(s);
    } catch (const std::out_of_range&) {
      dasm = ".incomplete";
    } catch (const std::exception& e) {
      dasm = std::format(".failed   ({})", e.what());
    }
    s.overrides.on_opcode_complete();
  }

  if (s.include_hex) {
    size_t num_bytes = s.r.where() - start_offset;
    std::string data_str = phosg::format_data_string(
        s.r.preadx(start_offset, num_bytes), phosg::FormatDataStringFlags::HEX_ONLY);
    data_str.resize(std::max<size_t>(data_str.size() + 3, 23), ' ');
    return data_str + dasm;
  } else {
    return dasm;
  }
}

std::string X86Emulator::disassemble(
    const void* vdata,
    size_t size,
    uint32_t start_address,
    const std::multimap<uint32_t, std::string>* labels,
    bool include_hex) {
  static const std::multimap<uint32_t, std::string> empty_labels_map = {};
  DisassemblyState s = {
      phosg::StringReader(vdata, size),
      start_address,
      include_hex,
      0,
      {},
      Overrides(),
      {},
      labels ? labels : &empty_labels_map,
      nullptr};

  // Generate disassembly lines for each opcode
  std::map<uint32_t, std::pair<std::string, uint32_t>> lines; // {pc: (line, next_pc)}
  while (!s.r.eof()) {
    uint32_t pc = s.start_address + s.r.where();
    std::string line = std::format("{:08X} ", pc);
    line += X86Emulator::disassemble_one(s) + "\n";
    uint32_t next_pc = s.start_address + s.r.where();
    lines.emplace(pc, std::make_pair(std::move(line), next_pc));
  }

  // TODO: Implement backups like we do in M68KEmulator::disassemble

  // Generate output lines, including passed-in labels and branch target labels
  size_t ret_bytes = 0;
  std::deque<std::string> ret_lines;
  auto branch_refs_it = s.branch_refs.lower_bound(start_address);
  auto label_it = s.labels->lower_bound(start_address);

  for (auto line_it = lines.begin(); line_it != lines.end(); line_it = lines.find(line_it->second.second)) {
    uint32_t pc = line_it->first;
    std::string& line = line_it->second.first;

    // TODO: Deduplicate this functionality (label iteration + line assembly) across the emulator implementations
    for (; label_it != s.labels->end() && label_it->first <= pc; label_it++) {
      std::string label;
      if (label_it->first != pc) {
        label = std::format("{}: // at {:08X} (misaligned)\n", label_it->second, label_it->first);
      } else {
        label = std::format("{}:\n", label_it->second);
      }
      ret_bytes += label.size();
      ret_lines.emplace_back(std::move(label));
    }
    for (; (branch_refs_it != s.branch_refs.end()) && (branch_refs_it->first <= pc); branch_refs_it++) {
      auto label = EmulatorBase::format_label(pc, branch_refs_it->first, branch_refs_it->second);
      ret_bytes += label.size();
      ret_lines.emplace_back(std::move(label));
    }

    ret_bytes += line.size();
    // TODO: we can eliminate this copy by making ret_lines instead keep references into the lines map. We can't just
    // move the line contents into ret_lines here because disassembly lines may appear multiple times in the output.
    // (Technically this should not be true, but I'm too lazy to verify as such right now.)
    ret_lines.emplace_back(line);
  }

  // Phase 4: assemble the output lines into a single string and return it
  std::string ret;
  ret.reserve(ret_bytes);
  for (const auto& line : ret_lines) {
    ret += line;
  }
  return ret;
}

DisassembleResult X86Emulator::disassemble_structured(
    const void* vdata, size_t size, uint32_t start_address, const std::multimap<uint32_t, std::string>* labels) {
  static const std::multimap<uint32_t, std::string> empty_labels_map = {};
  DisassemblyState s = {
      phosg::StringReader(vdata, size),
      start_address,
      false,
      0,
      {},
      Overrides(),
      {},
      labels ? labels : &empty_labels_map,
      nullptr};

  DisassembleResult res;
  while (!s.r.eof()) {
    auto& segment = res.segments.emplace_back();
    size_t segment_offset = s.r.where();
    segment.address = s.start_address + segment_offset;
    segment.disassembly = X86Emulator::disassemble_one(s);
    segment.size = (s.start_address + s.r.where()) - segment.address;
    for (auto it = s.imm_offsets.lower_bound(std::make_pair(segment_offset, 0));
        (it != s.imm_offsets.end()) && (it->first < segment_offset + segment.size);
        it++) {
      segment.imm_offsets.emplace(std::make_pair(it->first - segment_offset, it->second));
    }
  }

  res.import_labels(*s.labels, &s.branch_refs);
  return res;
}

void X86Emulator::import_state(FILE* stream) {
  uint8_t version = phosg::freadx<uint8_t>(stream);
  if (version > 2) {
    throw std::runtime_error("Unknown format version");
  }
  if (version >= 1) {
    this->behavior = phosg::freadx<Behavior>(stream);
    this->tsc_offset = phosg::freadx<phosg::le_uint64_t>(stream);
    uint64_t num_tsc_overrides = phosg::freadx<phosg::le_uint64_t>(stream);
    this->tsc_overrides.clear();
    while (this->tsc_overrides.size() < num_tsc_overrides) {
      this->tsc_overrides.emplace_back(phosg::freadx<phosg::le_uint64_t>(stream));
    }
  } else {
    this->behavior = Behavior::SPECIFICATION;
    this->tsc_offset = 0;
    this->tsc_overrides.clear();
  }

  this->regs.import_state(stream);
  this->mem->import_state(stream);
}

void X86Emulator::export_state(FILE* stream) const {
  phosg::fwritex<uint8_t>(stream, 1); // version

  phosg::fwritex<Behavior>(stream, this->behavior);
  phosg::fwritex<phosg::le_uint64_t>(stream, this->tsc_offset);
  phosg::fwritex<phosg::le_uint64_t>(stream, this->tsc_overrides.size());
  for (uint64_t tsc_override : this->tsc_overrides) {
    phosg::fwritex<phosg::le_uint64_t>(stream, tsc_override);
  }

  this->regs.export_state(stream);
  this->mem->export_state(stream);
}

// Returns (reg_num, operand_size) or (0xFF, 0xFF) if no match
static std::pair<uint8_t, uint8_t> int_register_num_for_name(const std::string& name) {
  if ((name.size() == 3) && (::tolower(name[0]) == 'e')) {
    char ch = ::tolower(name[2]);
    switch (::tolower(name[1])) {
      case 'a':
        if (ch == 'x') {
          return std::make_pair(0, 4);
        }
        break;
      case 'b':
        if (ch == 'p') {
          return std::make_pair(5, 4);
        } else if (ch == 'x') {
          return std::make_pair(3, 4);
        }
        break;
      case 'c':
        if (ch == 'x') {
          return std::make_pair(1, 4);
        }
        break;
      case 'd':
        if (ch == 'i') {
          return std::make_pair(7, 4);
        } else if (ch == 'x') {
          return std::make_pair(2, 4);
        }
        break;
      case 's':
        if (ch == 'i') {
          return std::make_pair(6, 4);
        } else if (ch == 'p') {
          return std::make_pair(4, 4);
        }
        break;
    }
  } else if (name.size() == 2) {
    char ch = ::tolower(name[1]);
    switch (::tolower(name[0])) {
      case 'a':
        if (ch == 'h') {
          return std::make_pair(4, 1);
        } else if (ch == 'l') {
          return std::make_pair(0, 1);
        } else if (ch == 'x') {
          return std::make_pair(0, 2);
        }
        break;
      case 'b':
        if (ch == 'h') {
          return std::make_pair(7, 1);
        } else if (ch == 'l') {
          return std::make_pair(3, 1);
        } else if (ch == 'p') {
          return std::make_pair(5, 2);
        } else if (ch == 'x') {
          return std::make_pair(3, 2);
        }
        break;
      case 'c':
        if (ch == 'h') {
          return std::make_pair(5, 1);
        } else if (ch == 'l') {
          return std::make_pair(1, 1);
        } else if (ch == 'x') {
          return std::make_pair(1, 2);
        }
        break;
      case 'd':
        if (ch == 'h') {
          return std::make_pair(6, 1);
        } else if (ch == 'i') {
          return std::make_pair(7, 2);
        } else if (ch == 'l') {
          return std::make_pair(2, 1);
        } else if (ch == 'x') {
          return std::make_pair(2, 2);
        }
        break;
      case 's':
        if (ch == 'i') {
          return std::make_pair(6, 2);
        } else if (ch == 'p') {
          return std::make_pair(4, 2);
        }
        break;
    }
  }
  return std::make_pair(0xFF, 0xFF);
}

static uint8_t float_register_num_for_name(const std::string& name) {
  if ((name.size() < 2) || (name.size() > 3) ||
      ((name[0] != 's') && (name[0] != 'S')) ||
      ((name[1] != 't') && (name[1] != 'T'))) {
    return 0xFF;
  } else if (name.size() == 2) {
    return 0;
  } else if (name[2] >= '0' && name[2] <= '7') {
    return name[2] - '0';
  } else {
    return 0xFF;
  }
}

static uint8_t xmm_register_num_for_name(const std::string& name) {
  if ((name.size() != 4) ||
      ((name[0] != 'x') && (name[0] != 'X')) ||
      ((name[1] != 'm') && (name[1] != 'M')) ||
      ((name[2] != 'm') && (name[2] != 'M')) ||
      (name[3] < '0') || (name[3] > '7')) {
    return 0xFF;
  } else {
    return name[3] - '0';
  }
}

static uint8_t segment_register_num_for_name(const std::string& name) {
  if ((name.size() != 2) || ((name[1] != 's') && (name[1] != 'S'))) {
    return 0xFF;
  } else if (name[0] == 's' || name[0] == 'S') {
    return 5; // ss
  } else if (name[0] >= 'c' && name[0] <= 'g') {
    return name[0] - 'c'; // cs, ds, es, fs, gs
  } else {
    return 0xFF;
  }
}

// Returns (register_num, is_32bit)
static std::pair<uint8_t, bool> reg_num_for_node(const Expression::Node& node) {
  const auto* lookup_node = dynamic_cast<const Expression::EnvLookupNode*>(&node);
  if (lookup_node) {
    auto ret = int_register_num_for_name(lookup_node->name);
    if (ret.second == 4) {
      return std::make_pair(ret.first, true);
    } else if (ret.second == 2) {
      return std::make_pair(ret.first, false);
    }
  }
  return std::make_pair(0xFF, false);
}

static std::tuple<uint8_t, uint8_t, bool> index_reg_info_for_node(const Expression::Node& node) {
  // It must be (reg * scale) or (scale * reg). Returns (reg_num, scale, is_32bit), with both reg_num and scale as 0xFF
  // if the node structure isn't a scaled reg reference
  const auto* mult_node = dynamic_cast<const Expression::BinaryOperatorNode*>(&node);
  if (!mult_node || (mult_node->type != Expression::BinaryOperatorNode::Type::MULTIPLY)) {
    return std::make_tuple(0xFF, 0xFF, false);
  }
  const auto* const_node = dynamic_cast<const Expression::ConstantNode*>(mult_node->left.get());
  const auto* reg_node = mult_node->right.get();
  if (!const_node) {
    const_node = dynamic_cast<const Expression::ConstantNode*>(mult_node->right.get());
    reg_node = mult_node->left.get();
  }
  if (!const_node) {
    // Neither side is a const expression
    return std::make_tuple(0xFF, 0xFF, false);
  }
  int64_t value = const_node->value.is_int() ? const_node->value.as_int() : 0;
  if ((value != 1) && (value != 2) && (value != 4) && (value != 8)) {
    // The const node isn't an acceptable index value
    return std::make_tuple(0xFF, 0xFF, false);
  }
  auto [reg_num, is_32bit] = reg_num_for_node(*reg_node);
  if (reg_num == 0xFF) {
    // The reg node isn't a 32-bit integer register
    return std::make_tuple(0xFF, 0xFF, false);
  }
  return std::make_tuple(reg_num, value, is_32bit);
}

static bool is_const_expression(const Expression::Node& node) {
  return node.is_const([](const std::string& name) -> bool {
    return (int_register_num_for_name(name).first == 0xFF) &&
        (float_register_num_for_name(name) == 0xFF) &&
        (xmm_register_num_for_name(name) == 0xFF) &&
        (segment_register_num_for_name(name) == 0xFF);
  });
}

X86Emulator::Assembler::Argument::Argument(const std::string& input_text, bool raw) {
  if (raw) {
    this->raw_data = input_text;
    this->type = Type::RAW;
    return;
  }

  std::string text = input_text;
  phosg::strip_whitespace(text);

  // Check for register names
  for (size_t z = 0; z < 8; z++) {
    auto int_reg_match = int_register_num_for_name(text);
    if (int_reg_match.first != 0xFF) {
      this->reg_num = int_reg_match.first;
      this->operand_size = int_reg_match.second;
      this->type = Type::INT_REGISTER;
      return;
    }
    auto float_reg_match = float_register_num_for_name(text);
    if (float_reg_match != 0xFF) {
      this->reg_num = float_reg_match;
      this->operand_size = 4;
      this->type = Type::FLOAT_REGISTER;
      return;
    }
    auto xmm_reg_match = xmm_register_num_for_name(text);
    if (xmm_reg_match != 0xFF) {
      this->reg_num = xmm_reg_match;
      this->operand_size = 16;
      this->type = Type::XMM_REGISTER;
      return;
    }
    auto seg_reg_match = segment_register_num_for_name(text);
    if (seg_reg_match != 0xFF) {
      this->reg_num = seg_reg_match;
      this->operand_size = 2;
      this->type = Type::SEGMENT_REGISTER;
      return;
    }
  }

  // Check for memory references
  this->operand_size = 0;
  if ((text.starts_with("byte") || text.starts_with("BYTE")) && (text[4] == ' ' || text[4] == '[')) {
    this->operand_size = 1;
    text = text.substr(4);
    phosg::strip_leading_whitespace(text);
  } else if ((text.starts_with("word") || text.starts_with("WORD")) && (text[4] == ' ' || text[4] == '[')) {
    this->operand_size = 2;
    text = text.substr(4);
    phosg::strip_leading_whitespace(text);
  } else if ((text.starts_with("dword") || text.starts_with("DWORD") || text.starts_with("float") || text.starts_with("FLOAT")) && (text[5] == ' ' || text[5] == '[')) {
    this->operand_size = 4;
    text = text.substr(5);
    phosg::strip_leading_whitespace(text);
  } else if ((text.starts_with("qword") || text.starts_with("QWORD")) && (text[5] == ' ' || text[5] == '[')) {
    this->operand_size = 8;
    text = text.substr(5);
    phosg::strip_leading_whitespace(text);
  } else if ((text.starts_with("double") || text.starts_with("DOUBLE")) && (text[6] == ' ' || text[6] == '[')) {
    this->operand_size = 8;
    text = text.substr(6);
    phosg::strip_leading_whitespace(text);
  } else if ((text.starts_with("long double") || text.starts_with("LONG DOUBLE")) && (text[11] == ' ' || text[11] == '[')) {
    this->operand_size = 10;
    text = text.substr(11);
    phosg::strip_leading_whitespace(text);
  } else if ((text.starts_with("oword") || text.starts_with("OWORD")) && (text[5] == ' ' || text[5] == '[')) {
    this->operand_size = 16;
    text = text.substr(5);
    phosg::strip_leading_whitespace(text);
  }
  if (this->operand_size && (text.starts_with("ptr") || text.starts_with("PTR")) && (text[3] == ' ' || text[3] == '[')) {
    text = text.substr(3);
    phosg::strip_leading_whitespace(text);
  }
  if (text.size() >= 3 && text[2] == ':') {
    this->segment_reg_num = segment_register_num_for_name(text.substr(0, 2));
    if (this->segment_reg_num != 0xFF) {
      text = text.substr(3);
    }
  }
  if (text.starts_with("[") && text.ends_with("]")) {
    if (!text.ends_with("]")) {
      throw std::invalid_argument("Unterminated memory reference");
    }

    // The expression structure must consist of 1-3 of the following sub-expressions:
    //   - reg (base reg; cannot be negated)
    //   - reg * const OR const * reg (scaled index; const must be 1, 2, 4, or 8; cannot be negated)
    //   - any expr that simplifies to a constant (no reg lookups in the entire subtree)
    // ...arranged into a tree like one of the following:
    //   1. (A + B) - C
    //   2. A + (B - C)
    //   3. (A - B) + C (note that A - (B + C) is NOT allowed because only the constant sub-expression can be negated)
    //   4. A + B
    //   5. A - B
    //   6. A

    this->reg_num = 0xFF;
    this->index_reg_num = 0xFF;
    this->index_scale = 0;
    this->int_value_expr.reset();

    using NodePtr = std::unique_ptr<Expression::Node>;
    NodePtr expr = Expression::Node::parse(text.substr(1, text.size() - 2));
    std::unique_ptr<Expression::Node> int_value_expr;

    std::function<void(NodePtr&, bool)> add_node = [this, &add_node, &int_value_expr](NodePtr& node, bool negated) -> void {
      auto [node_reg_num, node_reg_is_32bit] = reg_num_for_node(*node);
      auto [node_index_reg_num, node_index_scale, node_index_is_32bit] = index_reg_info_for_node(*node);
      if (is_const_expression(*node)) {
        if (int_value_expr) {
          using T = Expression::BinaryOperatorNode::Type;
          int_value_expr = std::make_unique<Expression::BinaryOperatorNode>(
              negated ? T::SUBTRACT : T::ADD, std::move(int_value_expr), std::move(node));
        } else if (negated) {
          int_value_expr = std::make_unique<Expression::UnaryOperatorNode>(
              Expression::UnaryOperatorNode::Type::NEGATIVE, std::move(node));
        } else {
          int_value_expr = std::move(node);
        }

      } else if (node_reg_num != 0xFF) {
        if (negated) {
          throw std::runtime_error("Registers in memory references cannot be negated");
        }
        if (this->address_size == 0) {
          this->address_size = node_reg_is_32bit ? 4 : 2;
        } else if (this->address_size != (node_reg_is_32bit ? 4 : 2)) {
          throw std::runtime_error("Mixed register widths in memory reference");
        }
        if ((this->reg_num != 0xFF) && (this->index_reg_num != 0xFF)) {
          throw std::runtime_error("Too many registers in memory reference");
        } else if (this->reg_num != 0xFF) {
          this->index_reg_num = node_reg_num;
          this->index_scale = 1;
        } else {
          this->reg_num = node_reg_num;
        }

      } else if (node_index_reg_num != 0xFF) {
        if (negated) {
          throw std::runtime_error("Registers in memory references cannot be negated");
        }
        if (this->index_reg_num != 0xFF) {
          throw std::runtime_error("Too many index registers in memory reference");
        }
        if (this->address_size == 0) {
          this->address_size = node_index_is_32bit ? 4 : 2;
        } else if (this->address_size != (node_index_is_32bit ? 4 : 2)) {
          throw std::runtime_error("Mixed register widths in memory reference");
        }
        this->index_reg_num = node_index_reg_num;
        this->index_scale = node_index_scale;

      } else {
        // It must be a binary operator (either + or -) with some non-const expression below it
        auto* base_binary_op = dynamic_cast<Expression::BinaryOperatorNode*>(node.get());
        if (!base_binary_op) {
          throw std::runtime_error("Invalid memory reference expression");
        }
        bool is_subtract = (base_binary_op->type == Expression::BinaryOperatorNode::Type::SUBTRACT);
        if ((base_binary_op->type != Expression::BinaryOperatorNode::Type::ADD) && !is_subtract) {
          throw std::runtime_error("Top-level non-const binary operator must be + or -");
        }
        add_node(base_binary_op->left, negated);
        add_node(base_binary_op->right, is_subtract ? !negated : negated);
      }
    };
    add_node(expr, false);
    this->int_value_expr = std::move(int_value_expr);

    if (this->address_size == 0) {
      // TODO: Technically we could use 16-bit addressing if the disp value can be represented as a 16-bit integer, but
      // this is probably exceedingly rare and not worth the complexity
      this->address_size = 4;
    } else if (this->address_size == 2) {
      // In 16-bit addressing there can't be any index scaling, and only certain register combinations are supported
      if (this->rm_type16() == 0xFF) {
        throw std::runtime_error("Invalid 16-bit address expression");
      }
    }

    this->type = Type::MEMORY_REFERENCE;
    return;

  } else if (this->operand_size) {
    // An operand size is not required on a memory reference, but if an operand size is given, a memory reference must
    // follow it
    throw std::invalid_argument("Size specification not followed by memory reference");
  }

  // Anything else
  try {
    this->int_value_expr = Expression::Node::parse(text);
    this->type = Type::IMMEDIATE;
    return;
  } catch (const std::invalid_argument&) {
    throw std::runtime_error(std::format("Unparseable argument (text: {})", text));
  }
}

std::string X86Emulator::Assembler::Argument::str() const {
  std::string type_str;
  if (this->type & T::INT_REGISTER) {
    type_str += "INT_REGISTER | ";
  }
  if (this->type & T::FLOAT_REGISTER) {
    type_str += "FLOAT_REGISTER | ";
  }
  if (this->type & T::XMM_REGISTER) {
    type_str += "XMM_REGISTER | ";
  }
  if (this->type & T::SEGMENT_REGISTER) {
    type_str += "SEGMENT_REGISTER | ";
  }
  if (this->type & T::IMMEDIATE) {
    type_str += "IMMEDIATE | ";
  }
  if (this->type & T::MEMORY_REFERENCE) {
    type_str += "MEMORY_REFERENCE | ";
  }
  if (this->type & T::RAW) {
    type_str += "RAW | ";
  }
  if (type_str.size() >= 3) {
    type_str.resize(type_str.size() - 3);
  } else {
    type_str = "__MISSING__";
  }
  return std::format("Argument(type={}, operand_size={}, segment_reg_num={}, reg_num={}, index_reg_num={}, index_scale={}, int_value_expr={}, float_value={:g}, raw_data={}, has_code_delta={}, has_assert={})",
      type_str,
      this->operand_size,
      this->segment_reg_num,
      this->reg_num,
      this->index_reg_num,
      this->index_scale,
      this->int_value_expr ? this->int_value_expr->str() : "(missing)",
      this->float_value,
      phosg::format_data_string(this->raw_data),
      this->has_code_delta ? "true" : "false",
      this->has_assert ? "true" : "false");
}

bool X86Emulator::Assembler::Argument::is_reg_ref() const {
  return ((this->type == Type::INT_REGISTER) ||
      (this->type == Type::FLOAT_REGISTER) ||
      (this->type == Type::XMM_REGISTER));
}

uint8_t X86Emulator::Assembler::Argument::rm_type16() const {
  if (this->index_scale > 1) {
    return 0xFF;
  }
  switch (this->reg_num) {
    case 3: // bx
      if (this->index_reg_num == 6) { // si
        return 0;
      } else if (this->index_reg_num == 7) { // di
        return 1;
      } else if (this->index_reg_num == 0xFF) {
        return 7;
      }
      break;
    case 5: // bp
      if (this->index_reg_num == 6) { // si
        return 2;
      } else if (this->index_reg_num == 7) { // di
        return 3;
      } else if (this->index_reg_num == 0xFF) {
        return 6;
      }
      break;
    case 6: // si
      if (this->index_reg_num == 3) { // bx
        return 0;
      } else if (this->index_reg_num == 5) { // bp
        return 2;
      } else if (this->index_reg_num == 0xFF) {
        return 4;
      }
      break;
    case 7: // di
      if (this->index_reg_num == 3) { // bx
        return 1;
      } else if (this->index_reg_num == 5) { // bp
        return 3;
      } else if (this->index_reg_num == 0xFF) {
        return 5;
      }
      break;
    case 0xFF: // Nothing
      if (this->index_reg_num == 0xFF) {
        return 6;
      }
  }
  return 0xFF; // Not valid 16-bit r/m
}

static bool is_prefix_token(const std::string& s) {
  static const std::set<std::string> prefixes{
      "cs", "ds", "es", "fs", "gs", "ss", "lock", "rep", "repe", "repz", "repne", "repnz"};
  return prefixes.count(s);
}

AssembleResult X86Emulator::Assembler::assemble(
    const std::string& text, std::function<std::string(const std::string&)> get_include) {
  std::string effective_text = text;
  phosg::strip_comments_inplace(effective_text);

  std::vector<std::string> lines = phosg::split(effective_text, '\n');

  std::unordered_set<std::string> current_line_labels;
  for (size_t line_index = 0; line_index < lines.size(); line_index++) {
    auto& line = lines[line_index];
    size_t line_num = line_index + 1;

    // Strip comments and whitespace
    size_t comment_pos = std::min<size_t>(std::min<size_t>(line.find("//"), line.find('#')), line.find(';'));
    if (comment_pos != std::string::npos) {
      line = line.substr(0, comment_pos);
    }
    phosg::strip_leading_whitespace(line);
    phosg::strip_trailing_whitespace(line);

    if (line.empty()) {
      continue;
    }
    if (line.ends_with(":")) {
      std::string label_name = line.substr(0, line.size() - 1);
      if (!EmulatorBase::is_valid_label_name(label_name)) {
        throw std::runtime_error(std::format("Invalid label name: {}", label_name));
      }
      current_line_labels.emplace(std::move(label_name));
      continue;
    }

    try {
      auto& si = this->stream.emplace_back();
      si.index = this->stream.size() - 1;
      si.line_num = line_num;
      si.label_names.swap(current_line_labels);
      for (const auto& label_name : si.label_names) {
        if (!this->label_si_indexes.emplace(label_name, this->stream.size() - 1).second) {
          throw std::runtime_error("Duplicate label name: " + label_name);
        }
      }
      size_t space_pos = line.find(' ');
      if (space_pos == std::string::npos) {
        si.op_name = line;
      } else {
        si.op_name = line.substr(0, space_pos);
        line = line.substr(space_pos + 1);
        phosg::strip_leading_whitespace(line);
        if (si.op_name == ".meta") {
          size_t equals_pos = line.find('=');
          if (equals_pos == std::string::npos) {
            this->metadata_keys.emplace(line, "");
          } else {
            this->metadata_keys.emplace(line.substr(0, equals_pos),
                phosg::parse_data_string(line.substr(equals_pos + 1)));
          }
          si.op_name.clear();

        } else if (si.op_name == ".address") {
          si.args.emplace_back(line);
          si.fixed_address = this->resolve_immediate(si.args[0], true);
          si.op_name.clear();

        } else if ((si.op_name == ".include") || (si.op_name == ".binary")) {
          si.args.emplace_back(line, true);

        } else {
          while (is_prefix_token(si.op_name)) {
            si.prefix_names.emplace_back(std::move(si.op_name));
            size_t space_pos = line.find(' ');
            if (space_pos != std::string::npos) {
              si.op_name = line.substr(0, space_pos);
              line = line.substr(space_pos + 1);
              phosg::strip_leading_whitespace(line);
            } else {
              si.op_name = std::move(line);
              break;
            }
          }
          if (!line.empty()) {
            for (const auto& arg : phosg::split_context(line, ',')) {
              si.args.emplace_back(arg);
            }
          }
        }
      }

      if (si.op_name == ".include") {
        si.check_arg_types({T::RAW});
        const std::string& inc_name = si.args[0].raw_data;
        if (!get_include) {
          throw std::runtime_error("Includes are not available");
        }
        std::string contents;
        try {
          si.assembled_data = this->includes_cache.at(inc_name);
        } catch (const std::out_of_range&) {
          try {
            si.assembled_data = get_include(inc_name);
          } catch (const std::exception& e) {
            throw std::runtime_error(std::format("Failed to get include data for {}: {}", inc_name, e.what()));
          }
          this->includes_cache.emplace(inc_name, si.assembled_data);
        }
        si.op_name.clear();

      } else if (si.op_name == ".label") {
        if (si.args.size() != 2) {
          throw std::runtime_error("Incorrect argument count in .label directive");
        }
        const auto& name_arg = si.args[0];
        if ((name_arg.type != Argument::Type::IMMEDIATE) || !name_arg.int_value_expr) {
          throw std::runtime_error("Invalid name in .label directive");
        }
        const auto* lookup_node = dynamic_cast<const Expression::EnvLookupNode*>(name_arg.int_value_expr.get());
        if (!lookup_node) {
          throw std::runtime_error("Invalid name in .label directive");
        }
        if (!EmulatorBase::is_valid_label_name(lookup_node->name)) {
          throw std::runtime_error("Invalid label name: " + lookup_node->name);
        }
        const auto& value_arg = si.args[1];
        if (value_arg.type != Argument::Type::IMMEDIATE) {
          throw std::runtime_error("Missing or invalid address in .label directive");
        }
        this->fixed_labels.emplace(lookup_node->name, this->resolve_immediate(value_arg, true));
        si.op_name.clear();

      } else if (si.op_name == ".assert") {
        if (si.args.size() != 1) {
          throw std::runtime_error("Incorrect argument count in .assert directive");
        }
        auto& arg = si.args[0];
        if ((arg.type != Argument::Type::IMMEDIATE) || !arg.int_value_expr) {
          throw std::runtime_error("Invalid name in .assert directive");
        }
        this->assertions.emplace_back(Assertion{.line_num = si.line_num, .expr = std::move(arg.int_value_expr)});
        si.op_name.clear();
      }

    } catch (const std::exception& e) {
      throw std::runtime_error(std::format("(line {}) parser failed: {}", line_num, e.what()));
    }
  }

  // If there are any labels at the very end, create a blank stream item so they can be referenced
  if (!current_line_labels.empty()) {
    auto& si = this->stream.emplace_back();
    si.index = this->stream.size() - 1;
    si.line_num = lines.size() + 1;
    si.label_names.swap(current_line_labels);
    for (const auto& label_name : si.label_names) {
      if (!this->label_si_indexes.emplace(label_name, this->stream.size() - 1).second) {
        throw std::runtime_error("Duplicate label name: " + label_name);
      }
    }
  }

  // Assemble the stream once without the labels ready, to get a baseline for the assembled code if all branches use
  // the largest opcode sizes
  size_t offset = 0;
  size_t fixed_address = this->start_address;
  size_t offset_since_fixed_address = 0;
  this->is_first_pass = true;
  for (auto& si : this->stream) {
    si.offset = offset;
    if (si.fixed_address < 0) {
      si.address = fixed_address + offset_since_fixed_address;
    } else {
      fixed_address = si.fixed_address;
      offset_since_fixed_address = 0;
      si.address = fixed_address;
    }

    if (!si.op_name.empty()) {
      X86Emulator::Assembler::AssembleFunction fn;
      try {
        fn = this->assemble_functions.at(si.op_name);
      } catch (const std::out_of_range&) {
        throw std::runtime_error(std::format("(line {}) cannot assemble opcode \'{}\'", si.line_num, si.op_name));
      }
      try {
        phosg::StringWriter w;
        this->encode_prefixes(w, si);
        (this->*fn)(w, si);
        si.assembled_data = std::move(w.str());
        if (si.assembled_data.size() == 0) {
          throw std::runtime_error("Assembler produced no output");
        }
      } catch (const std::exception& e) {
        throw std::runtime_error(std::format("(line {}) {}", si.line_num, e.what()));
      }
    }
    offset += si.assembled_data.size();
    offset_since_fixed_address += si.assembled_data.size();
  }

  // Revisit any stream items that have code deltas and may need to change size based on the initial assembly. We do
  // this repeatedly until nothing changes size - this gives the smallest possible result, and cannot enter an infinite
  // loop because an opcode cannot shrink again after expending during this process.
  this->is_first_pass = false;
  bool any_opcode_changed_size = true;
  while (any_opcode_changed_size) {
    offset = 0;
    fixed_address = this->start_address;
    offset_since_fixed_address = 0;
    any_opcode_changed_size = false;
    for (auto& si : this->stream) {
      si.offset = offset;
      if (si.fixed_address < 0) {
        si.address = fixed_address + offset_since_fixed_address;
      } else {
        fixed_address = si.fixed_address;
        offset_since_fixed_address = 0;
        si.address = fixed_address;
      }

      if (si.has_code_delta()) {
        if (si.op_name.empty()) {
          throw std::logic_error("Blank or directive stream item has code delta");
        }
        try {
          auto fn = this->assemble_functions.at(si.op_name);
          phosg::StringWriter w;
          this->encode_prefixes(w, si);
          (this->*fn)(w, si);
          if (w.size() == 0) {
            throw std::runtime_error("Assembler produced no output");
          }
          any_opcode_changed_size |= (w.size() != si.assembled_data.size());
          if (!si.assembled_data.empty() && (w.size() > si.assembled_data.size())) {
            // Allow a jmp opcode to become long, but don't allow it to ever become short again. This prevents
            // pathological cases where two jmps can alternate which is short and which is long forever.
            if (!si.allow_short_jmp) {
              throw std::logic_error("Assembler produced longer output on subsequent pass");
            } else {
              si.allow_short_jmp = false;
            }
          }
          si.assembled_data = std::move(w.str());
        } catch (const std::exception& e) {
          throw std::runtime_error(std::format("(line {}) (second pass) {}", si.line_num, e.what()));
        }
      }
      offset += si.assembled_data.size();
      offset_since_fixed_address += si.assembled_data.size();
    }
  }

  // Evaluate inline assertions
  this->enable_asserts = true;
  for (const auto& si : this->stream) {
    if (si.has_assert()) {
      try {
        auto fn = this->assemble_functions.at(si.op_name);
        phosg::StringWriter w;
        this->encode_prefixes(w, si);
        (this->*fn)(w, si);
        if (w.size() == 0) {
          throw std::runtime_error("Assembler produced no output");
        }
        if (si.assembled_data != w.str()) {
          throw std::runtime_error(std::format("Assembled data {} does not match pass data {}",
              phosg::format_data_string(si.assembled_data), phosg::format_data_string(w.str())));
        }
      } catch (const std::exception& e) {
        throw std::runtime_error(std::format("(line {}) (final pass) {}", si.line_num, e.what()));
      }
    }
  }

  // Evaluate explicit assertions
  std::vector<std::string> assert_failure_messages;
  auto env_lookup = std::bind(&X86Emulator::Assembler::expr_env_lookup, this, std::placeholders::_1, false);
  for (const auto& assertion : this->assertions) {
    try {
      auto ret = assertion.expr->evaluate(env_lookup);
      if (!ret.is_int()) {
        assert_failure_messages.emplace_back(std::format(
            "(line {}) assertion expression {} evaluates to non-integer value {}",
            assertion.line_num, assertion.expr->str(env_lookup), ret.str()));
      }
      if (!ret.as_int()) {
        assert_failure_messages.emplace_back(std::format("(line {}) assertion expression {} evaluates to zero", assertion.line_num, assertion.expr->str(env_lookup)));
      }
    } catch (const std::exception& e) {
      assert_failure_messages.emplace_back(std::format(
          "(line {}) failed to evaluate assertion expression: {}", assertion.line_num, e.what()));
    }
  }
  if (!assert_failure_messages.empty()) {
    throw std::runtime_error("One or more assertions failed:\n" + phosg::join(assert_failure_messages, "\n"));
  }

  // Generate the assembled code
  AssembleResult ret;
  ret.code.reserve(offset);
  for (const auto& si : this->stream) {
    ret.code += si.assembled_data;
  }
  for (const auto& it : this->label_si_indexes) {
    ret.label_offsets.emplace(it.first, this->stream.at(it.second).offset);
    ret.label_addresses.emplace(it.first, this->stream.at(it.second).address);
  }
  for (const auto& it : this->fixed_labels) {
    if (!ret.label_addresses.emplace(it.first, it.second).second) {
      throw std::runtime_error("Duplicate label name (fixed/inline): " + it.first);
    }
  }
  ret.metadata_keys = std::move(this->metadata_keys);
  return ret;
}

std::string X86Emulator::Assembler::StreamItem::str() const {
  std::deque<std::string> lines;
  std::string label_names_str;
  for (const auto& label_name : this->label_names) {
    label_names_str += phosg::format_data_string(label_name);
    label_names_str += ",";
  }
  if (!label_names_str.empty()) {
    label_names_str.pop_back();
  }
  std::string op_name_str = phosg::format_data_string(this->op_name);
  std::string assembled_data_str = phosg::format_data_string(this->assembled_data);
  lines.emplace_back(std::format(
      "StreamItem(offset={}, index={}, line_num={}, op_name={}, assembled_data={}, label_names=[{}])",
      this->offset, this->index, this->line_num, op_name_str, assembled_data_str, label_names_str));
  for (const auto& arg : this->args) {
    lines.emplace_back("  " + arg.str());
  }
  return phosg::join(lines, "\n");
}

[[nodiscard]] bool X86Emulator::Assembler::StreamItem::arg_types_match(
    std::initializer_list<Argument::Type> types) const {
  try {
    this->check_arg_types(types);
    return true;
  } catch (const std::invalid_argument&) {
    return false;
  }
}

void X86Emulator::Assembler::StreamItem::check_arg_types(std::initializer_list<Argument::Type> types) const {
  if (types.size() > this->args.size()) {
    throw std::invalid_argument("Not enough arguments");
  } else if (types.size() < this->args.size()) {
    throw std::invalid_argument("Too many arguments");
  }
  size_t z = 0;
  for (Argument::Type type : types) {
    if (!(this->args[z].type & type)) {
      throw std::invalid_argument(std::format("Incorrect type for argument {}", z));
    }
    z++;
  }
}

void X86Emulator::Assembler::StreamItem::check_arg_operand_sizes(std::initializer_list<uint8_t> sizes) const {
  if (sizes.size() < this->args.size()) {
    throw std::invalid_argument("Not enough arguments");
  } else if (sizes.size() > this->args.size()) {
    throw std::invalid_argument("Too many arguments");
  }
  size_t z = 0;
  for (uint8_t size : sizes) {
    if ((size != 0xFF) && (this->args[z].operand_size != 0) && (this->args[z].operand_size != size)) {
      throw std::invalid_argument(std::format("Incorrect operand size for argument {} (expected {}, received {})",
          z, size, this->args[z].operand_size));
    }
    z++;
  }
}

void X86Emulator::Assembler::StreamItem::check_arg_fixed_registers(std::initializer_list<uint8_t> reg_nums) const {
  if (reg_nums.size() < this->args.size()) {
    throw std::invalid_argument("Not enough arguments");
  } else if (reg_nums.size() > this->args.size()) {
    throw std::invalid_argument("Too many arguments");
  }
  size_t z = 0;
  for (uint8_t reg_num : reg_nums) {
    if (reg_num != 0xFF) {
      if (this->args[z].type != T::INT_REGISTER) {
        throw std::invalid_argument(std::format("Argument {} must be a register", z));
      }
      if (this->args[z].reg_num != reg_num) {
        throw std::invalid_argument(std::format("Incorrect register for argument {}", z));
      }
    }
    z++;
  }
}

void X86Emulator::Assembler::StreamItem::check_arg_is_st(size_t arg_num, uint8_t which) const {
  const auto& arg = this->args[arg_num];
  if ((arg.type != T::FLOAT_REGISTER) || (arg.reg_num != which)) {
    throw std::runtime_error(std::format("Argument {} must be st0", arg_num));
  }
}

uint8_t X86Emulator::Assembler::StreamItem::require_16_or_32(phosg::StringWriter& w, size_t max_args) const {
  uint8_t operand_size = this->resolve_operand_size(w, max_args);
  if ((operand_size != 2) && (operand_size != 4)) {
    throw std::runtime_error("Invalid operand size");
  }
  return operand_size;
}

uint8_t X86Emulator::Assembler::StreamItem::require_arg_16_or_32(size_t arg_index) const {
  uint8_t operand_size = this->args[arg_index].operand_size;
  if ((operand_size != 2) && (operand_size != 4)) {
    throw std::runtime_error("Invalid operand size");
  }
  return operand_size;
}

uint8_t X86Emulator::Assembler::StreamItem::require_arg_32_or_64(size_t arg_index) const {
  uint8_t operand_size = this->args[arg_index].operand_size;
  if ((operand_size != 4) && (operand_size != 8)) {
    throw std::runtime_error("Invalid operand size");
  }
  return operand_size;
}

uint8_t X86Emulator::Assembler::StreamItem::require_arg_16_or_32_or_64(size_t arg_index) const {
  uint8_t operand_size = this->args[arg_index].operand_size;
  if ((operand_size != 2) && (operand_size != 4) && (operand_size != 8)) {
    throw std::runtime_error("Invalid operand size");
  }
  return operand_size;
}

uint8_t X86Emulator::Assembler::StreamItem::resolve_operand_size(
    phosg::StringWriter& w, size_t max_args, uint8_t default_size) const {
  uint8_t operand_size = 0;
  size_t num_args = max_args ? std::min<size_t>(max_args, this->args.size()) : this->args.size();
  for (size_t z = 0; z < num_args; z++) {
    const auto& arg = this->args[z];
    if (arg.operand_size != 0) {
      if (operand_size == 0) {
        operand_size = arg.operand_size;
      } else if (operand_size != arg.operand_size) {
        throw std::runtime_error(std::format("Conflicting operand sizes in argument {} (arg: {}, pre: {})", z, arg.operand_size, operand_size));
      }
    }
  }
  if (operand_size == 0) {
    if (default_size != 0) {
      operand_size = default_size;
    } else {
      throw std::runtime_error("Cannot determine operand size");
    }
  }
  if (operand_size == 2) {
    w.put_u8(0x66);
  }
  return operand_size;
}

uint8_t X86Emulator::Assembler::StreamItem::get_size_mnemonic_suffix(const std::string& base_name) const {
  if (!this->op_name.starts_with(base_name)) {
    throw std::runtime_error("Invalid opcode name");
  }
  if (this->op_name == base_name) {
    return 0;
  }
  if (this->op_name.size() != base_name.size() + 1) {
    throw std::runtime_error("Invalid opcode suffix");
  }
  if (this->op_name[base_name.size()] == 'b') {
    return 1;
  } else if (this->op_name[base_name.size()] == 'w') {
    return 2;
  } else if (this->op_name[base_name.size()] == 'd') {
    return 4;
  } else {
    throw std::runtime_error("Invalid opcode suffix");
  }
}

uint8_t X86Emulator::Assembler::StreamItem::require_size_mnemonic_suffix(
    phosg::StringWriter& w, const std::string& base_name) const {
  if (!this->op_name.starts_with(base_name)) {
    throw std::runtime_error("Invalid opcode name");
  }
  if (this->op_name == base_name) {
    throw std::runtime_error(std::format("{} should not be used directly; use b/w/d suffix to specify size", base_name));
  }
  if (this->op_name.size() != base_name.size() + 1) {
    throw std::runtime_error("Invalid opcode suffix");
  }
  if (this->op_name[base_name.size()] == 'b') {
    return 1;
  } else if (this->op_name[base_name.size()] == 'w') {
    w.put_u8(0x66);
    return 2;
  } else if (this->op_name[base_name.size()] == 'd') {
    return 4;
  } else {
    throw std::runtime_error("Invalid opcode suffix");
  }
}

bool X86Emulator::Assembler::StreamItem::has_code_delta() const {
  for (const auto& arg : this->args) {
    if (arg.has_code_delta) {
      return true;
    }
  }
  return false;
}

bool X86Emulator::Assembler::StreamItem::has_assert() const {
  for (const auto& arg : this->args) {
    if (arg.has_assert) {
      return true;
    }
  }
  return false;
}

void X86Emulator::Assembler::encode_imm(phosg::StringWriter& w, uint64_t value, uint8_t operand_size) const {
  switch (operand_size) {
    case 1:
      w.put_u8(value);
      break;
    case 2:
      w.put_u16l(value);
      break;
    case 4:
      w.put_u32l(value);
      break;
    case 8:
      w.put_u64l(value);
      break;
    default:
      throw std::runtime_error("Invalid operand size");
  }
}

void X86Emulator::Assembler::encode_prefixes(phosg::StringWriter& w, const StreamItem& si) const {
  for (const auto& prefix : si.prefix_names) {
    if (prefix == "cs") {
      w.put_u8(0x2E);
    } else if (prefix == "ds") {
      w.put_u8(0x3E);
    } else if (prefix == "es") {
      w.put_u8(0x26);
    } else if (prefix == "fs") {
      w.put_u8(0x64);
    } else if (prefix == "gs") {
      w.put_u8(0x65);
    } else if (prefix == "ss") {
      w.put_u8(0x36);
    } else if (prefix == "lock") {
      w.put_u8(0xF0);
    } else if (prefix == "repnz" || prefix == "repne") {
      w.put_u8(0xF2);
    } else if (prefix == "rep" || prefix == "repz" || prefix == "repe") {
      w.put_u8(0xF3);
    } else {
      throw std::runtime_error("Invalid repeat opcode");
    }
  }
}

void X86Emulator::Assembler::encode_mem_overrides(phosg::StringWriter& w, const Argument& mem_ref) const {
  switch (mem_ref.segment_reg_num) {
    case 0: // cs
      w.put_u8(0x2E);
      break;
    case 1: // ds
      w.put_u8(0x3E);
      break;
    case 2: // es
      w.put_u8(0x26);
      break;
    case 3: // fs
      w.put_u8(0x64);
      break;
    case 4: // gs
      w.put_u8(0x65);
      break;
    case 5: // ss
      w.put_u8(0x36);
      break;
    case 0xFF:
      break;
    default:
      throw std::logic_error("Invalid segment register number");
  }
  if (mem_ref.address_size == 2) {
    w.put_u8(0x67);
  }
}

void X86Emulator::Assembler::encode_rm(phosg::StringWriter& w, const Argument& mem_ref, const Argument& reg_ref) const {
  if (!reg_ref.is_reg_ref()) {
    throw std::runtime_error("Invalid r/m register field");
  }
  this->encode_rm(w, mem_ref, reg_ref.reg_num);
}

void X86Emulator::Assembler::encode_rm(phosg::StringWriter& w, const Argument& arg, uint8_t op_type) const {
  if (!(arg.type & T::MEM_OR_REG)) {
    throw std::runtime_error("Invalid r/m memory reference field");
  }
  // The r/m byte is like TTNNNBBB, where:
  //   T = type
  //   N = non-reference register or opcode type
  //   B = base register

  uint8_t param = ((op_type << 3) & 0x38);

  // If T == 11, then EA is a register, not memory, with no special cases
  if (arg.is_reg_ref()) {
    w.put_u8(0xC0 | param | (arg.reg_num & 0x07)); // rm

  } else if (arg.type == T::MEMORY_REFERENCE) {
    int64_t disp32 = this->resolve_immediate(arg);

    if (arg.address_size == 2) {
      uint8_t rm_type16 = arg.rm_type16();
      if (rm_type16 > 7) {
        throw std::logic_error("16-bit address was valid during parsing but not during encoding");
      }

      uint8_t disp_type;
      if (disp32 == 0) {
        disp_type = 0x00;
      } else if (can_encode_as_int8(disp32)) {
        disp_type = 0x40;
      } else if (can_encode_as_int16(disp32)) {
        disp_type = 0x80;
      } else {
        throw std::runtime_error("Displacement value is not encodable in 16-bit addressing mode");
      }

      if ((arg.index_scale == 0) && (arg.reg_num == 0xFF)) { // Just [DISP] (always disp16)
        w.put_u8(0x06 | param);
        disp_type = 0x80;
      } else { // [REG] or [REG + DISP]
        // Force a disp8 byte if rm_type16 is 6 (bp) since there's no encoding for just [bp]
        if ((rm_type16 == 6) && (disp_type == 0x00)) {
          disp_type = 0x40;
        }
        w.put_u8(disp_type | param | rm_type16);
      }

      if (disp_type == 0x40) {
        w.put_u8(disp32); // disp8
      } else if (disp_type == 0x80) {
        w.put_u16l(disp32); // disp16
      }

    } else if (arg.address_size == 4) {
      uint8_t disp_type;
      if (disp32 == 0) {
        disp_type = 0x00;
      } else if (can_encode_as_int8(disp32)) {
        disp_type = 0x40;
      } else {
        disp_type = 0x80;
      }

      if ((arg.index_scale == 0) && (arg.reg_num == 0xFF)) {
        // Just [DISP] - always disp32
        w.put_u8(0x05 | param); // rm
        disp_type = 0x80;

      } else if (!arg.index_scale) {
        // [REG] or [REG + DISP]
        if (arg.reg_num == 4) {
          // [esp] or [esp + DISP] - need scaled index byte
          w.put_u8(disp_type | param | 0x04); // rm
          w.put_u8(0x24); // sib (esp, no index reg)
        } else {
          // Force a disp8 byte if reg_num is 5 (ebp) since there's no encoding for just [ebp]
          if (arg.reg_num == 5 && disp_type == 0x00) {
            disp_type = 0x40;
          }
          w.put_u8(disp_type | param | (arg.reg_num & 0x07)); // rm
        }

      } else if ((arg.reg_num == 0xFF) && (arg.index_scale == 1)) {
        // [REG] or [REG + DISP], but with REG as a scale register for some reason - encode it as above
        if (arg.index_reg_num == 4) {
          w.put_u8(disp_type | param | 0x04);
          w.put_u8(0x24);
        } else {
          if (arg.index_reg_num == 5 && disp_type == 0x00) {
            disp_type = 0x40;
          }
          w.put_u8(disp_type | param | (arg.index_reg_num & 0x07)); // rm
        }

      } else {
        // ESP can't be used as an index register, but we can switch it for the base register if scale is 1
        uint8_t base_reg = arg.reg_num;
        uint8_t index_reg = arg.index_reg_num;
        if (index_reg == 4) {
          if ((base_reg != 4) && (arg.index_scale == 1)) {
            uint8_t t = base_reg;
            base_reg = index_reg;
            index_reg = t;
          } else {
            throw std::runtime_error("esp cannot be used as a scaled index register");
          }
        }

        uint8_t scale_type;
        switch (arg.index_scale) {
          case 1:
            scale_type = 0x00;
            break;
          case 2:
            scale_type = 0x40;
            break;
          case 4:
            scale_type = 0x80;
            break;
          case 8:
            scale_type = 0xC0;
            break;
          default:
            throw std::runtime_error("Invalid scale size");
        }

        // Force a disp8 byte if reg_num is 5 (ebp) since there's no encoding for just [ebp]
        if (base_reg == 5 && disp_type == 0x00) {
          disp_type = 0x40;
        }

        if (base_reg == 0xFF) {
          // [DISP + INDEX * SCALE] case (no BASE)
          base_reg = 5;
          disp_type = 0x80;
          w.put_u8(param | 0x04); // rm
        } else {
          w.put_u8(disp_type | param | 0x04); // rm
        }
        w.put_u8(scale_type | ((index_reg << 3) & 0x38) | base_reg); // sib
      }

      if (disp_type == 0x40) {
        w.put_u8(disp32); // disp8
      } else if (disp_type == 0x80) {
        w.put_u32l(disp32); // disp32
      }

    } else {
      throw std::runtime_error("Invalid address size");
    }
  } else {
    throw std::runtime_error("Invalid argument type");
  }
}

void X86Emulator::Assembler::asm_aaa_aas_aad_aam(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if (si.op_name == "aaa") {
    w.put_u8(0x37);
  } else if (si.op_name == "aas") {
    w.put_u8(0x3F);
  } else if (si.op_name == "aam") {
    w.put_u8(0xD4);
    w.put_u8(0x0A);
  } else if (si.op_name == "aad") {
    w.put_u8(0xD5);
    w.put_u8(0x0A);
  } else {
    throw std::logic_error("Invalid opcode name");
  }
}

template <size_t Max>
uint8_t find_mnemonic(const std::array<const char* const, Max>& names, const std::string& name) {
  for (size_t z = 0; z < Max; z++) {
    if (names[z] == name) {
      return z;
    }
  }
  throw std::runtime_error("Unknown opcode");
}

uint8_t condition_code_for_mnemonic(std::string_view mnemonic) {
  if (mnemonic == "o") {
    return 0x00;
  } else if (mnemonic == "no") {
    return 0x01;
  } else if (mnemonic == "b" || mnemonic == "nae" || mnemonic == "c") {
    return 0x02;
  } else if (mnemonic == "nb" || mnemonic == "ae" || mnemonic == "nc") {
    return 0x03;
  } else if (mnemonic == "z" || mnemonic == "e") {
    return 0x04;
  } else if (mnemonic == "nz" || mnemonic == "ne") {
    return 0x05;
  } else if (mnemonic == "be" || mnemonic == "na") {
    return 0x06;
  } else if (mnemonic == "nbe" || mnemonic == "a") {
    return 0x07;
  } else if (mnemonic == "s") {
    return 0x08;
  } else if (mnemonic == "ns") {
    return 0x09;
  } else if (mnemonic == "p" || mnemonic == "pe") {
    return 0x0A;
  } else if (mnemonic == "np" || mnemonic == "po") {
    return 0x0B;
  } else if (mnemonic == "l" || mnemonic == "nge") {
    return 0x0C;
  } else if (mnemonic == "nl" || mnemonic == "ge") {
    return 0x0D;
  } else if (mnemonic == "le" || mnemonic == "ng") {
    return 0x0E;
  } else if (mnemonic == "nle" || mnemonic == "g") {
    return 0x0F;
  } else {
    throw std::runtime_error("Unknown condition code mnemonic");
  }
}

void X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_IREG, T::MEM_OR_IREG_OR_IMM});

  uint8_t subopcode = find_mnemonic(integer_math_opcode_names, si.op_name);
  uint8_t operand_size = si.resolve_operand_size(w);
  if (operand_size > 4) {
    throw std::runtime_error("Invalid operand size");
  }

  if (si.args[1].type == T::IMMEDIATE) {
    int64_t value = this->resolve_immediate(si.args[1]);
    // Use the al/ax/eax encoding if the destination is al/ax/eax, except if it's a 32-bit and and the mask fits in a
    // sign-extended imm8 (since the r/m, imm form is shorter in that case)
    if ((si.args[0].type == T::INT_REGISTER) &&
        (si.args[0].reg_num == 0) &&
        ((operand_size != 4) || (phosg::sign_extend<uint32_t, uint8_t>(value) != static_cast<uint32_t>(value)))) {
      // <op> al/ax/eax, imm
      w.put_u8((subopcode << 3) | ((operand_size > 1) ? 0x05 : 0x04));
      switch (operand_size) {
        case 1:
          w.put_u8(value);
          break;
        case 2:
          w.put_u16l(value);
          break;
        case 4:
          w.put_u32l(value);
          break;
        default:
          throw std::runtime_error("Invalid operand size");
      }
    } else {
      // <op> r/m, imm
      this->encode_mem_overrides(w, si.args[0]);
      bool use_imm8 = can_encode_as_int8(value);
      w.put_u8(0x80 | ((operand_size > 1) ? (use_imm8 ? 3 : 1) : 0));
      this->encode_rm(w, si.args[0], subopcode);
      this->encode_imm(w, value, use_imm8 ? 1 : operand_size);
    }
  } else {
    // <op> r/m, r OR <op> r, r/m
    if (!si.args[1].is_reg_ref()) {
      this->encode_mem_overrides(w, si.args[1]);
      w.put_u8((subopcode << 3) | ((operand_size > 1) ? 0x03 : 0x02));
      this->encode_rm(w, si.args[1], si.args[0]);
    } else {
      this->encode_mem_overrides(w, si.args[0]);
      w.put_u8((subopcode << 3) | ((operand_size > 1) ? 0x01 : 0x00));
      this->encode_rm(w, si.args[0], si.args[1]);
    }
  }
}

void X86Emulator::Assembler::asm_amx_adx(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::IMMEDIATE});
  w.put_u8(si.op_name == "adx" ? 0xD5 : 0xD4);
  w.put_u8(this->resolve_immediate(si.args[0]));
}

void X86Emulator::Assembler::asm_bsf_bsr(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::INT_REGISTER, T::MEM_OR_IREG});
  si.require_16_or_32(w);
  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8(0x0F);
  w.put_u8(0xBC | (si.op_name == "bsr"));
  this->encode_rm(w, si.args[1], si.args[0]);
}

void X86Emulator::Assembler::asm_bswap(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::INT_REGISTER});
  si.require_16_or_32(w);
  w.put_u8(0x0F);
  w.put_u8(0xC8 + si.args[0].reg_num);
}

void X86Emulator::Assembler::asm_bt_bts_btr_btc(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_IREG, T::MEM_OR_IREG_OR_IMM});

  uint8_t subopcode = find_mnemonic(bit_test_opcode_names, si.op_name);

  si.require_16_or_32(w);
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x0F);
  if (si.args[1].type == T::IMMEDIATE) {
    w.put_u8(0xBA);
    this->encode_rm(w, si.args[0], subopcode | 4);
    w.put_u8(this->resolve_immediate(si.args[1]));
  } else {
    w.put_u8(0xA3 | (subopcode << 3));
    this->encode_rm(w, si.args[0], si.args[1]);
  }
}

uint32_t X86Emulator::Assembler::compute_branch_target_from_arg0(const StreamItem& si, size_t long_form_size) const {
  const auto& arg = si.args[0];

  // We assume there will be a code delta on subsequent passes (this will be true for most branches) so we
  // unconditionally set this flag here. Even if it's e.g. `jmp +0x20`, it's harmless to reassemble it on later passes.
  arg.has_code_delta = true;

  // On first pass, we can't know the correct delta, so if the opcode has a long form, pick a far-away address to get
  // the largest opcode size. If it doesn't have a long form, pick a delta of zero so the first pass will succeed; if
  // the target is actually too far away, it will fail (as it should) on the second pass.
  if (this->is_first_pass) {
    if (long_form_size == 4) {
      return si.address ^ 0x80000000;
    } else if (long_form_size == 2) {
      return (si.address & 0x0000FFFF) ^ 0x8000;
    } else if (long_form_size == 0) {
      return si.address;
    } else {
      throw std::logic_error("Invalid jump opcode long form size");
    }
  }

  if (arg.type == T::IMMEDIATE) {
    int64_t from_addr = si.address + si.assembled_data.size();
    int64_t target = this->resolve_immediate(si.args[0]);

    // If there's a unary operator in the expression, then it should be something like +0x40 or -0x1D; treat this as a
    // destination relative to the end of the current opcode
    auto unary_op_node = dynamic_cast<const Expression::UnaryOperatorNode*>(si.args[0].int_value_expr.get());
    if (unary_op_node && ((unary_op_node->type == Expression::UnaryOperatorNode::Type::POSITIVE) || (unary_op_node->type == Expression::UnaryOperatorNode::Type::NEGATIVE))) {
      return from_addr + target;
    } else {
      // Absolute (X without + or -)
      return target;
    }

  } else {
    throw std::logic_error("Static branch delta must come from BRANCH_TARGET or IMMEDIATE argument");
  }
}

int64_t X86Emulator::Assembler::expr_env_lookup(const std::string& name, bool is_label_def) const {
  auto fixed_label_it = this->fixed_labels.find(name);
  auto inline_label_it = this->label_si_indexes.find(name);
  if ((fixed_label_it != this->fixed_labels.end()) && (inline_label_it != this->label_si_indexes.end())) {
    throw std::runtime_error("Label is both global and inline: " + name);
  } else if (fixed_label_it != this->fixed_labels.end()) {
    return fixed_label_it->second;
  } else if (inline_label_it != this->label_si_indexes.end()) {
    if (is_label_def) {
      // TODO: We probably can support this if we do some kind of fancy dependency graph across labels. Building that
      // would probably not be worth the effort and complexity.
      throw std::runtime_error(".label directive can only refer to fixed labels");
    }
    size_t to_index = inline_label_it->second;
    if (to_index >= this->stream.size()) {
      throw std::runtime_error("Branch beyond end of stream");
    }
    return this->stream[to_index].address;
  } else {
    throw std::runtime_error("Label not defined: " + name);
  }
}

int64_t X86Emulator::Assembler::resolve_immediate(const Argument& arg, bool is_label_def) const {
  if (!arg.int_value_expr) {
    if (arg.type & Argument::Type::MEMORY_REFERENCE) {
      return 0;
    } else {
      throw std::logic_error("Cannot resolve missing immediate value");
    }
  }

  auto env_lookup = [this, &arg, is_label_def](const std::string& name) -> int64_t {
    if (!is_label_def) {
      arg.has_code_delta = true;
    }
    return this->expr_env_lookup(name, is_label_def);
  };
  auto function_call = [this, &arg](const std::string& name, const std::vector<Expression::Value>& args) -> Expression::Value {
    // Disable asserts for the first pass, since they often depend on code deltas and can't be properly evaluated yet
    if (!this->enable_asserts && ((name == "assert") || name.starts_with("assert_"))) {
      arg.has_assert = true;
      return args[0];
    }
    return Expression::FunctionDefinition::dispatch_call(name, args);
  };

  auto ret = arg.int_value_expr->evaluate(env_lookup, function_call);
  if (!ret.is_int()) {
    throw std::runtime_error(std::format("Expression value ({}) is not an integer", ret.str()));
  }
  return ret.as_int();
}

void X86Emulator::Assembler::asm_call_jmp(phosg::StringWriter& w, const StreamItem& si) const {
  bool is_call = si.op_name.starts_with("call");
  bool is_16bit = (si.op_name.ends_with('w') || si.op_name.ends_with("16"));

  if (si.arg_types_match({T::IMMEDIATE})) {
    uint32_t target = this->compute_branch_target_from_arg0(si, is_16bit ? 2 : 4);
    uint32_t short_delta = target - (si.address + (is_16bit ? 3 : 2) + si.prefix_names.size());
    uint32_t long_delta = target - (si.address + (is_16bit ? 4 : 5) + si.prefix_names.size());
    if (is_16bit) {
      w.put_u8(0x66);
    }
    if (!is_call && si.allow_short_jmp && (short_delta == phosg::sign_extend<uint32_t, uint8_t>(short_delta))) {
      w.put_u8(0xEB);
      w.put_u8(short_delta);
    } else {
      w.put_u8(0xE8 | (!is_call));
      if (is_16bit) {
        w.put_u16l(long_delta);
      } else {
        w.put_u32l(long_delta);
      }
    }
  } else if (si.arg_types_match({T::MEM_OR_IREG})) {
    this->encode_mem_overrides(w, si.args[0]);
    uint8_t operand_size = si.resolve_operand_size(w, 0, 4);
    if ((operand_size == 1) || (operand_size > 4)) {
      throw std::runtime_error("Invalid operand size for call/jmp");
    }
    if (is_16bit != (operand_size == 2)) {
      throw std::runtime_error("jmpw/callw can be used if any only if the operand is word-sized");
    }
    if (is_16bit) {
      w.put_u8(0x66);
    }
    w.put_u8(0xFF);
    this->encode_rm(w, si.args[0], is_call ? 2 : 4);
  } else {
    throw std::runtime_error("Invalid argument type for call/jmp opcode");
  }
}

void X86Emulator::Assembler::asm_cbw_cwde(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if (si.op_name == "cbw") {
    w.put_u8(0x66);
  }
  w.put_u8(0x98);
}

void X86Emulator::Assembler::asm_cwd_cdq(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if (si.op_name == "cwd") {
    w.put_u8(0x66);
  }
  w.put_u8(0x99);
}

void X86Emulator::Assembler::asm_clc(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xF8);
}

void X86Emulator::Assembler::asm_cld(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xFC);
}
void X86Emulator::Assembler::asm_cli(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xFA);
}

void X86Emulator::Assembler::asm_cmc(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xF5);
}

void X86Emulator::Assembler::asm_cmov_mnemonics(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::INT_REGISTER, T::MEM_OR_IREG});
  uint8_t operand_size = si.resolve_operand_size(w);
  if (operand_size == 1) {
    throw std::runtime_error("cmov cannot be used with byte operands");
  }
  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8(0x0F);
  w.put_u8(0x40 | condition_code_for_mnemonic(si.op_name.substr(4)));
  this->encode_rm(w, si.args[1], si.args[0]);
}

void X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics(phosg::StringWriter& w, const StreamItem& si) const {
  uint8_t operand_size = 0;
  si.check_arg_types({});

  static const std::array<std::pair<const char*, uint8_t>, 7> defs = {
      {{"ins", 0x6C}, {"outs", 0x6E}, {"movs", 0xA4}, {"cmps", 0xA6}, {"stos", 0xAA}, {"lods", 0xAC}, {"scas", 0xAE}}};

  uint8_t base_opcode = 0;
  for (const auto& def : defs) {
    if (si.op_name.starts_with(def.first)) {
      if (operand_size == 0) {
        operand_size = si.require_size_mnemonic_suffix(w, def.first);
      }
      base_opcode = def.second;
      break;
    }
  }
  if (base_opcode == 0) {
    throw std::runtime_error("Invalid string opcode");
  }

  w.put_u8(base_opcode | ((operand_size == 1) ? 0x00 : 0x01));
}

void X86Emulator::Assembler::asm_cmpxchg(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_IREG, T::INT_REGISTER, T::INT_REGISTER});
  if (si.args[1].reg_num != 0) {
    throw std::runtime_error("Second argument must be al/ax/eax");
  }
  uint8_t operand_size = si.resolve_operand_size(w);
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x0F);
  w.put_u8(operand_size == 1 ? 0xB0 : 0xB1);
  this->encode_rm(w, si.args[0], si.args[2]);
}

void X86Emulator::Assembler::asm_cmpxchg8b(phosg::StringWriter& w, const StreamItem& si) const {
  if (si.arg_types_match({T::MEMORY_REFERENCE, T::INT_REGISTER, T::INT_REGISTER})) {
    si.check_arg_operand_sizes({8, 4, 4});
    si.check_arg_fixed_registers({0xFF, 0, 2});
  } else {
    si.check_arg_types({T::MEMORY_REFERENCE});
    si.check_arg_operand_sizes({8});
  }
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x0F);
  w.put_u8(0xC7);
  this->encode_rm(w, si.args[0], 1);
}

void X86Emulator::Assembler::asm_cpuid(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0x0F);
  w.put_u8(0xA2);
}

void X86Emulator::Assembler::asm_crc32(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::INT_REGISTER, T::MEM_OR_IREG});
  si.check_arg_operand_sizes({4, 1});
  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8(0xF2);
  w.put_u8(0x0F);
  w.put_u8(0x38);
  w.put_u8(0xF0);
  this->encode_rm(w, si.args[1], si.args[0]);
}

void X86Emulator::Assembler::asm_cs(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0x2E);
}

void X86Emulator::Assembler::asm_daa(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0x27);
}

void X86Emulator::Assembler::asm_das(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0x2F);
}

void X86Emulator::Assembler::asm_inc_dec(phosg::StringWriter& w, const StreamItem& si) const {
  bool is_dec = (si.op_name == "dec");
  si.check_arg_types({T::MEM_OR_IREG});
  uint8_t operand_size = si.resolve_operand_size(w);
  if (si.args[0].is_reg_ref() && si.args[0].operand_size > 1) {
    w.put_u8((is_dec ? 0x48 : 0x40) | (si.args[0].reg_num & 7));
  } else {
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8((operand_size == 1) ? 0xFE : 0xFF);
    this->encode_rm(w, si.args[0], is_dec ? 1 : 0);
  }
}

void X86Emulator::Assembler::asm_div_idiv(phosg::StringWriter& w, const StreamItem& si) const {
  bool is_idiv = (si.op_name == "idiv");

  uint8_t operand_size;
  if (si.arg_types_match({T::INT_REGISTER, T::INT_REGISTER, T::INT_REGISTER, T::MEM_OR_IREG})) {
    si.check_arg_fixed_registers({0, 4, 0, 0xFF}); // al, ah, ax, r/m8
    si.check_arg_operand_sizes({1, 1, 2, 1});
    operand_size = 1;
  } else if (si.arg_types_match({T::INT_REGISTER, T::INT_REGISTER, T::MEM_OR_IREG})) {
    si.check_arg_fixed_registers({2, 0, 0xFF}); // (e)dx, (e)ax, r/m16/32
    operand_size = si.resolve_operand_size(w);
  } else if (si.arg_types_match({T::MEM_OR_IREG})) {
    operand_size = si.resolve_operand_size(w);
  } else {
    throw std::runtime_error("Invalid arguments");
  }

  this->encode_mem_overrides(w, si.args[si.args.size() - 1]);
  w.put_u8((operand_size == 1) ? 0xF6 : 0xF7);
  this->encode_rm(w, si.args[si.args.size() - 1], is_idiv ? 7 : 6);
}

void X86Emulator::Assembler::asm_ds(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_fixed_registers({});
  w.put_u8(0x3E);
}

void X86Emulator::Assembler::asm_enter(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::IMMEDIATE, T::IMMEDIATE});
  if (si.op_name == "enterw") {
    w.put_u8(0x66);
  }
  w.put_u8(0xC8);
  w.put_u16l(this->resolve_immediate(si.args[0]));
  w.put_u8(this->resolve_immediate(si.args[1]));
}

void X86Emulator::Assembler::asm_es(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_fixed_registers({});
  w.put_u8(0x26);
}

void X86Emulator::Assembler::asm_fs(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_fixed_registers({});
  w.put_u8(0x64);
}

void X86Emulator::Assembler::asm_gs(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_fixed_registers({});
  w.put_u8(0x65);
}

void X86Emulator::Assembler::asm_hlt(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_fixed_registers({});
  w.put_u8(0xF4);
}

void X86Emulator::Assembler::asm_imul_mul(phosg::StringWriter& w, const StreamItem& si) const {
  bool is_imul = (si.op_name == "imul");
  if (is_imul) {
    if (si.arg_types_match({T::INT_REGISTER, T::MEM_OR_IREG})) {
      // 0F AF  imul r16/32, r/m16/32
      si.require_16_or_32(w);
      this->encode_mem_overrides(w, si.args[1]);
      w.put_u8(0x0F);
      w.put_u8(0xAF);
      this->encode_rm(w, si.args[1], si.args[0]);
      return;

    } else if (si.arg_types_match({T::INT_REGISTER, T::MEM_OR_IREG, T::IMMEDIATE})) {
      // 69     imul r16/32, r/m16/32, imm16/32
      // 6B     imul r16/32, r/m16/32, imm8
      uint8_t operand_size = si.resolve_operand_size(w);
      uint64_t value = this->resolve_immediate(si.args[2]);
      bool short_imm = (phosg::sign_extend<uint64_t, uint8_t>(value) == value);
      this->encode_mem_overrides(w, si.args[1]);
      w.put_u8(short_imm ? 0x6B : 0x69);
      this->encode_rm(w, si.args[1], si.args[0]);
      this->encode_imm(w, value, short_imm ? 1 : operand_size);
      return;
    }
  }

  uint8_t operand_size;
  if (si.arg_types_match({T::INT_REGISTER, T::INT_REGISTER, T::MEM_OR_IREG})) {
    if (si.args[1].operand_size == 1) {
      // F6/4   mul ax, al, r/m8
      // F6/5   imul ax, al, r/m8
      si.check_arg_fixed_registers({0, 0, 0xFF});
      si.check_arg_operand_sizes({2, 1, 1});
      operand_size = 1;
    } else {
      // F7/4   mul (e)dx, (e)ax, r/m16/32
      // F7/5   imul (e)dx, (e)ax, r/m16/32
      si.check_arg_fixed_registers({2, 0, 0xFF});
      operand_size = si.resolve_operand_size(w);
    }
  } else {
    // Same as F6/F7 cases but first 2 args are implicit
    si.check_arg_types({T::MEM_OR_IREG});
    operand_size = si.resolve_operand_size(w);
  }

  this->encode_mem_overrides(w, si.args[si.args.size() - 1]);
  w.put_u8((operand_size == 1) ? 0xF6 : 0xF7);
  this->encode_rm(w, si.args[si.args.size() - 1], is_imul ? 5 : 4);
}

void X86Emulator::Assembler::asm_in_out(phosg::StringWriter& w, const StreamItem& si) const {
  static constexpr int64_t unspecified_port = -0x8000000000000000LL;

  bool is_out = (si.op_name == "out");
  int64_t imm_port = unspecified_port;
  uint8_t operand_size;
  if (is_out) {
    if (si.arg_types_match({T::IMMEDIATE, T::INT_REGISTER})) {
      si.check_arg_fixed_registers({0xFF, 0});
      imm_port = this->resolve_immediate(si.args[0]);
    } else {
      si.check_arg_types({T::INT_REGISTER, T::INT_REGISTER});
      si.check_arg_fixed_registers({2, 0});
    }
    operand_size = si.args[1].operand_size;
  } else {
    if (si.arg_types_match({T::INT_REGISTER, T::IMMEDIATE})) {
      si.check_arg_fixed_registers({0, 0xFF});
      imm_port = this->resolve_immediate(si.args[1]);
    } else {
      si.check_arg_types({T::INT_REGISTER, T::INT_REGISTER});
      si.check_arg_fixed_registers({0, 2});
    }
    operand_size = si.args[0].operand_size;
  }
  if ((imm_port != unspecified_port) && (imm_port & 0xFFFFFFFFFFFFFF00ULL)) {
    throw std::runtime_error("Invalid I/O port number");
  }

  if (operand_size == 2) {
    w.put_u8(0x66);
  }
  w.put_u8(0xE4 | ((imm_port >= 0) ? 0x00 : 0x08) | (is_out ? 0x02 : 0x00) | ((operand_size == 1) ? 0x00 : 0x01));
  if (imm_port >= 0) {
    w.put_u8(imm_port);
  }
}

void X86Emulator::Assembler::asm_int(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::IMMEDIATE});
  uint64_t value = this->resolve_immediate(si.args[0]);
  if (value == 3) {
    w.put_u8(0xCC);
  } else {
    w.put_u8(0xCD);
    w.put_u8(value);
  }
}

void X86Emulator::Assembler::asm_into(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xCE);
}

void X86Emulator::Assembler::asm_iret(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xCF);
}

void X86Emulator::Assembler::asm_j_mnemonics(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::IMMEDIATE});

  bool is_16bit = false;
  std::string_view mnemonic = si.op_name;
  mnemonic.remove_prefix(1); // 'j'
  if (mnemonic.ends_with('w')) {
    is_16bit = true;
    mnemonic.remove_suffix(1);
  } else if (mnemonic.ends_with("16")) {
    is_16bit = true;
    mnemonic.remove_suffix(2);
  }
  uint8_t condition_code = condition_code_for_mnemonic(mnemonic);

  uint32_t target = this->compute_branch_target_from_arg0(si, is_16bit ? 2 : 4);
  uint32_t short_delta = target - (si.address + (is_16bit ? 3 : 2) + si.prefix_names.size());
  uint32_t long_delta = target - (si.address + (is_16bit ? 5 : 6) + si.prefix_names.size());
  if (is_16bit) {
    if (target & 0xFFFF0000) {
      throw std::runtime_error("Target too far away for 16-bit jump");
    }
    w.put_u8(0x66);
  }
  if (si.allow_short_jmp && (short_delta == phosg::sign_extend<uint32_t, uint8_t>(short_delta))) {
    w.put_u8(0x70 | condition_code);
    w.put_u8(short_delta);
  } else {
    w.put_u8(0x0F);
    w.put_u8(0x80 | condition_code);
    if (is_16bit) {
      w.put_u16l(long_delta);
    } else {
      w.put_u32l(long_delta);
    }
  }
}

void X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::IMMEDIATE});

  std::string_view base_op_name = si.op_name;
  bool address_size_override = false;
  bool operand_size_override = false;
  if (base_op_name.ends_with('w')) {
    operand_size_override = true;
    base_op_name.remove_suffix(1);
  } else if (base_op_name.ends_with("16")) {
    operand_size_override = true;
    base_op_name.remove_suffix(2);
  }
  if (base_op_name.ends_with("cx")) {
    address_size_override = true;
    base_op_name.remove_suffix(2);
  } else if (base_op_name == "jcxz") {
    address_size_override = true;
  }

  uint32_t target = this->compute_branch_target_from_arg0(si, 0);
  uint32_t delta = target - (si.address + 2 + address_size_override + operand_size_override + si.prefix_names.size());
  if (operand_size_override) {
    delta = phosg::sign_extend<uint32_t, uint16_t>(delta);
  }
  if (delta != phosg::sign_extend<uint32_t, uint8_t>(delta)) {
    throw std::runtime_error("Target too far away for conditional jump opcode");
  }

  if (operand_size_override) {
    w.put_u8(0x66);
  }
  if (address_size_override) {
    w.put_u8(0x67);
  }
  if (base_op_name.starts_with("loopn")) {
    w.put_u8(0xE0);
  } else if ((base_op_name == "loopz") || (base_op_name == "loope")) {
    w.put_u8(0xE1);
  } else if (base_op_name == "loop") {
    w.put_u8(0xE2);
  } else if ((base_op_name == "jecxz") || (base_op_name == "jcxz")) {
    w.put_u8(0xE3);
  } else {
    throw std::runtime_error("Invalid loop opcode");
  }
  w.put_u8(delta);
}

void X86Emulator::Assembler::asm_lahf_sahf(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(si.op_name == "sahf" ? 0x9E : 0x9F);
}

void X86Emulator::Assembler::asm_lea(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::INT_REGISTER, T::MEMORY_REFERENCE});
  if (si.args[1].is_reg_ref()) {
    throw std::runtime_error("Cannot take the address of a register");
  }
  if (si.args[0].operand_size != 4) {
    throw std::runtime_error("Incorrect register size for lea opcode");
  }
  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8(0x8D);
  this->encode_rm(w, si.args[1], si.args[0]);
}

void X86Emulator::Assembler::asm_leave(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if (si.op_name == "leavew") {
    w.put_u8(0x66);
  }
  w.put_u8(0xC9);
}

void X86Emulator::Assembler::asm_mov(phosg::StringWriter& w, const StreamItem& si) const {
  uint8_t operand_size = si.resolve_operand_size(w);
  if (si.arg_types_match({T::INT_REGISTER, T::IMMEDIATE})) {
    // B0+r   mov r8, imm8
    // B8+r   mov r16/32, imm16/32
    w.put_u8(0xB0 | ((operand_size == 1) ? 0x00 : 0x08) | (si.args[0].reg_num & 7));
    this->encode_imm(w, this->resolve_immediate(si.args[1]), operand_size);

  } else if (si.arg_types_match({T::MEMORY_REFERENCE, T::IMMEDIATE})) {
    // C6     mov r/m8, imm16/32
    // C7     mov r/m16/32, imm16/32
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8(0xC6 | ((operand_size == 1) ? 0x00 : 0x01));
    this->encode_rm(w, si.args[0], 0);
    this->encode_imm(w, this->resolve_immediate(si.args[1]), operand_size);

  } else {
    bool dest_is_mem;
    if (si.arg_types_match({T::MEM_OR_IREG, T::INT_REGISTER})) {
      dest_is_mem = true;
    } else if (si.arg_types_match({T::INT_REGISTER, T::MEM_OR_IREG})) {
      dest_is_mem = false;
    } else {
      throw std::runtime_error("Invalid argument types for mov opcode");
    }
    const auto& mem_arg = si.args[dest_is_mem ? 0 : 1];
    const auto& reg_arg = si.args[dest_is_mem ? 1 : 0];

    if (reg_arg.reg_num == 0 && mem_arg.reg_num == 0xFF && mem_arg.index_scale == 0) {
      // A0     mov al, [disp32]
      // A1     mov (e)ax, [disp32]
      // A2     mov [disp32], al
      // A3     mov [disp32], (e)ax
      this->encode_mem_overrides(w, mem_arg);
      w.put_u8(0xA0 | (dest_is_mem ? 0x02 : 0x00) | ((operand_size == 1) ? 0x00 : 0x01));
      this->encode_imm(w, this->resolve_immediate(mem_arg), 4);

    } else {
      // 88     mov r/m8, r8
      // 89     mov r/m16/32, r16/32
      // 8A     mov r8, r/m8
      // 8B     mov r16/32, r/m16/32
      this->encode_mem_overrides(w, mem_arg);
      w.put_u8(0x88 | (dest_is_mem ? 0x00 : 0x02) | ((operand_size == 1) ? 0x00 : 0x01));
      this->encode_rm(w, mem_arg, reg_arg);
    }
  }

  // TODO: mov segment regs, debug regs, control regs
}

void X86Emulator::Assembler::asm_movbe(phosg::StringWriter& w, const StreamItem& si) const {
  bool dest_is_mem;
  if (si.arg_types_match({T::MEMORY_REFERENCE, T::INT_REGISTER})) {
    dest_is_mem = true;
  } else if (si.arg_types_match({T::INT_REGISTER, T::MEMORY_REFERENCE})) {
    dest_is_mem = false;
  } else {
    throw std::runtime_error("Invalid argument types for mov opcode");
  }
  const auto& mem_arg = si.args[dest_is_mem ? 0 : 1];
  const auto& reg_arg = si.args[dest_is_mem ? 1 : 0];

  this->encode_mem_overrides(w, mem_arg);
  uint8_t operand_size = si.resolve_operand_size(w);
  if (operand_size != 2 && operand_size != 4) {
    throw std::runtime_error("Invalid operand size for movbe");
  }
  w.put_u8(0x0F);
  w.put_u8(0x38);
  w.put_u8(0xF0 | (dest_is_mem ? 0x01 : 0x00));
  this->encode_rm(w, mem_arg, reg_arg);
}

void X86Emulator::Assembler::asm_movsx_movzx(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::INT_REGISTER, T::MEM_OR_IREG});

  if ((si.args[0].operand_size == 0) || (si.args[1].operand_size == 0)) {
    throw std::runtime_error("Cannot determine operand size");
  }
  if (si.args[1].operand_size > 2) {
    throw std::runtime_error("Invalid source operand size");
  }
  if (si.args[0].operand_size < std::max<size_t>(si.args[1].operand_size, 2)) {
    throw std::runtime_error("Invalid destination operand size");
  }

  this->encode_mem_overrides(w, si.args[1]);
  if (si.args[0].operand_size == 2) {
    w.put_u8(0x66);
  }
  w.put_u8(0x0F);
  w.put_u8(((si.op_name == "movzx") ? 0xB6 : 0xBE) | ((si.args[1].operand_size == 1) ? 0x00 : 0x01));
  this->encode_rm(w, si.args[1], si.args[0]);
}

void X86Emulator::Assembler::asm_movups_movss_movupd_movsd(phosg::StringWriter& w, const StreamItem& si) const {
  // There is an unfortunate name collision between the XMM opcode movsd and the string opcode movsd; at least we can
  // tell them apart by how many arguments they take
  if (si.args.empty() && (si.op_name == "movsd")) {
    this->asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics(w, si);
    return;
  }

  bool dest_is_mem;
  if (si.arg_types_match({T::MEM_OR_XMMREG, T::XMM_REGISTER})) {
    dest_is_mem = true;
  } else if (si.arg_types_match({T::XMM_REGISTER, T::MEM_OR_XMMREG})) {
    dest_is_mem = false;
  } else {
    throw std::runtime_error("Invalid argument types for xmm mov opcode");
  }
  const auto& mem_arg = si.args[dest_is_mem ? 0 : 1];
  const auto& reg_arg = si.args[dest_is_mem ? 1 : 0];

  uint8_t prefix_byte = 0;
  size_t expected_operand_size = 16;
  if (si.op_name == "movss") {
    expected_operand_size = 4;
    prefix_byte = 0xF3;
  } else if (si.op_name == "movupd") {
    prefix_byte = 0x66;
  } else if (si.op_name == "movsd") {
    expected_operand_size = 8;
    prefix_byte = 0xF2;
  }
  if (!mem_arg.is_reg_ref() && (mem_arg.operand_size != 0) && (mem_arg.operand_size != expected_operand_size)) {
    throw std::runtime_error("Invalid operand size for xmm mov opcode");
  }

  this->encode_mem_overrides(w, mem_arg);
  if (prefix_byte) {
    w.put_u8(prefix_byte);
  }
  w.put_u8(0x0F);
  w.put_u8(0x10 + dest_is_mem);
  this->encode_rm(w, mem_arg, reg_arg);
}

void X86Emulator::Assembler::asm_movd(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_IREG, T::XMM_REGISTER});
  if (si.args[0].operand_size != 0 && si.args[0].operand_size != 4) {
    throw std::runtime_error("Invalid operand size for movd opcode");
  }
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x66);
  w.put_u8(0x0F);
  w.put_u8(0x7E);
  this->encode_rm(w, si.args[0], si.args[1]);
}

void X86Emulator::Assembler::asm_movq(phosg::StringWriter& w, const StreamItem& si) const {
  bool dest_is_mem;
  if (si.arg_types_match({T::MEM_OR_XMMREG, T::XMM_REGISTER})) {
    dest_is_mem = true;
  } else if (si.arg_types_match({T::XMM_REGISTER, T::MEM_OR_XMMREG})) {
    dest_is_mem = false;
  } else {
    throw std::runtime_error("Invalid argument types for xmm mov opcode");
  }
  const auto& mem_arg = si.args[dest_is_mem ? 0 : 1];
  const auto& reg_arg = si.args[dest_is_mem ? 1 : 0];

  if (!mem_arg.is_reg_ref() && (mem_arg.operand_size != 0) && (mem_arg.operand_size != 8)) {
    throw std::runtime_error(std::format("Invalid operand size {} for movq opcode", mem_arg.operand_size));
  }
  this->encode_mem_overrides(w, mem_arg);
  if (dest_is_mem) {
    w.put_u8(0x66);
    w.put_u8(0x0F);
    w.put_u8(0xD6);
  } else {
    w.put_u8(0xF3);
    w.put_u8(0x0F);
    w.put_u8(0x7E);
  }
  this->encode_rm(w, mem_arg, reg_arg);
}

void X86Emulator::Assembler::asm_movdqa_movdqu(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_XMMREG, T::XMM_REGISTER});
  if (si.args[0].operand_size != 0 && si.args[0].operand_size != 16) {
    throw std::runtime_error(std::format("Invalid operand size {} for movdqa/movdqu opcode", si.args[0].operand_size));
  }
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8((si.op_name == "movdqa") ? 0x66 : 0xF3);
  w.put_u8(0x0F);
  w.put_u8(0x7F);
  this->encode_rm(w, si.args[0], si.args[1]);
}

void X86Emulator::Assembler::asm_neg_not(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_IREG});
  uint8_t operand_size = si.resolve_operand_size(w);
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(operand_size == 1 ? 0xF6 : 0xF7);
  this->encode_rm(w, si.args[0], (si.op_name == "not" ? 2 : 3));
}

void X86Emulator::Assembler::asm_nop(phosg::StringWriter& w, const StreamItem& si) const {
  if (si.args.size() == 1) {
    si.check_arg_types({T::MEM_OR_IREG});
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8(0x0F);
    w.put_u8(0x1F);
    this->encode_rm(w, si.args[0], 0);
  } else {
    si.check_arg_types({});
    w.put_u8(0x90);
  }
}

void X86Emulator::Assembler::asm_prefetches(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEMORY_REFERENCE});
  uint8_t op_type = 0;
  if (si.op_name == "prefetcht0") {
    op_type = 1;
  } else if (si.op_name == "prefetcht1") {
    op_type = 2;
  } else if (si.op_name == "prefetcht2") {
    op_type = 3;
  }
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x0F);
  w.put_u8(0x18);
  this->encode_rm(w, si.args[0], op_type);
}

void X86Emulator::Assembler::asm_pop_push(phosg::StringWriter& w, const StreamItem& si) const {
  bool is_push = si.op_name.starts_with("push");
  bool is_16bit = si.op_name.ends_with('w') || si.op_name.ends_with("16");

  if (si.arg_types_match({T::INT_REGISTER})) {
    // 50+r  push r16/32
    // 58+r  pop r16/32
    si.require_16_or_32(w);
    w.put_u8(0x50 | (is_push ? 0x00 : 0x08) | (si.args[0].reg_num & 7));
  } else if (si.arg_types_match({T::MEMORY_REFERENCE})) {
    // FF/6  push r/m16/32
    // 8F/0  pop r/m16/32
    si.require_16_or_32(w);
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8(is_push ? 0xFF : 0x8F);
    this->encode_rm(w, si.args[0], is_push ? 6 : 0);
  } else if (is_push && si.arg_types_match({T::IMMEDIATE})) {
    // 68    push imm16/32
    // 6A    push imm8
    int64_t value = this->resolve_immediate(si.args[0]);
    if (is_16bit) {
      w.put_u8(0x66);
      w.put_u8(0x68);
      this->encode_imm(w, value, 2);
    } else if (phosg::sign_extend<uint32_t, uint8_t>(value) == static_cast<uint32_t>(value)) {
      w.put_u8(0x6A);
      this->encode_imm(w, value, 1);
    } else {
      // TODO: Can we do 66 68 <imm16> here if the value will fit?
      w.put_u8(0x68);
      this->encode_imm(w, value, 4);
    }
  } else if (si.arg_types_match({T::SEGMENT_REGISTER})) {
    if (is_16bit) {
      w.put_u8(0x66);
    }
    switch (si.args[0].reg_num) {
      case 0:
        // 0E    push cs
        if (!is_push) {
          throw std::invalid_argument("pop cs is not a valid opcode");
        }
        w.put_u8(0x0E);
        break;
      case 1:
        // 1E    push ds
        // 1F    pop ds
        w.put_u8(is_push ? 0x1E : 0x1F);
        break;
      case 2:
        // 06    push es
        // 07    pop es
        w.put_u8(is_push ? 0x06 : 0x07);
        break;
      case 3:
        // 0FA0  push fs
        // 0FA1  pop fs
        w.put_u8(0x0F);
        w.put_u8(is_push ? 0xA0 : 0xA1);
        break;
      case 4:
        // 0FA8  push gs
        // 0FA9  pop gs
        w.put_u8(0x0F);
        w.put_u8(is_push ? 0xA8 : 0xA9);
        break;
      case 5:
        // 16    push ss
        // 17    pop ss
        w.put_u8(is_push ? 0x16 : 0x17);
        break;
      default:
        throw std::logic_error("Invalid segment register");
    }
  } else {
    throw std::runtime_error("Invalid arguments to pop opcode");
  }
}

void X86Emulator::Assembler::asm_popaw_popad(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if ((si.op_name == "popaw") || (si.op_name == "popa16")) {
    w.put_u8(0x66);
  }
  w.put_u8(0x61);
}

void X86Emulator::Assembler::asm_popcnt(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::INT_REGISTER, T::MEMORY_REFERENCE});
  si.require_16_or_32(w);
  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8(0xF3);
  w.put_u8(0x0F);
  w.put_u8(0xB8);
  this->encode_rm(w, si.args[1], si.args[0]);
}

void X86Emulator::Assembler::asm_popfw_popfd(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if ((si.op_name == "popfw") || (si.op_name == "popf16")) {
    w.put_u8(0x66);
  }
  w.put_u8(0x9D);
}

void X86Emulator::Assembler::asm_pushaw_pushad(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if ((si.op_name == "pushaw") || (si.op_name == "pusha16")) {
    w.put_u8(0x66);
  }
  w.put_u8(0x60);
}

void X86Emulator::Assembler::asm_pushfw_pushfd(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if ((si.op_name == "pushfw") || (si.op_name == "pushf16")) {
    w.put_u8(0x66);
  }
  w.put_u8(0x9C);
}

void X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar(phosg::StringWriter& w, const StreamItem& si) const {
  uint8_t subopcode = find_mnemonic(bit_shift_opcode_names, si.op_name);

  uint8_t operand_size = si.resolve_operand_size(w, 1);
  if (si.arg_types_match({T::MEM_OR_IREG, T::IMMEDIATE})) {
    this->encode_mem_overrides(w, si.args[0]);
    int64_t value = this->resolve_immediate(si.args[1]);
    w.put_u8(0xC0 | (value == 1 ? 0x10 : 0x00) | ((operand_size == 1) ? 0x00 : 0x01));
    this->encode_rm(w, si.args[0], subopcode);
    if (value != 1) {
      this->encode_imm(w, value, 1);
    }
  } else {
    si.check_arg_types({T::MEM_OR_IREG, T::INT_REGISTER});
    si.check_arg_fixed_registers({0xFF, 1});
    si.check_arg_operand_sizes({0xFF, 1});
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8(0xD2 | (operand_size == 1 ? 0x00 : 0x01));
    this->encode_rm(w, si.args[0], subopcode);
  }
}

void X86Emulator::Assembler::asm_rdtsc(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0x0F);
  w.put_u8(0x31);
}

void X86Emulator::Assembler::asm_ret(phosg::StringWriter& w, const StreamItem& si) const {
  bool is_f = si.op_name.starts_with("retf");
  if (si.op_name.ends_with('w') || si.op_name.ends_with("16")) {
    w.put_u8(0x66);
  }
  if (si.arg_types_match({T::IMMEDIATE})) {
    w.put_u8(0xC2 | (is_f ? 0x08 : 0x00));
    w.put_u16l(this->resolve_immediate(si.args[0]));
  } else {
    si.check_arg_types({});
    w.put_u8(0xC3 | (is_f ? 0x08 : 0x00));
  }
}

void X86Emulator::Assembler::asm_salc_setalc(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xD6);
}

void X86Emulator::Assembler::asm_set_mnemonics(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_IREG});
  if (si.args[0].operand_size > 1) {
    throw std::runtime_error("Invalid operand size for setcc");
  }
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x0F);
  w.put_u8(0x90 | condition_code_for_mnemonic(si.op_name.substr(3)));
  this->encode_rm(w, si.args[0], 0);
}

void X86Emulator::Assembler::asm_shld_shrd(phosg::StringWriter& w, const StreamItem& si) const {
  uint8_t base_opcode = (si.op_name == "shrd") ? 0xAC : 0xA4;
  si.require_16_or_32(w, 2);
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x0F);
  if (si.arg_types_match({T::MEM_OR_IREG, T::INT_REGISTER, T::IMMEDIATE})) {
    w.put_u8(base_opcode);
    this->encode_rm(w, si.args[0], si.args[1]);
    this->encode_imm(w, this->resolve_immediate(si.args[2]), 1);
  } else if (si.arg_types_match({T::MEM_OR_IREG, T::INT_REGISTER, T::INT_REGISTER})) {
    si.check_arg_fixed_registers({0xFF, 0xFF, 1}); // last arg must be cl
    si.check_arg_operand_sizes({0xFF, 0xFF, 1});
    w.put_u8(base_opcode | 0x01);
    this->encode_rm(w, si.args[0], si.args[1]);
  } else {
    throw std::runtime_error("Invalid argument type(s)");
  }
}

void X86Emulator::Assembler::asm_ss(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_fixed_registers({});
  w.put_u8(0x36);
}

void X86Emulator::Assembler::asm_stc(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xF9);
}

void X86Emulator::Assembler::asm_std(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xFD);
}

void X86Emulator::Assembler::asm_sti(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xFB);
}

void X86Emulator::Assembler::asm_test(phosg::StringWriter& w, const StreamItem& si) const {
  uint8_t operand_size = si.resolve_operand_size(w);
  if (si.arg_types_match({T::MEM_OR_IREG, T::INT_REGISTER})) {
    // 84    test r/m8, r8
    // 85    test r/m16/32, r16/32
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8(0x84 | (operand_size == 1 ? 0x00 : 0x01));
    this->encode_rm(w, si.args[0], si.args[1]);
  } else if (si.arg_types_match({T::MEM_OR_IREG, T::IMMEDIATE})) {
    int64_t value = this->resolve_immediate(si.args[1]);
    if (si.args[0].is_reg_ref() && si.args[0].reg_num == 0) {
      // A8    test al, imm8
      // A9    test (e)ax, imm16/32
      w.put_u8(0xA8 | (operand_size == 1 ? 0x00 : 0x01));
      this->encode_imm(w, value, operand_size);
    } else {
      // F6/0  test r/m8, imm8 (also F6/1)
      // F7/0  test r/m16/32, imm16/32 (also F7/1)
      this->encode_mem_overrides(w, si.args[0]);
      w.put_u8(0xF6 | (operand_size == 1 ? 0x00 : 0x01));
      this->encode_rm(w, si.args[0], 0);
      this->encode_imm(w, value, operand_size);
    }
  } else {
    throw std::runtime_error("Invalid arguments to test opcode");
  }
}

void X86Emulator::Assembler::asm_xadd(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_IREG, T::INT_REGISTER});
  uint8_t operand_size = si.resolve_operand_size(w);
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x0F);
  w.put_u8(0xC0 | ((operand_size == 1) ? 0x00 : 0x01));
  this->encode_rm(w, si.args[0], si.args[1]);
}

void X86Emulator::Assembler::asm_xchg(phosg::StringWriter& w, const StreamItem& si) const {
  uint8_t operand_size = si.resolve_operand_size(w);

  bool dest_is_mem;
  if (si.arg_types_match({T::MEM_OR_IREG, T::INT_REGISTER})) {
    dest_is_mem = true;
  } else if (si.arg_types_match({T::INT_REGISTER, T::MEM_OR_IREG})) {
    dest_is_mem = false;
  } else {
    throw std::runtime_error("Invalid argument types for mov opcode");
  }
  const auto& mem_arg = si.args[dest_is_mem ? 0 : 1];
  const auto& reg_arg = si.args[dest_is_mem ? 1 : 0];

  // Don't allow `xchg al, al`, `xchg ax, ax`, or `xchg eax, eax` to be encoded as 90, since 90 isn't actually an alias
  // for `xchg eax, eax`
  if ((operand_size != 1) && mem_arg.is_reg_ref() && (reg_arg.reg_num != 0) && (mem_arg.reg_num == 0)) {
    w.put_u8(0x90 | (reg_arg.reg_num & 7));
  } else if ((operand_size != 1) && mem_arg.is_reg_ref() && (mem_arg.reg_num != 0) && (reg_arg.reg_num == 0)) {
    w.put_u8(0x90 | (mem_arg.reg_num & 7));
  } else {
    this->encode_mem_overrides(w, mem_arg);
    w.put_u8(0x86 | ((operand_size == 1) ? 0x00 : 0x01));
    this->encode_rm(w, mem_arg, reg_arg);
  }
}

void X86Emulator::Assembler::asm_fxsave_fxrstor(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEMORY_REFERENCE});
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0x0F);
  w.put_u8(0xAE);
  this->encode_rm(w, si.args[0], (si.op_name == "fxrstor") ? 1 : 0);
}

void X86Emulator::Assembler::asm_fsave_fnsave_frstor(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEMORY_REFERENCE});
  this->encode_mem_overrides(w, si.args[0]);
  if (si.op_name == "fsave") {
    w.put_u8(0x9B);
  }
  w.put_u8(0xDD);
  this->encode_rm(w, si.args[0], (si.op_name == "frstor") ? 4 : 6);
}

void X86Emulator::Assembler::asm_fstenv_fnstenv_fldenv(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEMORY_REFERENCE});
  this->encode_mem_overrides(w, si.args[0]);
  if (si.op_name == "fstenv") {
    w.put_u8(0x9B);
  }
  w.put_u8(0xD9);
  this->encode_rm(w, si.args[0], (si.op_name == "fldenv") ? 4 : 6);
}

void X86Emulator::Assembler::asm_fstcw_fnstcw_fldcw(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEMORY_REFERENCE});
  this->encode_mem_overrides(w, si.args[0]);
  if (si.op_name == "fstcw") {
    w.put_u8(0x9B);
  }
  w.put_u8(0xD9);
  this->encode_rm(w, si.args[0], (si.op_name == "fldcw") ? 5 : 7);
}

void X86Emulator::Assembler::asm_fstsw_fnstsw(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_IREG});
  if ((si.args[0].type == T::INT_REGISTER) && (si.args[0].reg_num != 0 || si.args[0].operand_size != 2)) {
    throw std::runtime_error("Floating status word may only be stored to ax or memory");
  }
  this->encode_mem_overrides(w, si.args[0]);
  if (si.op_name == "fstsw") {
    w.put_u8(0x9B);
  }
  if (si.arg_types_match({T::MEMORY_REFERENCE})) {
    w.put_u8(0xDD);
    this->encode_rm(w, si.args[0], 7);
  } else {
    w.put_u8(0xDF);
    this->encode_rm(w, si.args[0], 4);
  }
}

void X86Emulator::Assembler::asm_fwait(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0x9B);
}

void X86Emulator::Assembler::asm_fclex_fnclex(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if (si.op_name == "fclex") {
    w.put_u8(0x9B);
  }
  w.put_u8(0xDB);
  w.put_u8(0xE2);
}

void X86Emulator::Assembler::asm_finit_fninit(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  if (si.op_name == "finit") {
    w.put_u8(0x9B);
  }
  w.put_u8(0xDB);
  w.put_u8(0xE3);
}

void X86Emulator::Assembler::asm_fadd(phosg::StringWriter& w, const StreamItem& si) const {
  if (si.arg_types_match({T::FLOAT_REGISTER, T::MEMORY_REFERENCE})) {
    if (si.args[0].reg_num != 0) {
      throw std::runtime_error("The memory form of fadd can only write to st0");
    }
    this->encode_mem_overrides(w, si.args[1]);
    if (si.args[1].operand_size == 4) {
      w.put_u8(0xD8);
    } else if (si.args[1].operand_size == 8) {
      w.put_u8(0xDC);
    } else {
      throw std::runtime_error(std::format("Invalid memory reference operand size {}", si.args[1].operand_size));
    }
    this->encode_rm(w, si.args[1], 0);

  } else if (si.arg_types_match({T::FLOAT_REGISTER, T::FLOAT_REGISTER})) {
    if ((si.args[0].reg_num != 0) && (si.args[1].reg_num != 0)) {
      throw std::runtime_error("At least one of the st registers must be st0");
    }
    if (si.args[0].reg_num == 0) {
      this->encode_mem_overrides(w, si.args[1]);
      w.put_u8(0xD8);
      this->encode_rm(w, si.args[1], 0);
    } else {
      this->encode_mem_overrides(w, si.args[0]);
      w.put_u8(0xDC);
      this->encode_rm(w, si.args[0], 0);
    }

  } else {
    throw std::runtime_error("Invalid arguments to fadd");
  }
}

void X86Emulator::Assembler::asm_faddp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(1, 0);
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0xDE);
  this->encode_rm(w, si.args[0], 0);
}

void X86Emulator::Assembler::asm_fmul(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::MEM_OR_FREG});
  if (si.args[0].reg_num != 0) {
    si.check_arg_is_st(1, 0);
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8(0xDC);
    this->encode_rm(w, si.args[0], 1);
  } else {
    si.check_arg_is_st(0, 0);
    uint8_t operand_size = si.require_arg_32_or_64(1);
    this->encode_mem_overrides(w, si.args[1]);
    if (si.args[1].type == T::FLOAT_REGISTER || operand_size == 4) {
      w.put_u8(0xD8);
    } else {
      w.put_u8(0xDC);
    }
    this->encode_rm(w, si.args[1], 1);
  }
}

void X86Emulator::Assembler::asm_fmulp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(1, 0);
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0xDE);
  this->encode_rm(w, si.args[0], 1);
}

void X86Emulator::Assembler::asm_fcom_fcomp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::MEM_OR_FREG});
  si.check_arg_is_st(0, 0);
  uint8_t operand_size = si.require_arg_32_or_64(1);
  this->encode_mem_overrides(w, si.args[1]);
  if (si.args[1].type == T::FLOAT_REGISTER || operand_size == 4) {
    w.put_u8(0xD8);
  } else {
    w.put_u8(0xDC);
  }
  this->encode_rm(w, si.args[1], (si.op_name == "fcomp") ? 3 : 2);
}

void X86Emulator::Assembler::asm_fcomi_fcomip(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8((si.op_name == "fcomip") ? 0xDF : 0xDB);
  this->encode_rm(w, si.args[1], 6);
}

void X86Emulator::Assembler::asm_fcompp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  if (si.args[1].reg_num != 1) {
    throw std::runtime_error("Second argument must be st1");
  }
  w.put_u8(0xDE);
  w.put_u8(0xD9);
}

void X86Emulator::Assembler::asm_fsub_fsubr(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::MEM_OR_FREG});
  bool is_r = (si.op_name == "fsubr");
  if (si.args[0].reg_num != 0) {
    si.check_arg_is_st(1, 0);
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8(0xDC);
    // Note: Not a typo! Apparently 4/5 are actually switched in this case
    this->encode_rm(w, si.args[0], is_r ? 4 : 5);
  } else {
    si.check_arg_is_st(0, 0);
    uint8_t operand_size = si.require_arg_32_or_64(1);
    this->encode_mem_overrides(w, si.args[1]);
    if (si.args[1].type == T::FLOAT_REGISTER || operand_size == 4) {
      w.put_u8(0xD8);
    } else {
      w.put_u8(0xDC);
    }
    this->encode_rm(w, si.args[1], is_r ? 5 : 4);
  }
}

void X86Emulator::Assembler::asm_fsubp_fsubrp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(1, 0);
  this->encode_mem_overrides(w, si.args[0]);
  bool is_r = (si.op_name == "fsubrp");
  w.put_u8(0xDE);
  this->encode_rm(w, si.args[0], is_r ? 4 : 5);
}

void X86Emulator::Assembler::asm_fdiv_fdivr(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::MEM_OR_FREG});
  bool is_r = (si.op_name == "fdivr");
  if (si.args[0].reg_num != 0) {
    si.check_arg_is_st(1, 0);
    this->encode_mem_overrides(w, si.args[0]);
    w.put_u8(0xDC);
    // Note: Not a typo! Apparently 6/7 are actually switched in this case
    this->encode_rm(w, si.args[0], is_r ? 6 : 7);
  } else {
    si.check_arg_is_st(0, 0);
    uint8_t operand_size = si.require_arg_32_or_64(1);
    this->encode_mem_overrides(w, si.args[1]);
    if (si.args[1].type == T::FLOAT_REGISTER || operand_size == 4) {
      w.put_u8(0xD8);
    } else {
      w.put_u8(0xDC);
    }
    this->encode_rm(w, si.args[1], is_r ? 7 : 6);
  }
}

void X86Emulator::Assembler::asm_fdivp_fdivrp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(1, 0);
  this->encode_mem_overrides(w, si.args[0]);
  bool is_r = (si.op_name == "fdivrp");
  w.put_u8(0xDE);
  this->encode_rm(w, si.args[0], is_r ? 6 : 7);
}

void X86Emulator::Assembler::asm_fld(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::MEM_OR_FREG});
  si.check_arg_is_st(0, 0);
  this->encode_mem_overrides(w, si.args[1]);
  if (si.args[1].type == T::FLOAT_REGISTER || si.args[1].operand_size == 4) {
    w.put_u8(0xD9);
    this->encode_rm(w, si.args[1], 0);
  } else if (si.args[1].operand_size == 10) {
    w.put_u8(0xDB);
    this->encode_rm(w, si.args[1], 5);
  } else if (si.args[1].operand_size == 8) {
    w.put_u8(0xDD);
    this->encode_rm(w, si.args[1], 0);
  } else {
    throw std::runtime_error("Invalid or unknown operand size");
  }
}

void X86Emulator::Assembler::asm_fld1(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xE8);
}

void X86Emulator::Assembler::asm_fldl2t(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xE9);
}

void X86Emulator::Assembler::asm_fldl2e(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xEA);
}

void X86Emulator::Assembler::asm_fldpi(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xEB);
}

void X86Emulator::Assembler::asm_fldlg2(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xEC);
}

void X86Emulator::Assembler::asm_fldln2(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xED);
}

void X86Emulator::Assembler::asm_fldz(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xEE);
}

void X86Emulator::Assembler::asm_fxch(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  this->encode_rm(w, si.args[1], 1);
}

void X86Emulator::Assembler::asm_fxch7(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xDF);
  this->encode_rm(w, si.args[1], 1);
}

void X86Emulator::Assembler::asm_fst_fstp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEM_OR_FREG, T::FLOAT_REGISTER});
  si.check_arg_is_st(1, 0);
  bool is_p = (si.op_name == "fstp");
  if (si.args[0].type == T::FLOAT_REGISTER) {
    w.put_u8(0xDD);
    this->encode_rm(w, si.args[0], is_p ? 3 : 2);
  } else {
    this->encode_mem_overrides(w, si.args[0]);
    if (si.args[0].operand_size == 10) {
      if (!is_p) {
        throw std::runtime_error("long double values can only be written with the fstp opcode, not fst");
      }
      w.put_u8(0xDB);
      this->encode_rm(w, si.args[0], 7);
    } else {
      if (si.args[0].operand_size == 4) {
        w.put_u8(0xD9);
      } else if (si.args[0].operand_size == 8) {
        w.put_u8(0xDD);
      } else {
        throw std::runtime_error("Invalid or unknown operand size");
      }
      this->encode_rm(w, si.args[0], is_p ? 3 : 2);
    }
  }
}

void X86Emulator::Assembler::asm_fnop(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xD9);
  w.put_u8(0xD0);
}

void X86Emulator::Assembler::asm_fchs(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xE0);
}

void X86Emulator::Assembler::asm_fabs(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xE1);
}

void X86Emulator::Assembler::asm_ftst(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xE4);
}

void X86Emulator::Assembler::asm_fxam(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xE5);
}

void X86Emulator::Assembler::asm_f2xm1(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xF0);
}

void X86Emulator::Assembler::asm_fyl2x(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 1);
  si.check_arg_is_st(1, 0);
  w.put_u8(0xD9);
  w.put_u8(0xF1);
}

void X86Emulator::Assembler::asm_fptan(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xF2);
}

void X86Emulator::Assembler::asm_fpatan(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 1);
  si.check_arg_is_st(1, 0);
  w.put_u8(0xD9);
  w.put_u8(0xF3);
}

void X86Emulator::Assembler::asm_fxtract(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xF4);
}

void X86Emulator::Assembler::asm_fprem1(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  si.check_arg_is_st(1, 1);
  w.put_u8(0xD9);
  w.put_u8(0xF5);
}

void X86Emulator::Assembler::asm_fdecstp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xD9);
  w.put_u8(0xF6);
}

void X86Emulator::Assembler::asm_fincstp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xD9);
  w.put_u8(0xF7);
}

void X86Emulator::Assembler::asm_fprem(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  si.check_arg_is_st(1, 1);
  w.put_u8(0xD9);
  w.put_u8(0xF8);
}

void X86Emulator::Assembler::asm_fyl2xp1(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 1);
  si.check_arg_is_st(1, 0);
  w.put_u8(0xD9);
  w.put_u8(0xF9);
}

void X86Emulator::Assembler::asm_fsqrt(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xFA);
}

void X86Emulator::Assembler::asm_fsincos(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xFB);
}

void X86Emulator::Assembler::asm_frndint(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xFC);
}

void X86Emulator::Assembler::asm_fscale(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  si.check_arg_is_st(1, 1);
  w.put_u8(0xD9);
  w.put_u8(0xFD);
}

void X86Emulator::Assembler::asm_fsin(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xFE);
}

void X86Emulator::Assembler::asm_fcos(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  w.put_u8(0xD9);
  w.put_u8(0xFF);
}

void X86Emulator::Assembler::asm_fcmov_mnemonics(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  bool is_n = si.op_name.starts_with("fcmovn");
  std::string mnemonic = si.op_name.substr(is_n ? 6 : 5);
  static const std::unordered_map<std::string, uint8_t> mnemonic_to_type({{"b", 0}, {"e", 1}, {"be", 2}, {"u", 3}});
  uint8_t type;
  try {
    type = mnemonic_to_type.at(mnemonic);
  } catch (const std::out_of_range&) {
    throw std::runtime_error("Invalid fcmov mnemonic");
  }
  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8(is_n ? 0xDB : 0xDA);
  this->encode_rm(w, si.args[1], type);
}

void X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::MEMORY_REFERENCE});
  si.check_arg_is_st(0, 0);
  uint8_t operand_size = si.require_arg_16_or_32(1);

  static const std::unordered_map<std::string, uint8_t> op_to_type{
      {"fiadd", 0},
      {"fimul", 1},
      {"ficom", 2},
      {"ficomp", 3},
      {"fisub", 4},
      {"fisubr", 5},
      {"fidiv", 6},
      {"fidivr", 7}};
  uint8_t type;
  try {
    type = op_to_type.at(si.op_name);
  } catch (const std::out_of_range&) {
    throw std::logic_error("Invalid opcode name");
  }

  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8((operand_size == 2) ? 0xDE : 0xDA);
  this->encode_rm(w, si.args[1], type);
}

void X86Emulator::Assembler::asm_fucompp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  si.check_arg_is_st(1, 1);
  w.put_u8(0xDA);
  w.put_u8(0xE9);
}

void X86Emulator::Assembler::asm_fild(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::MEMORY_REFERENCE});
  si.check_arg_is_st(0, 0);
  uint8_t operand_size = si.require_arg_16_or_32_or_64(1);
  this->encode_mem_overrides(w, si.args[1]);
  if (operand_size == 2) {
    w.put_u8(0xDF);
    this->encode_rm(w, si.args[1], 0);
  } else if (operand_size == 4) {
    w.put_u8(0xDB);
    this->encode_rm(w, si.args[1], 0);
  } else if (operand_size == 8) {
    w.put_u8(0xDF);
    this->encode_rm(w, si.args[1], 5);
  } else {
    throw std::logic_error("Invalid operand size");
  }
}

void X86Emulator::Assembler::asm_fist_fistp_fisttp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEMORY_REFERENCE, T::FLOAT_REGISTER});
  si.check_arg_is_st(1, 0);

  this->encode_mem_overrides(w, si.args[0]);
  if (si.op_name.ends_with("ttp")) {
    uint8_t operand_size = si.require_arg_16_or_32_or_64(0);
    if (operand_size == 2) {
      w.put_u8(0xDF);
    } else if (operand_size == 4) {
      w.put_u8(0xDB);
    } else if (operand_size == 8) {
      w.put_u8(0xDD);
    } else {
      throw std::logic_error("Invalid operand size");
    }
    this->encode_rm(w, si.args[0], 1);

  } else if (si.op_name.ends_with("p")) {
    uint8_t operand_size = si.require_arg_16_or_32_or_64(0);
    if (operand_size == 2) {
      w.put_u8(0xDF);
      this->encode_rm(w, si.args[0], 3);
    } else if (operand_size == 4) {
      w.put_u8(0xDB);
      this->encode_rm(w, si.args[0], 3);
    } else if (operand_size == 8) {
      w.put_u8(0xDF);
      this->encode_rm(w, si.args[0], 7);
    } else {
      throw std::logic_error("Invalid operand size");
    }

  } else {
    uint8_t operand_size = si.require_arg_16_or_32(0);
    if (operand_size == 2) {
      w.put_u8(0xDF);
    } else if (operand_size == 4) {
      w.put_u8(0xDB);
    } else {
      throw std::logic_error("Invalid operand size");
    }
    this->encode_rm(w, si.args[0], 2);
  }
}

void X86Emulator::Assembler::asm_fneni(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xDB);
  w.put_u8(0xE0);
}

void X86Emulator::Assembler::asm_fndisi(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xDB);
  w.put_u8(0xE1);
}

void X86Emulator::Assembler::asm_fnsetpm(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xDB);
  w.put_u8(0xE4);
}

void X86Emulator::Assembler::asm_frstpm(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({});
  w.put_u8(0xDB);
  w.put_u8(0xE5);
}

void X86Emulator::Assembler::asm_ffree_ffreep(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER});
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(si.op_name.ends_with("p") ? 0xDF : 0xDD);
  this->encode_rm(w, si.args[0], 0);
}

void X86Emulator::Assembler::asm_fucom_fucomi_fucomp_fucomip(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::FLOAT_REGISTER});
  si.check_arg_is_st(0, 0);
  this->encode_mem_overrides(w, si.args[0]);
  bool is_p = si.op_name.ends_with("p");
  bool is_i = si.op_name.ends_with("i") || si.op_name.ends_with("ip");
  w.put_u8(is_i ? (is_p ? 0xDF : 0xDB) : 0xDD);
  this->encode_rm(w, si.args[1], (is_i || is_p) ? 5 : 4);
}

void X86Emulator::Assembler::asm_fbld(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::FLOAT_REGISTER, T::MEMORY_REFERENCE});
  si.check_arg_is_st(0, 0);
  if ((si.args[1].operand_size != 0) && (si.args[1].operand_size != 10)) {
    throw std::runtime_error("Invalid operand size");
  }
  this->encode_mem_overrides(w, si.args[1]);
  w.put_u8(0xDF);
  this->encode_rm(w, si.args[1], 4);
}

void X86Emulator::Assembler::asm_fbstp(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::MEMORY_REFERENCE, T::FLOAT_REGISTER});
  si.check_arg_is_st(1, 0);
  if ((si.args[0].operand_size != 0) && (si.args[0].operand_size != 10)) {
    throw std::runtime_error("Invalid operand size");
  }
  this->encode_mem_overrides(w, si.args[0]);
  w.put_u8(0xDF);
  this->encode_rm(w, si.args[0], 6);
}

void X86Emulator::Assembler::asm_dir_byte(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::IMMEDIATE});
  w.put_u8(this->resolve_immediate(si.args[0]));
}

void X86Emulator::Assembler::asm_dir_data(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::IMMEDIATE});
  w.put_u32l(this->resolve_immediate(si.args[0]));
}

void X86Emulator::Assembler::asm_dir_zero(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::IMMEDIATE});
  w.extend_by(this->resolve_immediate(si.args[0]));
}

void X86Emulator::Assembler::asm_dir_binary(phosg::StringWriter& w, const StreamItem& si) const {
  si.check_arg_types({T::RAW});
  w.write(phosg::parse_data_string(si.args[0].raw_data));
}

const std::unordered_map<std::string, X86Emulator::Assembler::AssembleFunction> X86Emulator::Assembler::assemble_functions = {
    {"aaa", &X86Emulator::Assembler::asm_aaa_aas_aad_aam},
    {"aad", &X86Emulator::Assembler::asm_aaa_aas_aad_aam},
    {"aam", &X86Emulator::Assembler::asm_aaa_aas_aad_aam},
    {"aas", &X86Emulator::Assembler::asm_aaa_aas_aad_aam},
    {"adc", &X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp},
    {"add", &X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp},
    {"adx", &X86Emulator::Assembler::asm_amx_adx},
    {"amx", &X86Emulator::Assembler::asm_amx_adx},
    {"and", &X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp},
    {"bsf", &X86Emulator::Assembler::asm_bsf_bsr},
    {"bsr", &X86Emulator::Assembler::asm_bsf_bsr},
    {"bswap", &X86Emulator::Assembler::asm_bswap},
    {"bt", &X86Emulator::Assembler::asm_bt_bts_btr_btc},
    {"btc", &X86Emulator::Assembler::asm_bt_bts_btr_btc},
    {"btr", &X86Emulator::Assembler::asm_bt_bts_btr_btc},
    {"bts", &X86Emulator::Assembler::asm_bt_bts_btr_btc},
    {"call", &X86Emulator::Assembler::asm_call_jmp},
    {"callw", &X86Emulator::Assembler::asm_call_jmp},
    {"call16", &X86Emulator::Assembler::asm_call_jmp},
    {"cbw", &X86Emulator::Assembler::asm_cbw_cwde},
    {"cdq", &X86Emulator::Assembler::asm_cwd_cdq},
    {"clc", &X86Emulator::Assembler::asm_clc},
    {"cld", &X86Emulator::Assembler::asm_cld},
    {"cli", &X86Emulator::Assembler::asm_cli},
    {"cmc", &X86Emulator::Assembler::asm_cmc},
    {"cmova", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovae", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovb", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovbe", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovc", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmove", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovg", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovge", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovl", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovle", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovna", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnae", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnb", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnbe", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnc", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovne", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovng", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnge", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnl", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnle", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovno", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnp", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovns", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovnz", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovo", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovp", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovpe", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovpo", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovs", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmovz", &X86Emulator::Assembler::asm_cmov_mnemonics},
    {"cmp", &X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp},
    {"cmps", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"cmpsb", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"cmpsd", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"cmpsw", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"cmpxchg", &X86Emulator::Assembler::asm_cmpxchg},
    {"cmpxchg8b", &X86Emulator::Assembler::asm_cmpxchg8b},
    {"cpuid", &X86Emulator::Assembler::asm_cpuid},
    {"crc32", &X86Emulator::Assembler::asm_crc32},
    {"cs", &X86Emulator::Assembler::asm_cs},
    {"cwd", &X86Emulator::Assembler::asm_cwd_cdq},
    {"cwde", &X86Emulator::Assembler::asm_cbw_cwde},
    {"daa", &X86Emulator::Assembler::asm_daa},
    {"das", &X86Emulator::Assembler::asm_das},
    {"dec", &X86Emulator::Assembler::asm_inc_dec},
    {"div", &X86Emulator::Assembler::asm_div_idiv},
    {"ds", &X86Emulator::Assembler::asm_ds},
    {"enter", &X86Emulator::Assembler::asm_enter},
    {"enterw", &X86Emulator::Assembler::asm_enter},
    {"es", &X86Emulator::Assembler::asm_es},
    {"f2xm1", &X86Emulator::Assembler::asm_f2xm1},
    {"fabs", &X86Emulator::Assembler::asm_fabs},
    {"fadd", &X86Emulator::Assembler::asm_fadd},
    {"faddp", &X86Emulator::Assembler::asm_faddp},
    {"fbld", &X86Emulator::Assembler::asm_fbld},
    {"fbstp", &X86Emulator::Assembler::asm_fbstp},
    {"fchs", &X86Emulator::Assembler::asm_fchs},
    {"fclex", &X86Emulator::Assembler::asm_fclex_fnclex},
    {"fcmovb", &X86Emulator::Assembler::asm_fcmov_mnemonics},
    {"fcmovbe", &X86Emulator::Assembler::asm_fcmov_mnemonics},
    {"fcmove", &X86Emulator::Assembler::asm_fcmov_mnemonics},
    {"fcmovnb", &X86Emulator::Assembler::asm_fcmov_mnemonics},
    {"fcmovnbe", &X86Emulator::Assembler::asm_fcmov_mnemonics},
    {"fcmovne", &X86Emulator::Assembler::asm_fcmov_mnemonics},
    {"fcmovnu", &X86Emulator::Assembler::asm_fcmov_mnemonics},
    {"fcmovu", &X86Emulator::Assembler::asm_fcmov_mnemonics},
    {"fcom", &X86Emulator::Assembler::asm_fcom_fcomp},
    {"fcomi", &X86Emulator::Assembler::asm_fcomi_fcomip},
    {"fcomip", &X86Emulator::Assembler::asm_fcomi_fcomip},
    {"fcomp", &X86Emulator::Assembler::asm_fcom_fcomp},
    {"fcompp", &X86Emulator::Assembler::asm_fcompp},
    {"fcos", &X86Emulator::Assembler::asm_fcos},
    {"fdecstp", &X86Emulator::Assembler::asm_fdecstp},
    {"fdiv", &X86Emulator::Assembler::asm_fdiv_fdivr},
    {"fdivp", &X86Emulator::Assembler::asm_fdivp_fdivrp},
    {"fdivr", &X86Emulator::Assembler::asm_fdiv_fdivr},
    {"fdivrp", &X86Emulator::Assembler::asm_fdivp_fdivrp},
    {"ffree", &X86Emulator::Assembler::asm_ffree_ffreep},
    {"ffreep", &X86Emulator::Assembler::asm_ffree_ffreep},
    {"fiadd", &X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr},
    {"ficom", &X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr},
    {"ficomp", &X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr},
    {"fidiv", &X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr},
    {"fidivr", &X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr},
    {"fild", &X86Emulator::Assembler::asm_fild},
    {"fimul", &X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr},
    {"fincstp", &X86Emulator::Assembler::asm_fincstp},
    {"finit", &X86Emulator::Assembler::asm_finit_fninit},
    {"fist", &X86Emulator::Assembler::asm_fist_fistp_fisttp},
    {"fistp", &X86Emulator::Assembler::asm_fist_fistp_fisttp},
    {"fisttp", &X86Emulator::Assembler::asm_fist_fistp_fisttp},
    {"fisub", &X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr},
    {"fisubr", &X86Emulator::Assembler::asm_fiadd_fimul_ficom_ficomp_fisub_fisubr_fidiv_fidivr},
    {"fld", &X86Emulator::Assembler::asm_fld},
    {"fld1", &X86Emulator::Assembler::asm_fld1},
    {"fldcw", &X86Emulator::Assembler::asm_fstcw_fnstcw_fldcw},
    {"fldenv", &X86Emulator::Assembler::asm_fstenv_fnstenv_fldenv},
    {"fldl2e", &X86Emulator::Assembler::asm_fldl2e},
    {"fldl2t", &X86Emulator::Assembler::asm_fldl2t},
    {"fldlg2", &X86Emulator::Assembler::asm_fldlg2},
    {"fldln2", &X86Emulator::Assembler::asm_fldln2},
    {"fldpi", &X86Emulator::Assembler::asm_fldpi},
    {"fldz", &X86Emulator::Assembler::asm_fldz},
    {"fmul", &X86Emulator::Assembler::asm_fmul},
    {"fmulp", &X86Emulator::Assembler::asm_fmulp},
    {"fnclex", &X86Emulator::Assembler::asm_fclex_fnclex},
    {"fndisi", &X86Emulator::Assembler::asm_fndisi},
    {"fneni", &X86Emulator::Assembler::asm_fneni},
    {"fninit", &X86Emulator::Assembler::asm_finit_fninit},
    {"fnop", &X86Emulator::Assembler::asm_fnop},
    {"fnsave", &X86Emulator::Assembler::asm_fsave_fnsave_frstor},
    {"fnsetpm", &X86Emulator::Assembler::asm_fnsetpm},
    {"fnstcw", &X86Emulator::Assembler::asm_fstcw_fnstcw_fldcw},
    {"fnstenv", &X86Emulator::Assembler::asm_fstenv_fnstenv_fldenv},
    {"fnstsw", &X86Emulator::Assembler::asm_fstsw_fnstsw},
    {"fpatan", &X86Emulator::Assembler::asm_fpatan},
    {"fprem", &X86Emulator::Assembler::asm_fprem},
    {"fprem1", &X86Emulator::Assembler::asm_fprem1},
    {"fptan", &X86Emulator::Assembler::asm_fptan},
    {"frndint", &X86Emulator::Assembler::asm_frndint},
    {"frstor", &X86Emulator::Assembler::asm_fsave_fnsave_frstor},
    {"frstpm", &X86Emulator::Assembler::asm_frstpm},
    {"fs", &X86Emulator::Assembler::asm_fs},
    {"fsave", &X86Emulator::Assembler::asm_fsave_fnsave_frstor},
    {"fscale", &X86Emulator::Assembler::asm_fscale},
    {"fsin", &X86Emulator::Assembler::asm_fsin},
    {"fsincos", &X86Emulator::Assembler::asm_fsincos},
    {"fsqrt", &X86Emulator::Assembler::asm_fsqrt},
    {"fst", &X86Emulator::Assembler::asm_fst_fstp},
    {"fstcw", &X86Emulator::Assembler::asm_fstcw_fnstcw_fldcw},
    {"fstenv", &X86Emulator::Assembler::asm_fstenv_fnstenv_fldenv},
    {"fstp", &X86Emulator::Assembler::asm_fst_fstp},
    {"fstsw", &X86Emulator::Assembler::asm_fstsw_fnstsw},
    {"fsub", &X86Emulator::Assembler::asm_fsub_fsubr},
    {"fsubp", &X86Emulator::Assembler::asm_fsubp_fsubrp},
    {"fsubr", &X86Emulator::Assembler::asm_fsub_fsubr},
    {"fsubrp", &X86Emulator::Assembler::asm_fsubp_fsubrp},
    {"ftst", &X86Emulator::Assembler::asm_ftst},
    {"fucom", &X86Emulator::Assembler::asm_fucom_fucomi_fucomp_fucomip},
    {"fucomi", &X86Emulator::Assembler::asm_fucom_fucomi_fucomp_fucomip},
    {"fucomip", &X86Emulator::Assembler::asm_fucom_fucomi_fucomp_fucomip},
    {"fucomp", &X86Emulator::Assembler::asm_fucom_fucomi_fucomp_fucomip},
    {"fucompp", &X86Emulator::Assembler::asm_fucompp},
    {"fwait", &X86Emulator::Assembler::asm_fwait},
    {"fxam", &X86Emulator::Assembler::asm_fxam},
    {"fxch", &X86Emulator::Assembler::asm_fxch},
    {"fxch7", &X86Emulator::Assembler::asm_fxch7},
    {"fxrstor", &X86Emulator::Assembler::asm_fxsave_fxrstor},
    {"fxsave", &X86Emulator::Assembler::asm_fxsave_fxrstor},
    {"fxtract", &X86Emulator::Assembler::asm_fxtract},
    {"fyl2x", &X86Emulator::Assembler::asm_fyl2x},
    {"fyl2xp1", &X86Emulator::Assembler::asm_fyl2xp1},
    {"gs", &X86Emulator::Assembler::asm_gs},
    {"hlt", &X86Emulator::Assembler::asm_hlt},
    {"idiv", &X86Emulator::Assembler::asm_div_idiv},
    {"imul", &X86Emulator::Assembler::asm_imul_mul},
    {"in", &X86Emulator::Assembler::asm_in_out},
    {"inc", &X86Emulator::Assembler::asm_inc_dec},
    {"ins", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"insb", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"insd", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"insw", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"int", &X86Emulator::Assembler::asm_int},
    {"into", &X86Emulator::Assembler::asm_into},
    {"iret", &X86Emulator::Assembler::asm_iret},
    {"ja", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jaw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"ja16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jae", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jaew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jae16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jb", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jbw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jb16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jbe", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jbew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jbe16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jc", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jcw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jc16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jcxz", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"jcxzw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"jcxz16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"je", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"je16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jecxz", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"jecxzw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"jecxz16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"jg", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jgw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jg16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jge", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jgew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jge16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jl", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jlw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jl16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jle", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jlew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jle16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jmp", &X86Emulator::Assembler::asm_call_jmp},
    {"jmpw", &X86Emulator::Assembler::asm_call_jmp},
    {"jmp16", &X86Emulator::Assembler::asm_call_jmp},
    {"jna", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnaw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jna16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnae", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnaew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnae16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnb", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnbw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnb16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnbe", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnbew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnbe16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnc", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jncw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnc16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jne", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jne16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jng", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jngw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jng16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnge", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jngew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnge16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnl", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnlw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnl16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnle", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnlew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnle16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jno", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnow", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jno16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnp", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnpw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnp16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jns", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnsw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jns16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnz", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnzw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jnz16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jo", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jow", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jo16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jp", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jpw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jp16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jpe", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jpew", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jpe16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jpo", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jpow", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jpo16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"js", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jsw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"js16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jz", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jzw", &X86Emulator::Assembler::asm_j_mnemonics},
    {"jz16", &X86Emulator::Assembler::asm_j_mnemonics},
    {"lahf", &X86Emulator::Assembler::asm_lahf_sahf},
    {"lea", &X86Emulator::Assembler::asm_lea},
    {"leave", &X86Emulator::Assembler::asm_leave},
    {"leavew", &X86Emulator::Assembler::asm_leave},
    {"lods", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"lodsb", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"lodsd", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"lodsw", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"loop", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopcx", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loop16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopcxw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopcx16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loope", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopecx", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopew", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loope16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopecxw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopecx16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopne", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnecx", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnew", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopne16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnecxw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnecx16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnz", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnzcx", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnzw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnz16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnzcxw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopnzcx16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopz", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopzcx", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopzw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopz16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopzcxw", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"loopzcx16", &X86Emulator::Assembler::asm_jcxz_jecxz_loop_mnemonics},
    {"mov", &X86Emulator::Assembler::asm_mov},
    {"movbe", &X86Emulator::Assembler::asm_movbe},
    {"movs", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"movsb", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    // See comment in asm_movups_movss_movupd_movsd
    // {"movsd", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"movsw", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"movsx", &X86Emulator::Assembler::asm_movsx_movzx},
    {"movzx", &X86Emulator::Assembler::asm_movsx_movzx},
    {"movups", &X86Emulator::Assembler::asm_movups_movss_movupd_movsd},
    {"movss", &X86Emulator::Assembler::asm_movups_movss_movupd_movsd},
    {"movupd", &X86Emulator::Assembler::asm_movups_movss_movupd_movsd},
    {"movsd", &X86Emulator::Assembler::asm_movups_movss_movupd_movsd},
    {"movd", &X86Emulator::Assembler::asm_movd},
    {"movq", &X86Emulator::Assembler::asm_movq},
    {"movdqa", &X86Emulator::Assembler::asm_movdqa_movdqu},
    {"movdqu", &X86Emulator::Assembler::asm_movdqa_movdqu},
    {"mul", &X86Emulator::Assembler::asm_imul_mul},
    {"neg", &X86Emulator::Assembler::asm_neg_not},
    {"nop", &X86Emulator::Assembler::asm_nop},
    {"not", &X86Emulator::Assembler::asm_neg_not},
    {"or", &X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp},
    {"out", &X86Emulator::Assembler::asm_in_out},
    {"outs", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"outsb", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"outsd", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"outsw", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"prefetchnta", &X86Emulator::Assembler::asm_prefetches},
    {"prefetcht0", &X86Emulator::Assembler::asm_prefetches},
    {"prefetcht1", &X86Emulator::Assembler::asm_prefetches},
    {"prefetcht2", &X86Emulator::Assembler::asm_prefetches},
    {"pop", &X86Emulator::Assembler::asm_pop_push},
    {"popw", &X86Emulator::Assembler::asm_pop_push},
    {"pop16", &X86Emulator::Assembler::asm_pop_push},
    {"popa", &X86Emulator::Assembler::asm_popaw_popad},
    {"popad", &X86Emulator::Assembler::asm_popaw_popad},
    {"popaw", &X86Emulator::Assembler::asm_popaw_popad},
    {"popa16", &X86Emulator::Assembler::asm_popaw_popad},
    {"popcnt", &X86Emulator::Assembler::asm_popcnt},
    {"popf", &X86Emulator::Assembler::asm_popfw_popfd},
    {"popfd", &X86Emulator::Assembler::asm_popfw_popfd},
    {"popfw", &X86Emulator::Assembler::asm_popfw_popfd},
    {"popf16", &X86Emulator::Assembler::asm_popfw_popfd},
    {"push", &X86Emulator::Assembler::asm_pop_push},
    {"pushw", &X86Emulator::Assembler::asm_pop_push},
    {"push16", &X86Emulator::Assembler::asm_pop_push},
    {"pusha", &X86Emulator::Assembler::asm_pushaw_pushad},
    {"pushad", &X86Emulator::Assembler::asm_pushaw_pushad},
    {"pushaw", &X86Emulator::Assembler::asm_pushaw_pushad},
    {"pusha16", &X86Emulator::Assembler::asm_pushaw_pushad},
    {"pushf", &X86Emulator::Assembler::asm_pushfw_pushfd},
    {"pushfd", &X86Emulator::Assembler::asm_pushfw_pushfd},
    {"pushfw", &X86Emulator::Assembler::asm_pushfw_pushfd},
    {"pushf16", &X86Emulator::Assembler::asm_pushfw_pushfd},
    {"rcl", &X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar},
    {"rcr", &X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar},
    {"rdtsc", &X86Emulator::Assembler::asm_rdtsc},
    {"ret", &X86Emulator::Assembler::asm_ret},
    {"retf", &X86Emulator::Assembler::asm_ret},
    {"retw", &X86Emulator::Assembler::asm_ret},
    {"ret16", &X86Emulator::Assembler::asm_ret},
    {"retfw", &X86Emulator::Assembler::asm_ret},
    {"retf16", &X86Emulator::Assembler::asm_ret},
    {"rol", &X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar},
    {"ror", &X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar},
    {"sahf", &X86Emulator::Assembler::asm_lahf_sahf},
    {"sal", &X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar},
    {"salc", &X86Emulator::Assembler::asm_salc_setalc},
    {"sar", &X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar},
    {"sbb", &X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp},
    {"scas", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"scasb", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"scasd", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"scasw", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"setalc", &X86Emulator::Assembler::asm_salc_setalc},
    {"seta", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setae", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setb", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setbe", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setc", &X86Emulator::Assembler::asm_set_mnemonics},
    {"sete", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setg", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setge", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setl", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setle", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setna", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnae", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnb", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnbe", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnc", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setne", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setng", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnge", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnl", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnle", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setno", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnp", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setns", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setnz", &X86Emulator::Assembler::asm_set_mnemonics},
    {"seto", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setp", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setpe", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setpo", &X86Emulator::Assembler::asm_set_mnemonics},
    {"sets", &X86Emulator::Assembler::asm_set_mnemonics},
    {"setz", &X86Emulator::Assembler::asm_set_mnemonics},
    {"shl", &X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar},
    {"shld", &X86Emulator::Assembler::asm_shld_shrd},
    {"shr", &X86Emulator::Assembler::asm_rol_ror_rcl_rcr_shl_sal_shr_sar},
    {"shrd", &X86Emulator::Assembler::asm_shld_shrd},
    {"ss", &X86Emulator::Assembler::asm_ss},
    {"stc", &X86Emulator::Assembler::asm_stc},
    {"std", &X86Emulator::Assembler::asm_std},
    {"sti", &X86Emulator::Assembler::asm_sti},
    {"stos", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"stosb", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"stosd", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"stosw", &X86Emulator::Assembler::asm_ins_outs_movs_cmps_stos_lods_scas_mnemonics},
    {"sub", &X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp},
    {"test", &X86Emulator::Assembler::asm_test},
    {"xadd", &X86Emulator::Assembler::asm_xadd},
    {"xchg", &X86Emulator::Assembler::asm_xchg},
    {"xor", &X86Emulator::Assembler::asm_add_or_adc_sbb_and_sub_xor_cmp},
    {".byte", &X86Emulator::Assembler::asm_dir_byte},
    {".data", &X86Emulator::Assembler::asm_dir_data},
    {".zero", &X86Emulator::Assembler::asm_dir_zero},
    {".binary", &X86Emulator::Assembler::asm_dir_binary},
};

AssembleResult X86Emulator::assemble(
    const std::string& text, std::function<std::string(const std::string&)> get_include, uint32_t start_address) {
  Assembler a;
  a.start_address = start_address;
  return a.assemble(text, get_include);
}

bool X86Emulator::test_assembler(
    const std::string& start_opcode, size_t max_threads, bool stop_on_failure, bool verbose) {
  if (max_threads == 0) {
    max_threads = std::max<size_t>(1, std::thread::hardware_concurrency());
  }

  struct OpcodeIterator {
    size_t advance_count = 0;
    std::string data;
    size_t random_iters_remaining = 0;
    std::set<std::pair<uint32_t, size_t>> random_offsets;

    OpcodeIterator(const std::string& start_opcode) : data(start_opcode) {
      if (data.empty()) {
        data.push_back('\x00');
      }
    }

    static bool is_prefix_byte(uint8_t v) {
      static const phosg::be_uint64_t data[4] = {
          0x4040404000000000, 0x000000F000000000, 0x0000000008000000, 0x000D000000000000};
      return (data[v >> 6] >> (v & 0x3F)) & 1;
    }

    bool done() const {
      return this->data.empty();
    }

    void lengthen() {
      if (data.size() >= 15) {
        throw std::logic_error("Data too long");
      }
      this->data.push_back('\x00');
    }
    void shorten() {
      this->data.pop_back();
    }
    void advance() {
      if (!this->random_offsets.empty() && (this->random_iters_remaining > 0)) {
        for (const auto& [offset, size] : this->random_offsets) {
          for (size_t z = 0; z < size; z++) {
            this->data[offset + z] = phosg::random_object<uint8_t>();
          }
        }
        this->random_iters_remaining--;

      } else {
        if (!this->random_offsets.empty()) {
          for (const auto& [offset, size] : this->random_offsets) {
            for (size_t z = 0; z < size; z++) {
              this->data[offset + z] = 0xFF;
            }
          }
          this->random_offsets.clear();
        }

        while (!this->data.empty() && (static_cast<uint8_t>(this->data.back()) == 0xFF)) {
          this->data.pop_back();
        }
        if (!this->data.empty()) {
          this->data.back()++;
          // Don't allow more than one prefix byte at a time
          while (this->data.size() == 2 && this->is_prefix_byte(this->data[0]) && this->is_prefix_byte(this->data[1])) {
            this->data.back()++;
          }
        }
      }

      this->advance_count++;
    }

    void start_random(const std::set<std::pair<uint32_t, size_t>>& offsets, size_t count) {
      this->random_offsets = offsets;
      this->random_iters_remaining = count;
    }
    bool in_random() const {
      return !this->random_offsets.empty();
    }
  };

  struct SegmentStats {
    size_t num_opcodes = 0;
    size_t num_errors = 0;
    size_t num_invalid = 0;
    size_t num_unknown = 0;
    SegmentStats& operator+=(const SegmentStats& other) {
      this->num_opcodes += other.num_opcodes;
      this->num_errors += other.num_errors;
      this->num_invalid += other.num_invalid;
      this->num_unknown += other.num_unknown;
      return *this;
    }
    bool empty() const {
      return (this->num_opcodes == 0);
    }
  };

  struct ThreadContext {
    size_t thread_index;
    std::array<SegmentStats, 0x100> segment_stats;
    std::array<SegmentStats, 0x100> segment_stats_0F;
    std::thread th;
  };

  auto hex_str = [](const std::string& data) -> std::string {
    return phosg::format_data_string(data, phosg::FormatDataStringFlags::HEX_ONLY);
  };

  std::mutex it_lock;
  OpcodeIterator it(start_opcode);
  std::atomic<bool> ret = true;
  std::atomic<bool> should_exit = false;
  auto thread_fn = [&](ThreadContext& ctx) -> void {
    while (!should_exit) {
      std::string data;
      ResourceDASM::DisassembleResult disassembly;
      bool should_print;
      {
        std::lock_guard g(it_lock);
        if (it.done()) {
          should_exit = true;
          break;
        }
        if (it.data.empty()) {
          ret = false;
          should_exit = true;
          phosg::log_error_f("OpcodeIterator produced empty data string");
          break;
        }
        should_print = (verbose || ((it.advance_count & 0xFFFF) == 0));
        data = it.data;
        disassembly = X86Emulator::disassemble_structured(data.data(), data.size());
        if (disassembly.segments.empty()) {
          ret = false;
          should_exit = true;
          phosg::log_error_f("OpcodeIterator produced empty data string");
          break;
        } else if (disassembly.segments[0].disassembly.contains(".incomplete")) {
          if (should_print) {
            phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_WHITE, phosg::TerminalFormat::END));
            phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  SHORT\n", hex_str(it.data));
            phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
          }
          it.lengthen();
          continue;
        } else if (disassembly.segments.size() > 1) {
          if (should_print) {
            phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_WHITE, phosg::TerminalFormat::END));
            phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  LONG\n", hex_str(it.data));
            phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
          }
          it.shorten();
          continue;
        }

        // TODO: We probably should check all possible values for r/m disp32 (even if only for one opcode where it
        // appears), but that would be very slow
        if (!disassembly.segments[0].imm_offsets.empty() && !it.in_random()) {
          it.start_random(disassembly.segments[0].imm_offsets, 0x10);
        }
        it.advance();
      }

      auto& stats = ((data[0] == 0x0F) && (data.size() > 1))
          ? ctx.segment_stats_0F[static_cast<uint8_t>(data[1])]
          : ctx.segment_stats[static_cast<uint8_t>(data[0])];

      stats.num_opcodes++;
      if (disassembly.segments[0].disassembly.contains(".invalid")) {
        if (should_print) {
          phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_GREEN, phosg::TerminalFormat::BOLD, phosg::TerminalFormat::END));
          phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  INV   {}\n", hex_str(data), disassembly.segments[0].disassembly);
          phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
        }
        stats.num_invalid++;
      } else if (disassembly.segments[0].disassembly.contains(".unknown")) {
        if (should_print) {
          phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_RED, phosg::TerminalFormat::BOLD, phosg::TerminalFormat::END));
          phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  UNKN  {}\n", hex_str(data), disassembly.segments[0].disassembly);
          phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
        }
        stats.num_unknown++;
      } else {
        std::string assembled;
        try {
          assembled = X86Emulator::assemble(disassembly.segments[0].disassembly).code;
        } catch (const std::exception& e) {
          if (should_print || stop_on_failure) {
            phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_RED, phosg::TerminalFormat::BOLD, phosg::TerminalFormat::END));
            phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  FAIL  {}  (error: {})\n",
                hex_str(data), disassembly.segments[0].disassembly, e.what());
            phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
          }
        }
        if (assembled.empty()) {
          stats.num_errors++;
          ret = false;
          if (stop_on_failure) {
            should_exit = true;
          }

        } else if (assembled != data) {
          // It could be an alias (e.g. mov rD, [rS] where rS is in the index reg position); check for that before
          // deeming it incorrect
          auto alias_disassembly = X86Emulator::disassemble_structured(assembled.data(), assembled.size());
          std::string alias_assembled;
          std::string exc_msg;
          if ((alias_disassembly.segments.size() == 1) && !disassembly.segments[0].disassembly.contains(".incomplete")) {
            try {
              alias_assembled = X86Emulator::assemble(alias_disassembly.segments[0].disassembly).code;
            } catch (const std::exception& e) {
              exc_msg = e.what();
            }
          }

          if (alias_assembled.empty()) {
            if (should_print || stop_on_failure) {
              phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_RED, phosg::TerminalFormat::BOLD, phosg::TerminalFormat::END));
              phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  AFL   {}  (assembled: {}; alias: {}; error: {})\n",
                  hex_str(data), disassembly.segments[0].disassembly, hex_str(assembled),
                  alias_disassembly.segments[0].disassembly, exc_msg);
              phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
            }
            stats.num_errors++;
            ret = false;
            if (stop_on_failure) {
              should_exit = true;
            }
          } else if ((alias_assembled != assembled) ||
              (alias_disassembly.segments[0].disassembly != disassembly.segments[0].disassembly)) {
            if (should_print || stop_on_failure) {
              phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_RED, phosg::TerminalFormat::BOLD, phosg::TerminalFormat::END));
              phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  {:c}CHG  {}  (assembled: {}; alias: {} => {})\n",
                  hex_str(data),
                  (alias_disassembly.segments[0].disassembly != disassembly.segments[0].disassembly) ? 'A' : 'D',
                  disassembly.segments[0].disassembly, hex_str(assembled), hex_str(alias_assembled),
                  alias_disassembly.segments[0].disassembly);
              phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
            }
            stats.num_errors++;
            ret = false;
            if (stop_on_failure) {
              should_exit = true;
            }
          } else if (should_print) {
            phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_YELLOW, phosg::TerminalFormat::BOLD, phosg::TerminalFormat::END));
            phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  ALIS  {}  (alias: {})\n",
                hex_str(data), disassembly.segments[0].disassembly, hex_str(assembled));
            phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
          }
        } else if (should_print) {
          phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::FG_GREEN, phosg::TerminalFormat::BOLD, phosg::TerminalFormat::END));
          phosg::fwrite_fmt(stderr, "\x1B[K{:<20}  OK    {}\n", hex_str(data), disassembly.segments[0].disassembly);
          phosg::fwritex(stderr, phosg::format_color_escape(phosg::TerminalFormat::NORMAL, phosg::TerminalFormat::END));
        }
      }
    }
  };

  std::vector<ThreadContext> thread_contexts(max_threads);
  if (thread_contexts.size() == 1) {
    thread_fn(thread_contexts[0]);
  } else {
    uint64_t start_time = phosg::now();
    for (auto& ctx : thread_contexts) {
      ctx.th = std::thread(thread_fn, std::ref(ctx));
    }
    while (!should_exit) {
      uint64_t elapsed_time = phosg::now() - start_time;
      std::string data;
      size_t advance_count;
      {
        std::lock_guard g(it_lock);
        data = it.data;
        advance_count = it.advance_count;
      }
      phosg::fwrite_fmt(stderr, "\x1B[K... {} elapsed; {} opcodes; {} ops/sec; at {}\r",
          phosg::format_duration(elapsed_time),
          advance_count,
          (advance_count * 1000000) / elapsed_time,
          phosg::format_data_string(data, phosg::FormatDataStringFlags::HEX_ONLY));
      usleep(500000);
    }
    for (auto& ctx : thread_contexts) {
      ctx.th.join();
    }
  }

  std::array<SegmentStats, 0x100> agg_segment_stats;
  std::array<SegmentStats, 0x100> agg_segment_stats_0F;
  for (const auto& ctx : thread_contexts) {
    for (size_t z = 0; z < 0x100; z++) {
      agg_segment_stats[z] += ctx.segment_stats[z];
    }
    for (size_t z = 0; z < 0x100; z++) {
      agg_segment_stats_0F[z] += ctx.segment_stats_0F[z];
    }
  }

  for (size_t z = 0; z < 0x100; z++) {
    const auto& stats = agg_segment_stats[z];
    if (!stats.empty()) {
      phosg::fwrite_fmt(stderr, "[{:02X}] {:>10} opcodes, {:>10} errors, {:>10} invalid, {:>10} unknown\n",
          z, stats.num_opcodes, stats.num_errors, stats.num_invalid, stats.num_unknown);
    }
  }
  for (size_t z = 0; z < 0x100; z++) {
    const auto& stats = agg_segment_stats_0F[z];
    if (!stats.empty()) {
      phosg::fwrite_fmt(stderr, "[0F{:02X}] {:>10} opcodes, {:>10} errors, {:>10} invalid, {:>10} unknown\n",
          z, stats.num_opcodes, stats.num_errors, stats.num_invalid, stats.num_unknown);
    }
  }

  return ret;
}

} // namespace ResourceDASM
