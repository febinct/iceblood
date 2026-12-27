#pragma once
#include "config_services.hpp"
#include <string_view>

namespace ibcpp {
void add_operator(Module &, std::shared_ptr<void>);
void capture_operators(Module &, const std::vector<std::shared_ptr<void>> &);
std::optional<std::string> bind_operator(Module &, void *client, const ParserHook &, const std::string &sql);

struct StorageScan;
std::unique_ptr<void, Destroy> optimize_storage_marker(Module &, void *client, StorageScan &);
void remember_operator_query(Module &, const std::string &sql);
std::shared_ptr<void> operator_query_scope(Module &, void *client, const std::string &action);
const std::unique_ptr<void, Destroy> &physical_root(Module &, void *client, std::string &result,
    std::unique_ptr<void, Destroy> &plan, const void *expected);
void reject_nested_operator(void *);
Value physical_literal(Module &, uint64_t tag, std::string_view slot);
std::optional<std::string> run_physical(Module &, const std::string &key, const std::string &payload);
}
