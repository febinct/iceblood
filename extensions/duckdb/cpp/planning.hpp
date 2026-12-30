#pragma once
#include "abi.hpp"

namespace ibcpp {
using PlanMethod = void (*)();
void capture_planner(Module &, const PlanMethod *, size_t, std::shared_ptr<void>);
void capture_optimizer(Module &, PlanMethod optimize, PlanMethod pre, std::shared_ptr<void>);
void publish_planning(Module &);
// Borrowed by a callback for the duration of one operator or COPY bind.
std::shared_ptr<void> make_operator_binder(void *client);
void check_operator_binder(void *binder);

namespace tables { struct Bound; struct State; }
struct LogicalType;
// Own the filter expressions through global and local scan teardown.
std::shared_ptr<void> push_scan_filters(Module &, void *client, const tables::Bound &,
                                        std::unique_ptr<tables::State, Destroy> &bind,
                                        const std::vector<LogicalType> &, const std::vector<std::string> &,
                                        ib_string filters);
}
