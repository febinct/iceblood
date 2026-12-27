#pragma once
#include "abi.hpp"

namespace ibcpp {
bool capture_macro(Module &, uint8_t kind, const std::string &name, void *info);
void publish_macros(Module &);
}
