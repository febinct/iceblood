#pragma once
#include "abi.hpp"

namespace ibcpp {
void make_secrets(Module &);
bool has_secret_provider(const Module &);
void publish_secrets(Module &);
}
