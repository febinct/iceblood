#pragma once
#include "abi.hpp"

namespace ibcpp {
std::shared_ptr<void> make_engine_services(Module &);

// Keep this registration on the client. The registry itself holds only weak
// references, so the last owner of a callback context closes the connection.
std::shared_ptr<void> track_client(Module &, const std::shared_ptr<void> &client, uint64_t &id);
}
