#pragma once
#include "abi.hpp"

namespace ibcpp {
std::shared_ptr<void> make_logging(Module &);
std::shared_ptr<void> make_logger(Module &, bool thread, const std::shared_ptr<void> &client);
void publish_logging(Module &);
}
