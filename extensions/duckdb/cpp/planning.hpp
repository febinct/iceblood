#pragma once
#include "abi.hpp"

namespace ibcpp {
using PlanMethod = void (*)();
void capture_planner(Module &, const PlanMethod *, size_t, std::shared_ptr<void>);
void capture_optimizer(Module &, PlanMethod optimize, PlanMethod pre, std::shared_ptr<void>);
void publish_planning(Module &);
}
