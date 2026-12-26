#pragma once
#include <memory>

namespace ibcpp {
// The package compiles its own grammar. Clients share the database cache
// but may select different grammars in their local configurations.
std::shared_ptr<void> make_parser_cache();
}
