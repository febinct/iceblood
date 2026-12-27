#pragma once
#include "abi.hpp"

namespace ibcpp {
struct LogicalType;
struct Value;
Value literal_value(const LogicalType &, const std::string &);
void publish_settings(Module &);
void apply_session_settings(Module &, void *client);
}
