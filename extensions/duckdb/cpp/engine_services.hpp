#pragma once
#include "abi.hpp"
#include <functional>

namespace ibcpp {
std::shared_ptr<void> make_engine_services(Module &);
std::shared_ptr<void> begin_callback_query(Module &, void *client);
void run_catalog_callback(Module &, void *client, const std::function<void()> &);
void fail_callback_query(const std::shared_ptr<void> &, const char *message) noexcept;
void end_callback_query(const std::shared_ptr<void> &, const char *error);

// Keep this registration on the client. The registry itself holds only weak
// references, so the last owner of a callback context closes the connection.
std::shared_ptr<void> track_client(Module &, const std::shared_ptr<void> &client, uint64_t &id);
}
