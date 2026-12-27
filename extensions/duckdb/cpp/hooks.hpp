#pragma once
#include "abi.hpp"
#include <functional>
#include <optional>

namespace ibcpp {
using Hook = std::function<std::optional<std::string>(const std::string &, const std::string &, const std::string &)>;
void add_hook(Module &, const std::string &domain, Hook hook);
}
