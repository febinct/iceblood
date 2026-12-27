#pragma once
#include "abi.hpp"

namespace ibcpp {
// The package compiles its own grammar. Clients share the database cache
// but may select different grammars in their local configurations.
std::shared_ptr<void> make_parser_cache();
std::unique_ptr<void, Destroy> simple_select(const std::string &sql);
}
