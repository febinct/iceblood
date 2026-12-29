#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ibcpp::layout {
// Linux libstdc++ C++11 ABI, 2.0.0 and 2.0.1. Checked by tests/extensions/cpp_layout.cpp.
enum Catalog : uint8_t { table = 25, scalar = 26, aggregate = 27, window = 32 };
enum Parameter : uint8_t { positional = 0, standard = 1, varargs = 2, keyword = 3, kwargs = 4 };

constexpr size_t catalog_type = 9, extension_name = 16, name_path = 264, function_set = 376, overloads = 32;
constexpr size_t signature = 128, result = 40, properties = 176, null_handling = 1;
constexpr size_t parameter_size = 64, parameter_type = 32, default_value = 40, parameter_kind = 56;
constexpr size_t typed_kwargs = 24, option_size = 64, option_aliases = 32, option_type = 56;
}

namespace ibcpp {
struct Function;
struct LogicalType;
struct Module;
void register_window(Module &, Function &, const void *raw);
Function expand_variadic(const Function &, size_t argc);
const std::vector<std::pair<std::string, LogicalType>> &keyword_fields(const LogicalType &);
}
