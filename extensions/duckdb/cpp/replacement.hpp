#pragma once
#include "abi.hpp"
#include <mutex>

namespace ibcpp {
using ReplacementScans = std::vector<std::shared_ptr<void>>;
void publish_replacements(Module &, const ReplacementScans &, std::mutex &);
const ReplacementScans *client_replacements(const Module &, void *client);
}
