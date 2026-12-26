#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <vector>

#include "ExpressionFunctions.hh"

namespace ResourceDASM {
namespace Expression {

std::unordered_map<std::string, const FunctionDefinition*> FunctionDefinition::all_functions;
std::vector<const FunctionDefinition*> FunctionDefinition::ordered_functions;

FunctionDefinition::FunctionDefinition(
    std::string&& name,
    std::string&& args_str,
    std::string&& ret_str,
    std::string&& description,
    size_t min_args,
    ssize_t max_args,
    Value (*fn)(const std::vector<Value>& args))
    : name(std::move(name)),
      args_str(std::move(args_str)),
      ret_str(std::move(ret_str)),
      description(std::move(description)),
      min_args(min_args),
      max_args(max_args),
      fn(std::move(fn)) {
  this->all_functions.emplace(this->name, this);
  this->ordered_functions.emplace_back(this);
}

Value FunctionDefinition::dispatch_call(const std::string& name, const std::vector<Value>& args) {
  if (auto it = FunctionDefinition::all_functions.find(name); it != FunctionDefinition::all_functions.end()) {
    const auto* def = it->second;
    if (args.size() < def->min_args) {
      throw std::runtime_error(std::format("Not enough arguments to function {}", name));
    }
    if ((def->max_args >= 0) && (static_cast<ssize_t>(args.size()) > def->max_args)) {
      throw std::runtime_error(std::format("Too many arguments to function {}", name));
    }
    return def->fn(args);
  } else {
    throw std::runtime_error(std::format("No function named {} exists", name));
  }
}

void FunctionDefinition::print_usage(FILE* stream) {
  for (const auto* fn : FunctionDefinition::ordered_functions) {
    phosg::fwrite_fmt(stream, "  {}({}) -> {}\n", fn->name, fn->args_str, fn->ret_str);
    fputs("    ", stream);
    for (char ch : fn->description) {
      if (ch == '\n') {
        fputs("\n    ", stream);
      } else {
        fputc(ch, stream);
      }
    }
    fputc('\n', stream);
  }
}

FunctionDefinition f_bswap16(
    "bswap16", "value: int", "int", "Byteswaps the low two bytes of (value); clears all higher bytes.", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      return static_cast<int64_t>(phosg::bswap16(static_cast<uint16_t>(args[0].as_int())));
    });

FunctionDefinition f_bswap32(
    "bswap32", "value: int", "int", "Byteswaps the low four bytes of (value); clears all higher bytes.", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      return static_cast<int64_t>(phosg::bswap32(static_cast<uint32_t>(args[0].as_int())));
    });

FunctionDefinition f_bswap64(
    "bswap64", "value: int", "int", "Byteswaps all eight bytes of (value).", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      return static_cast<int64_t>(phosg::bswap64(args[0].as_int()));
    });

FunctionDefinition f_sign_extend(
    "sign_extend", "value: int, bits: int", "int", "Sign-extends (value) from (bits) bits.", 2, 2,
    [](const std::vector<Value>& args) -> Value {
      int64_t v = args[0].as_int();
      int64_t bits = args[1].as_int();
      return (v & (1 << (bits - 1))) ? (v | ~((1 << bits) - 1)) : v;
    });

FunctionDefinition f_sqrt(
    "sqrt", "value: int | float", "float", "Returns the square root of (value).", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      return sqrt(args[0].is_float() ? args[0].as_float() : args[0].as_int());
    });

FunctionDefinition f_min(
    "min", "value: Any, ...", "Any", "Returns the input value that compares less than all of the others.", 1, -1,
    [](const std::vector<Value>& args) -> Value {
      Value ret = args[0];
      for (size_t z = 1; z < args.size(); z++) {
        if (args[z] < ret) {
          ret = args[z];
        }
      }
      return ret;
    });

FunctionDefinition f_max(
    "max", "value: Any, ...", "Any", "Returns the input value that compares greater than all of the others.", 1, -1,
    [](const std::vector<Value>& args) -> Value {
      Value ret = args[0];
      for (size_t z = 1; z < args.size(); z++) {
        if (args[z] > ret) {
          ret = args[z];
        }
      }
      return ret;
    });

FunctionDefinition f_clamp(
    "clamp", "value: Any, min: Any, max: Any", "Any", "If value is in the range (min, max), returns value.\nOtherwise, returns min or max depending on which end of the range value is closest to.", 3, 3,
    [](const std::vector<Value>& args) -> Value {
      if (args[1] > args[2]) {
        throw std::runtime_error("Invalid bounds in clamp()");
      }
      if (args[0] < args[1]) {
        return args[1];
      } else if (args[0] > args[2]) {
        return args[2];
      } else {
        return args[0];
      }
    });

FunctionDefinition f_floor(
    "floor", "value: int | float", "int", "Returns the largest integer less than or equal to (value).", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      if (args[0].is_float()) {
        constexpr double int_min = static_cast<double>(std::numeric_limits<int64_t>::min());
        constexpr double int_max = static_cast<double>(std::numeric_limits<int64_t>::max());
        if (!isfinite(args[0].as_float()) || (args[0].as_float() < int_min) || (args[0].as_float() >= int_max)) {
          throw std::runtime_error("Floating-point value out of range for 64-bit integer");
        }
        return static_cast<int64_t>(floor(args[0].as_float()));
      } else if (args[0].is_int()) {
        return args[0];
      } else {
        throw std::logic_error("Unknown value type");
      }
    });

FunctionDefinition f_ceil(
    "ceil", "value: int | float", "int", "Returns the smallest integer greater than or equal to (value).", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      if (args[0].is_float()) {
        constexpr double int_min = static_cast<double>(std::numeric_limits<int64_t>::min());
        constexpr double int_max = static_cast<double>(std::numeric_limits<int64_t>::max());
        if (!isfinite(args[0].as_float()) || (args[0].as_float() < int_min) || (args[0].as_float() >= int_max)) {
          throw std::runtime_error("Floating-point value out of range for 64-bit integer");
        }
        return static_cast<int64_t>(ceil(args[0].as_float()));
      } else if (args[0].is_int()) {
        return args[0];
      } else {
        throw std::logic_error("Unknown value type");
      }
    });

FunctionDefinition f_int(
    "int", "value: Any", "int", "Returns the integer representation of (value).\nIf (value) is a float, it is truncated to the nearest integer.\nIf (value) is a string, it is parsed as decimal unless it is prefixed with 0 (for octal), 0b (for binary), or 0x (for hexadecimal).", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      if (args[0].is_float()) {
        constexpr double int_min = static_cast<double>(std::numeric_limits<int64_t>::min());
        constexpr double int_max = static_cast<double>(std::numeric_limits<int64_t>::max());
        if (!isfinite(args[0].as_float()) || (args[0].as_float() < int_min) || (args[0].as_float() >= int_max)) {
          throw std::runtime_error("Floating-point value out of range for 64-bit integer");
        }
        return static_cast<int64_t>(args[0].as_float());
      } else if (args[0].is_int()) {
        return args[0];
      } else if (args[0].is_string()) {
        return static_cast<int64_t>(std::stoll(args[0].as_string()));
      } else {
        throw std::logic_error("Unknown value type");
      }
    });

FunctionDefinition f_float(
    "float", "value: Any", "float", "Returns the floating-point representation of (value).", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      if (args[0].is_float()) {
        return args[0];
      } else if (args[0].is_int()) {
        return static_cast<double>(args[0].as_int());
      } else if (args[0].is_string()) {
        return std::stod(args[0].as_string());
      } else {
        throw std::logic_error("Unknown value type");
      }
    });

FunctionDefinition f_str(
    "str", "value: Any", "str", "Returns the string representation of (value).", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      if (args[0].is_float()) {
        return std::format("{:g}", args[0].as_float());
      } else if (args[0].is_int()) {
        return std::format("{}", args[0].as_int());
      } else if (args[0].is_string()) {
        return args[0];
      } else {
        throw std::logic_error("Unknown value type");
      }
    });

FunctionDefinition f_hex(
    "hex", "value: int[, places: int]", "str", "Returns the hexadecimal representation of (value).\nIf (places) is given, the string is left-padded with zeroes if it is shorter than that many characters.", 1, 2,
    [](const std::vector<Value>& args) -> Value {
      if (args.size() == 1) {
        return std::format("{:X}", args[0].as_int());
      } else if (args.size() == 2) {
        return std::format("{:0{}X}", args[0].as_int(), args[1].as_int());
      } else {
        throw std::runtime_error("Incorrect argument count for hex()");
      }
    });

FunctionDefinition f_encode_float(
    "encode_float", "value: int | float", "int", "Serializes the IEEE 754 floating-point representation of the input value as a 32-bit integer.", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      if (args[0].is_float()) {
        return static_cast<int64_t>(std::bit_cast<uint32_t>(static_cast<float>(args[0].as_float())));
      } else {
        return static_cast<int64_t>(std::bit_cast<uint32_t>(static_cast<float>(args[0].as_int())));
      }
    });

FunctionDefinition f_decode_float(
    "decode_float", "value: int", "float", "Parses an IEEE 754 floating-point value.", 1, 1,
    [](const std::vector<Value>& args) -> Value {
      return static_cast<double>(std::bit_cast<float>(static_cast<uint32_t>(args[0].as_int())));
    });

FunctionDefinition f_assert(
    "assert", "value: Any[, ...]", "Any", "If (value) is truthy (nonzero or nonempty), returns (value).\nOtherwise, raises an exception with the message generated by the rest of the arguments.", 1, -1,
    [](const std::vector<Value>& args) -> Value {
      if (!args[0].truth_value()) {
        std::string failure_message = "Assertion failed";
        if (args.size() > 1) {
          failure_message += ": ";
          for (size_t z = 1; z < args.size(); z++) {
            failure_message += (args[z].is_string() ? args[z].as_string() : args[z].str());
          }
        }
        throw std::runtime_error(std::move(failure_message));
      }
      return args[0];
    });
FunctionDefinition f_assert_eq(
    "assert_eq", "left: Any, right: Any", "Any", "Like assert(), but hardcodes (left == right) and returns left if the comparison is true.", 2, 2,
    [](const std::vector<Value>& args) -> Value {
      if (!(args[0] == args[1])) {
        throw std::runtime_error(std::format("Assertion failed: {} == {}", args[0].str(), args[1].str()));
      }
      return args[0];
    });
FunctionDefinition f_assert_ne(
    "assert_ne", "left: Any, right: Any", "Any", "Like assert(), but hardcodes (left != right) and returns left if the comparison is true.", 2, 2,
    [](const std::vector<Value>& args) -> Value {
      if (!(args[0] != args[1])) {
        throw std::runtime_error(std::format("Assertion failed: {} != {}", args[0].str(), args[1].str()));
      }
      return args[0];
    });
FunctionDefinition f_assert_lt(
    "assert_lt", "left: Any, right: Any", "Any", "Like assert(), but hardcodes (left < right) and returns left if the comparison is true.", 2, 2,
    [](const std::vector<Value>& args) -> Value {
      if (!(args[0] < args[1])) {
        throw std::runtime_error(std::format("Assertion failed: {} < {}", args[0].str(), args[1].str()));
      }
      return args[0];
    });
FunctionDefinition f_assert_le(
    "assert_le", "left: Any, right: Any", "Any", "Like assert(), but hardcodes (left <= right) and returns left if the comparison is true.", 2, 2,
    [](const std::vector<Value>& args) -> Value {
      if (!(args[0] <= args[1])) {
        throw std::runtime_error(std::format("Assertion failed: {} <= {}", args[0].str(), args[1].str()));
      }
      return args[0];
    });
FunctionDefinition f_assert_gt(
    "assert_gt", "left: Any, right: Any", "Any", "Like assert(), but hardcodes (left > right) and returns left if the comparison is true.", 2, 2,
    [](const std::vector<Value>& args) -> Value {
      if (!(args[0] > args[1])) {
        throw std::runtime_error(std::format("Assertion failed: {} > {}", args[0].str(), args[1].str()));
      }
      return args[0];
    });
FunctionDefinition f_assert_ge(
    "assert_ge", "left: Any, right: Any", "Any", "Like assert(), but hardcodes (left >= right) and returns left if the comparison is true.", 2, 2,
    [](const std::vector<Value>& args) -> Value {
      if (!(args[0] >= args[1])) {
        throw std::runtime_error(std::format("Assertion failed: {} >= {}", args[0].str(), args[1].str()));
      }
      return args[0];
    });

} // namespace Expression
} // namespace ResourceDASM
