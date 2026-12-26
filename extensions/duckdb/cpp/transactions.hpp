#pragma once
#include "abi.hpp"

namespace ibcpp {
// Callback transactions read the system and session catalogs.
std::shared_ptr<void> make_transaction_manager(void *system);
std::shared_ptr<void> make_transaction(Module &, const std::shared_ptr<void> &client,
                                      const std::shared_ptr<void> &temporary);
}
