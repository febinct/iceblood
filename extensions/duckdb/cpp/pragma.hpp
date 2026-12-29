#pragma once
#include "abi.hpp"

namespace ibcpp {
bool capture_pragma(Module &, uint8_t kind, const std::string &name, void *info);
void publish_pragmas(Module &);
std::string pragma_query(Module &, const std::string &name);
}
