#pragma once
#include "abi.hpp"

namespace ibcpp {
bool plan_only(const Function &);
void register_table(Module &, Function &, const void *raw);
}
