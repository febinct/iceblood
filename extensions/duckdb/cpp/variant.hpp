#pragma once
#include "types.hpp"

namespace ibcpp {
inline constexpr size_t variant_json_limit = 16u << 20;
LogicalType variant_type();
Value decode_variant(const LogicalType &, const std::string &json);
std::string encode_variant(const Value &);
}
