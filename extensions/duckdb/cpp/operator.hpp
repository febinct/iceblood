#pragma once
#include "config_services.hpp"

namespace ibcpp {
void add_operator(Module &, std::shared_ptr<void>);
void capture_operators(Module &, const std::vector<std::shared_ptr<void>> &);
std::optional<std::string> bind_operator(Module &, void *client, const ParserHook &, const std::string &sql);
}
