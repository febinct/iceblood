#pragma once
#include "abi.hpp"

namespace ibcpp {
bool capture_copy(Module &, uint8_t kind, const std::string &name, void *info);
void publish_copies(Module &);
}
