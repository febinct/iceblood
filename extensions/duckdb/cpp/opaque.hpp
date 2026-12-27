#pragma once
#include "types.hpp"
#include <optional>

namespace ibcpp {
class Context;

// The extension owns every pointer. Keep the original reference (including
// bind_info and external_dependency), scan registration and issuing client
// alive past the last destructor of the bound cursor.
struct OpaqueCall {
    std::shared_ptr<Context> client;
    std::shared_ptr<void> registration, reference;
    const Function *function = nullptr;
    std::vector<std::optional<Value>> inputs;
};
using Opaque = std::shared_ptr<OpaqueCall>;
Opaque opaque_call(Module &, const std::shared_ptr<void> &reference);

// One registry per worker. The SQL side only sees a random capability for
// the complete call. It cannot choose the function, arguments or addresses.
struct OpaqueScans {
    std::string name;
    std::map<std::string, Opaque> pending;
    std::string issue(Opaque);
    Opaque resolve(const ib_call &, bool open);
};
void publish_opaque_scans(Module &, const std::shared_ptr<OpaqueScans> &);
}
