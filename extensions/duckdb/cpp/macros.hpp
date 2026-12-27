#pragma once
#include "abi.hpp"

namespace ibcpp {
// Parse the result as one CREATE MACRO before admitting it to a catalog.
std::string macro_statement(uint8_t kind, const std::string &name, void *info);
bool capture_macro(Module &, uint8_t kind, const std::string &name, void *info);
void publish_macros(Module &);
}
