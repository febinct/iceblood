#pragma once
#include "abi.hpp"

namespace ibcpp {
std::shared_ptr<void> make_temporary_catalog(Module &);
// Run a packaged C++ entry point with its own system catalog and default schema.
void load_catalog(Module &, void (*entry)(void *));
}
