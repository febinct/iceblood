#pragma once
#include "abi.hpp"

namespace ibcpp {
// Callback transactions read the system and session catalogs.
// Mirror host permissions for the client's own attachment. All changes
// still have to be submitted to the host as nested SQL.
bool valid_catalog_transaction(const void *transaction);
bool allow_catalog_creation(Module &, void *client, void *attachment);
bool creating_catalog_entry(void *transaction, void *attachment);
std::shared_ptr<void> make_transaction_manager(void *system);
std::shared_ptr<void> make_transaction(Module &, const std::shared_ptr<void> &client,
                                      const std::shared_ptr<void> &temporary);
}
