#pragma once

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

#include <filesystem>
#include <functional>
#include <phosg/Filesystem.hh>
#include <phosg/Strings.hh>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "InterruptManager.hh"
#include "MemoryContext.hh"

namespace ResourceDASM {

struct AssembleResult {
  std::string code;
  std::unordered_map<std::string, uint32_t> label_offsets;
  std::unordered_map<std::string, uint32_t> label_addresses; // Currently only used for PPC32 and x86
  std::unordered_map<std::string, std::string> metadata_keys;
};

struct LabelRefs {
  std::set<uint32_t> branch_addrs;
  std::set<uint32_t> call_addrs;
};

struct DisassembleResult {
  struct Segment {
    bool is_valid;
    uint32_t address;
    size_t size;
    std::string disassembly;
    std::set<std::pair<uint32_t, size_t>> imm_offsets; // Only used by 68k and x86
  };
  struct Label {
    uint32_t address;
    std::string name;
    LabelRefs refs;
  };
  std::vector<Segment> segments; // Ordered by address; cannot overlap
  std::multimap<uint32_t, Label> labels;

  void import_labels(
      const std::multimap<uint32_t, std::string>& labels,
      const std::map<uint32_t, LabelRefs>* branch_refs = nullptr) {
    for (const auto& [addr, name] : labels) {
      this->labels.emplace(addr, DisassembleResult::Label{.address = addr, .name = name, .refs = {}});
    }
    if (branch_refs) {
      for (const auto& [addr, refs] : *branch_refs) {
        auto [label_it, label_end_it] = this->labels.equal_range(addr);
        if (label_it == label_end_it) {
          std::string name = std::format("{}{:08X}", refs.call_addrs.empty() ? "label" : "fn", addr);
          auto& label = this->labels.emplace(addr, DisassembleResult::Label{})->second;
          label.address = addr;
          label.name = std::move(name);
          label.refs = refs;
        } else {
          for (; label_it != label_end_it; label_it++) {
            label_it->second.refs = refs;
          }
        }
      }
    }
  }
};

template <typename DerivedT, typename SyscallHandlerT = std::function<void(DerivedT&)>>
class EmulatorBase {
public:
  explicit EmulatorBase(std::shared_ptr<MemoryContext> mem) : mem(mem) {}
  virtual ~EmulatorBase() = default;

  virtual void import_state(FILE* stream) = 0;
  virtual void export_state(FILE* stream) const = 0;

  inline std::shared_ptr<MemoryContext> memory() {
    return this->mem;
  }

  inline uint64_t cycles() const {
    return this->instructions_executed;
  }

  virtual void print_state_header(FILE* stream) const = 0;
  virtual void print_state(FILE* stream) const = 0;

  virtual void set_behavior_by_name(const std::string&) {
    throw std::logic_error("this CPU engine does not implement multiple behaviors");
  }

  virtual void set_time_base(uint64_t) {
    throw std::logic_error("this CPU engine does not implement a time base");
  }
  virtual void set_time_base(const std::vector<uint64_t>&) {
    throw std::logic_error("this CPU engine does not implement a time base");
  }

  inline void set_log_memory_access(bool log_memory_access) {
    this->log_memory_access = log_memory_access;
    if (!this->log_memory_access) {
      this->memory_access_log.clear();
    }
  }
  inline bool get_log_memory_access() const {
    return this->log_memory_access;
  }

  inline void set_syscall_handler(SyscallHandlerT handler) {
    this->syscall_handler = handler;
  }

  inline void set_debug_hook(std::function<void(DerivedT&)> hook) {
    this->debug_hook = hook;
  }

  inline void set_interrupt_manager(std::shared_ptr<InterruptManager> im) {
    this->interrupt_manager = im;
  }

  inline void exit_one() {
    if (this->exit_count >= 0) {
      this->exit_count++;
    }
  }
  inline void exit_all() {
    this->exit_count = -1;
  }

  struct MemoryAccess {
    uint32_t addr;
    uint8_t size;
    bool is_write;
  };

  std::vector<MemoryAccess> get_and_clear_memory_access_log() {
    std::vector<EmulatorBase::MemoryAccess> ret;
    ret.swap(this->memory_access_log);
    return ret;
  }

  virtual void execute_one() = 0;

  void execute() {
    if (!this->interrupt_manager.get()) {
      this->interrupt_manager = std::make_shared<InterruptManager>();
    }

    while (this->exit_count == 0) {
      if (this->debug_hook) {
        this->debug_hook(*static_cast<DerivedT*>(this));
      }
      if (this->interrupt_manager) {
        this->interrupt_manager->on_cycle_start();
      }
      this->execute_one();
      this->instructions_executed++;
    }
    if (this->exit_count > 0) {
      this->exit_count--;
    }
  }

  // Derived classes implement:
  // static AssembleResult assemble(
  //     const std::string& text,
  //     std::function<std::string(const std::string&)> get_include = nullptr,
  //     uint32_t start_address = 0);
  static AssembleResult assemble(
      const std::string& text, const std::vector<std::string>& include_dirs, uint32_t start_address = 0) {
    if (include_dirs.empty()) {
      return DerivedT::assemble(text, nullptr, start_address);

    } else {
      std::unordered_set<std::string> get_include_stack;
      std::function<std::string(const std::string&)> get_include = [&](const std::string& name) -> std::string {
        for (const auto& dir : include_dirs) {
          std::string filename = dir + "/" + name + ".inc.s";
          if (std::filesystem::is_regular_file(filename)) {
            if (!get_include_stack.emplace(name).second) {
              throw std::runtime_error("mutual recursion between includes: " + name);
            }
            const auto& ret = DerivedT::assemble(phosg::load_file(filename), get_include, start_address).code;
            get_include_stack.erase(name);
            return ret;
          }
          filename = dir + "/" + name + ".inc.bin";
          if (std::filesystem::is_regular_file(filename)) {
            return phosg::load_file(filename);
          }
        }
        throw std::runtime_error("data not found for include: " + name);
      };
      return DerivedT::assemble(text, get_include, start_address);
    }
  }

protected:
  std::shared_ptr<MemoryContext> mem;
  uint64_t instructions_executed = 0;
  int64_t exit_count = 0; // Positive = number of reentrancy levels to exit; negative = exit all of them

  SyscallHandlerT syscall_handler;
  std::function<void(DerivedT&)> debug_hook;
  std::shared_ptr<InterruptManager> interrupt_manager;

  bool log_memory_access = false;
  std::vector<MemoryAccess> memory_access_log;

  static bool is_valid_label_name(std::string_view name) {
    // Label names must match [a-zA-Z0-9_:]+
    if (name.empty()) {
      return false;
    }
    for (char ch : name) {
      if (!isalnum(ch) && (ch != '_') && (ch != ':')) {
        return false;
      }
    }
    return true;
  }

  static std::string format_label(uint32_t pc, uint32_t target_addr, const LabelRefs& refs) {
    std::string comment_str;
    if (target_addr != pc) {
      comment_str = "Misaligned";
    }
    if (!refs.branch_addrs.empty() || !refs.call_addrs.empty()) {
      if (comment_str.empty()) {
        comment_str = "Referenced by ";
      } else {
        comment_str = "; referenced by ";
      }
      size_t comment_start_size = comment_str.size();
      for (uint32_t src_addr : refs.call_addrs) {
        if (comment_str.size() > comment_start_size) {
          comment_str += ", ";
        }
        comment_str += std::format("call at {:08X}", src_addr);
      }
      for (uint32_t src_addr : refs.branch_addrs) {
        if (comment_str.size() > comment_start_size) {
          comment_str += ", ";
        }
        comment_str += std::format("branch at {:08X}", src_addr);
      }
    }

    const char* label_type = refs.call_addrs.empty() ? "label" : "fn";
    if (comment_str.empty()) {
      return std::format("{}{:08X}:\n", label_type, target_addr);
    } else {
      return std::format("{}{:08X}: // {}\n", label_type, target_addr, comment_str);
    }
  }
};

enum class DebuggerMode {
  NONE,
  PERIODIC_TRACE,
  TRACE,
  STEP,
};

struct EmulatorDebuggerState {
  std::set<uint32_t> breakpoints;
  std::set<uint64_t> cycle_breakpoints;
  uint32_t confinement_start_addr = 0;
  uint32_t confinement_end_addr = 0;
  uint64_t max_cycles = 0;
  DebuggerMode mode = DebuggerMode::NONE;
  uint64_t trace_period = 0x100;
  bool print_state_headers = true;
  bool print_memory_accesses = true;
};

template <typename EmuT>
class EmulatorDebugger {
public:
  EmuT* bound_emu;
  EmulatorDebuggerState state;

  EmulatorDebugger() : bound_emu(nullptr), should_print_state_header(true) {}

  void bind(EmuT& emu) {
    this->bound_emu = &emu;
    this->bound_emu->set_debug_hook(std::bind(&EmulatorDebugger::debug_hook, this, std::placeholders::_1));
  }
  void unbind() {
    if (this->bound_emu) {
      this->bound_emu->set_debug_hook(nullptr);
      this->bound_emu = nullptr;
    }
  }

private:
  bool should_print_state_header;

  void print_state_header(const EmuT& emu) {
    if (this->state.print_state_headers) {
      emu.print_state_header(stderr);
    }
  }

  void debug_hook(EmuT& emu) {
    auto mem = emu.memory();
    auto& regs = emu.registers();

    if (this->state.max_cycles && emu.cycles() >= this->state.max_cycles) {
      phosg::fwrite_fmt(stderr, "reached maximum cycle count\n");
      emu.exit_all();
      return;
    }

    if (this->state.cycle_breakpoints.erase(emu.cycles())) {
      phosg::fwrite_fmt(stderr, "reached cycle breakpoint at {:08X}\n", emu.cycles());
      this->state.mode = DebuggerMode::STEP;
    } else if (this->state.breakpoints.count(regs.pc)) {
      phosg::fwrite_fmt(stderr, "reached execution breakpoint at {:08X}\n", regs.pc);
      this->state.mode = DebuggerMode::STEP;
    } else if ((this->state.confinement_start_addr != this->state.confinement_end_addr) &&
        ((regs.pc < this->state.confinement_start_addr) || (regs.pc >= this->state.confinement_end_addr))) {
      phosg::fwrite_fmt(stderr, "execution has left confinement to {:08X}\n", regs.pc);
      this->state.mode = DebuggerMode::STEP;
    }

    if (this->state.mode != DebuggerMode::NONE &&
        (this->state.mode != DebuggerMode::PERIODIC_TRACE || ((emu.cycles() % this->state.trace_period) == 0))) {
      if ((this->state.mode == DebuggerMode::STEP) ||
          ((this->state.mode == DebuggerMode::TRACE) && ((emu.cycles() & 0x1F) == 0)) ||
          ((this->state.mode == DebuggerMode::PERIODIC_TRACE) && (((emu.cycles() / this->state.trace_period) % 32) == 0)) ||
          this->should_print_state_header) {
        this->print_state_header(emu);
        this->should_print_state_header = false;
      }
      auto accesses = emu.get_and_clear_memory_access_log();
      if (this->state.print_memory_accesses) {
        for (const auto& acc : accesses) {
          const char* type_name = "unknown";
          if (acc.size == 8) {
            type_name = "byte";
          } else if (acc.size == 16) {
            type_name = "word";
          } else if (acc.size == 32) {
            type_name = "dword";
          } else if (acc.size == 64) {
            type_name = "qword";
          } else if (acc.size == 128) {
            type_name = "oword";
          }
          phosg::fwrite_fmt(stderr, "  memory: [{:08X}] {} ({})\n", acc.addr, acc.is_write ? "<=" : "=>", type_name);
        }
      }
      emu.print_state(stderr);
    }

    // If in trace or step mode, log all memory accesses (so they can be printed before the current paused state above)
    emu.set_log_memory_access(
        (this->state.mode != DebuggerMode::NONE) && (this->state.mode != DebuggerMode::PERIODIC_TRACE));

    bool should_continue = false;
    while ((this->state.mode == DebuggerMode::STEP) && !should_continue) {
      phosg::fwrite_fmt(stderr, "pc={:08X}> ", regs.pc);
      fflush(stderr);
      std::string input_line(0x400, '\0');
      if (!fgets(input_line.data(), input_line.size(), stdin)) {
        phosg::fwrite_fmt(stderr, "stdin was closed; stopping emulation\n");
        emu.exit_all();
        break;
      }
      phosg::strip_trailing_zeroes(input_line);
      phosg::strip_trailing_whitespace(input_line);

      try {
        auto input_tokens = phosg::split(input_line, ' ', 1);
        const std::string& cmd = input_tokens.at(0);
        const std::string& args = input_tokens.size() == 2 ? input_tokens.at(1) : "";
        if (cmd.empty()) {
          phosg::fwrite_fmt(stderr, "no command; try \'h\'\n");

        } else if ((cmd == "h") || (cmd == "help")) {
          phosg::fwrite_fmt(stderr, "\
  Commands:\n\
    s\n\
    step\n\
      Execute a single opcode, then prompt for commands again.\n\
    t\n\
    trace\n\
      Resume execution with tracing state. This will run emulation until the\n\
      next breakpoint, or until emulation terminates cleanly or encounters an\n\
      error. The debugger prints the register state and disassembly for each\n\
      opcode executed.\n\
    pt [N]\n\
    periodic-trace [N]\n\
      Like the trace command, but only prints state every N cycles. The default\n\
      value for N is 0x100.\n\
    c\n\
    continue\n\
      Resume execution without tracing state. Like the trace command above, but\n\
      does not print anything for each opcode.\n\
    q\n\
    quit\n\
      Stop emulation and exit.\n\
    r ADDR SIZE [FILENAME]\n\
    read ADDR SIZE [FILENAME]\n\
      Read memory. If FILENAME is given, save the raw data to the file;\n\
      otherwise, display it in the terminal in a hex/ASCII view.\n\
    d [ADDR [SIZE [FILENAME]]]\n\
    disas [ADDR [SIZE [FILENAME]]]\n\
    disassemble [ADDR [SIZE [FILENAME]]]\n\
      Disassemble memory. If ADDR is not given or is '.', disassemble starting\n\
      at the current position. If SIZE is not given, defaults to 0x40 bytes. If\n\
      FILENAME is given, save the disassembly text to the file; otherwise,\n\
      display it in the terminal.\n\
    w ADDR DATA\n\
    write ADDR DATA\n\
      Write memory. Data is given in parse_data_string format (hex strings,\n\
      quoted ASCII strings, etc.).\n\
    cp DSTADDR SRCADDR SIZE\n\
    copy DSTADDR SRCADDR SIZE\n\
      Copy SIZE bytes from SRCADDR to DESTADDR.\n\
    a [ADDR] SIZE\n\
    alloc [ADDR] SIZE\n\
    allocate [ADDR] SIZE\n\
      Allocate memory. If ADDR is given, allocate it at a specific address.\n\
    g\n\
    regions\n\
    list-regions\n\
      List all allocated regions in emulated memory.\n\
    t DATA\n\
    f DATA\n\
    find DATA\n\
      Search for DATA in all allocated memory.\n\
    b ADDR\n\
    break ADDR\n\
      Set an execution breakpoint at ADDR. When the emulator's PC register\n\
      reaches this address, the emulator switches to single-step mode.\n\
    cf ADDR1-ADDR2\n\
    confine ADDR1-ADDR2\n\
      Set a confinement on the given range. Confinements are like inverse\n\
      breakpoints: they cause the emulator to switch to single-step mode when\n\
      execution leaves the given region. Unlike breakpoints, there can be at\n\
      most one confinement at a time. Setting a new confinement replaces any\n\
      existing confinement.\n\
    bc CYCLE\n\
    break-cycles CYCLE\n\
      Set an execution breakpoint at cycle CYCLE. When given number of opcodes\n\
      have been executed, the emulator switches to single-step mode. CYCLE is\n\
      measured from the beginning of emulation, not from the current cycle.\n\
    u ADDR\n\
    unbreak ADDR\n\
      Delete the execution breakpoint at ADDR.\n\
    ucf\n\
    unconfine\n\
      Delete the current confinement.\n\
    uc CYCLE\n\
    unbreak-cycles CYCLE\n\
      Delete the cycle breakpoint at ADDR. Cycle breakpoints are automatically\n\
      deleted when they are reached, but can be manually deleted before then\n\
      with this command.\n\
    j ADDR\n\
    jump ADDR\n\
      Jump to ADDR. This only changes PC; emulation is not resumed.\n\
    sr REG VALUE\n\
    setreg REG VALUE\n\
    set-register REG VALUE\n\
      Set the value of a register. REG is specified by name; for M68K this can\n\
      be A0, D0, A1, D1, etc.; for PPC32 this can be r0, r1, r2, etc.; for X86\n\
      this can be a register name like eax, cl, sp, etc. VALUE is specified in\n\
      hexadecimal.\n\
    ss FILENAME\n\
    save-state FILENAME\n\
      Save memory and emulation state to a file.\n\
    ls FILENAME\n\
    load-state FILENAME\n\
      Load memory and emulation state from a file.\n\
");

        } else if ((cmd == "r") || (cmd == "read")) {
          auto tokens = phosg::split(args, ' ', 2);
          uint32_t addr = stoul(tokens.at(0), nullptr, 16);
          uint32_t size = stoul(tokens.at(1), nullptr, 16);
          const void* data = mem->template at<void>(addr, size);
          if (!data) {
            phosg::fwrite_fmt(stderr, "Cannot read 0x{:08X} bytes from memory from {:08X}\n", size, addr);
          } else if (tokens.size() > 2) {
            auto f = phosg::fopen_unique(tokens.at(2), "wb");
            phosg::fwritex(f.get(), data, size);
          } else {
            phosg::print_data(stderr, data, size, addr,
                phosg::FormatDataFlags::PRINT_ASCII | phosg::FormatDataFlags::OFFSET_32_BITS);
          }

        } else if ((cmd == "d") || (cmd == "disas") || (cmd == "disassemble")) {
          auto tokens = phosg::split(args, ' ', 2);
          uint32_t addr, size;
          if ((tokens.size() == 1) && tokens[0].empty()) {
            addr = regs.pc;
            size = 0x40;
          } else {
            addr = (tokens.at(0) == ".") ? regs.pc : stoul(tokens[0], nullptr, 16);
            size = (tokens.size() == 1) ? 0x40 : stoul(tokens[1], nullptr, 16);
          }
          const void* data = mem->template at<void>(addr, size);

          std::multimap<uint32_t, std::string> labels;
          for (const auto& symbol_it : mem->all_symbols()) {
            if (symbol_it.second >= addr && symbol_it.second < addr + size) {
              labels.emplace(symbol_it.second, symbol_it.first);
            }
          }
          uint32_t pc = regs.pc;
          labels.emplace(pc, "pc");

          std::string disassembly = EmuT::disassemble(data, size, addr, &labels);
          if (tokens.size() > 2) {
            phosg::save_file(tokens[2], disassembly);
          } else {
            phosg::fwritex(stderr, disassembly);
          }

        } else if ((cmd == "w") || (cmd == "write")) {
          auto tokens = phosg::split(args, ' ', 1);
          uint32_t addr = stoul(tokens.at(0), nullptr, 16);
          std::string data = phosg::parse_data_string(tokens.at(1));
          mem->memcpy(addr, data.data(), data.size());

        } else if ((cmd == "cp") || (cmd == "copy")) {
          auto tokens = phosg::split(args, ' ');
          uint32_t dest_addr = stoul(tokens.at(0), nullptr, 16);
          uint32_t src_addr = stoul(tokens.at(1), nullptr, 16);
          size_t size = stoull(tokens.at(2), nullptr, 16);
          mem->memcpy(dest_addr, src_addr, size);

        } else if ((cmd == "a") || (cmd == "alloc") || (cmd == "allocate")) {
          auto tokens = phosg::split(args, ' ');
          uint32_t addr, size;
          bool success;
          if (tokens.size() < 2) {
            size = stoul(tokens.at(0), nullptr, 16);
            addr = mem->allocate(size);
            success = (addr != 0);
          } else {
            addr = stoul(tokens.at(0), nullptr, 16);
            size = stoul(tokens.at(1), nullptr, 16);
            success = mem->allocate_at(addr, size);
          }
          if (success) {
            phosg::fwrite_fmt(stderr, "failed to allocate memory at {:08X}:{:X}\n", addr, size);
          } else {
            phosg::fwrite_fmt(stderr, "allocated memory at {:08X}:{:X}\n", addr, size);
          }

        } else if ((cmd == "g") || (cmd == "regions") || (cmd == "list-regions")) {
          for (const auto& [_, allocator] : mem->all_allocators()) {
            auto [addr_low, addr_high] = allocator.range();
            phosg::fwrite_fmt(stderr, "allocator: {:08X}-{:08X} ({})\n",
                addr_low, addr_high - 1, phosg::format_size(addr_high - addr_low));
            for (const auto& [_, block] : allocator.all_blocks()) {
              phosg::fwrite_fmt(stderr, "  region: {:08X}-{:08X} ({})\n",
                  block.addr, block.addr + block.actual_size - 1, phosg::format_size(block.actual_size));
            }
          }

        } else if ((cmd == "f") || (cmd == "find")) {
          std::string search_data = phosg::parse_data_string(args);
          for (const auto& [_, allocator] : mem->all_allocators()) {
            for (const auto& [_, block] : allocator.all_blocks()) {
              if (block.actual_size < search_data.size()) {
                continue;
              }
              auto* mem_data = mem->template at<const char>(block.addr, block.actual_size);
              for (size_t z = 0; z <= block.actual_size - search_data.size(); z++) {
                if (!memcmp(&mem_data[z], search_data.data(), search_data.size())) {
                  phosg::fwrite_fmt(stderr, "found at {:08X}\n", static_cast<uint32_t>(block.addr + z));
                }
              }
            }
          }

        } else if ((cmd == "j") || (cmd == "jump")) {
          regs.pc = stoul(args, nullptr, 16);
          this->print_state_header(emu);
          emu.print_state(stderr);

        } else if ((cmd == "b") || (cmd == "break")) {
          uint32_t addr = stoul(args, nullptr, 16);
          this->state.breakpoints.emplace(addr);
          phosg::fwrite_fmt(stderr, "added breakpoint at {:08X}\n", addr);

        } else if ((cmd == "cf") || (cmd == "confine")) {
          auto tokens = phosg::split(args, ' ');
          if (tokens.size() > 2) {
            throw std::runtime_error("excess argument");
          }
          this->state.confinement_start_addr = stoul(tokens.at(0), nullptr, 16);
          this->state.confinement_end_addr = stoul(tokens.at(1), nullptr, 16);
          phosg::fwrite_fmt(stderr, "set confinement to {:08X}-{:08X}\n",
              this->state.confinement_start_addr, this->state.confinement_end_addr);

        } else if ((cmd == "bc") || (cmd == "break-cycles")) {
          uint64_t count = stoull(args, nullptr, 16);
          if (count <= emu.cycles()) {
            phosg::fwrite_fmt(stderr, "cannot add cycle breakpoint at or before current cycle count\n");
          } else {
            this->state.cycle_breakpoints.emplace(count);
            phosg::fwrite_fmt(stderr, "added cycle breakpoint at {:08X}\n", count);
          }

        } else if ((cmd == "u") || (cmd == "unbreak")) {
          uint32_t addr = args.empty() ? regs.pc : stoul(args, nullptr, 16);
          if (!this->state.breakpoints.erase(addr)) {
            phosg::fwrite_fmt(stderr, "no breakpoint existed at {:08X}\n", addr);
          } else {
            phosg::fwrite_fmt(stderr, "deleted breakpoint at {:08X}\n", addr);
          }

        } else if ((cmd == "uc") || (cmd == "unbreak-cycles")) {
          uint64_t count = stoull(args, nullptr, 16);
          if (!this->state.cycle_breakpoints.erase(count)) {
            phosg::fwrite_fmt(stderr, "no cycle breakpoint existed at {:08X}\n", count);
          } else {
            phosg::fwrite_fmt(stderr, "deleted cycle breakpoint at {:08X}\n", count);
          }

        } else if ((cmd == "ucf") || (cmd == "unconfine")) {
          this->state.confinement_start_addr = 0;
          this->state.confinement_end_addr = 0;

        } else if ((cmd == "sr") || (cmd == "setreg") || (cmd == "set-register")) {
          auto tokens = phosg::split(args, ' ');
          regs.set_by_name(tokens.at(0), stoul(tokens.at(1), nullptr, 16));
          this->print_state_header(emu);
          emu.print_state(stderr);

        } else if ((cmd == "ss") || (cmd == "save-state")) {
          auto f = phosg::fopen_unique(args, "wb");
          emu.export_state(f.get());

        } else if ((cmd == "ls") || (cmd == "load-state")) {
          auto f = phosg::fopen_unique(args, "rb");
          emu.import_state(f.get());
          this->print_state_header(emu);
          emu.print_state(stderr);

        } else if ((cmd == "s") || (cmd == "step")) {
          should_continue = true;

        } else if ((cmd == "c") || (cmd == "continue")) {
          this->state.mode = DebuggerMode::NONE;

        } else if ((cmd == "t") || (cmd == "trace")) {
          this->state.mode = DebuggerMode::TRACE;
          this->should_print_state_header = true;

        } else if ((cmd == "pt") || (cmd == "periodic-trace")) {
          this->state.mode = DebuggerMode::PERIODIC_TRACE;
          if (!args.empty()) {
            this->state.trace_period = stoull(args, nullptr, 16);
          }
          this->should_print_state_header = true;

        } else if ((cmd == "q") || (cmd == "quit")) {
          emu.exit_all();
          break;

        } else {
          phosg::fwrite_fmt(stderr, "invalid command\n");
        }
      } catch (const std::exception& e) {
        phosg::fwrite_fmt(stderr, "FAILED: {}\n", e.what());
      }
    }
  }
};

} // namespace ResourceDASM
