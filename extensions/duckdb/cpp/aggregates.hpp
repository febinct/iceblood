#pragma once
#include "abi.hpp"

namespace ibcpp {
void register_aggregate(Module &, Function &, const void *raw);
std::vector<std::shared_ptr<const void>> aggregate_definitions(const std::string &name);
}
