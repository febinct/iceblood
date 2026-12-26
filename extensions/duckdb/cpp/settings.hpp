#pragma once
#include "abi.hpp"

namespace ibcpp {
void publish_settings(Module &);
void apply_session_settings(Module &, void *client);
}
