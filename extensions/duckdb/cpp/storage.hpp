#pragma once
#include "catalog.hpp"
#include "types.hpp"

namespace ibcpp {
void add_storage(Module &, const std::string &, std::shared_ptr<void>);
void publish_storage(Module &, const Names<std::shared_ptr<void>> &);
std::shared_ptr<void> make_storage_database(Module &, const std::string &name, const std::string &path, void *extension);
std::shared_ptr<void> storage_transaction(Module &, void *client, const std::shared_ptr<void> &db);
void finish_storage_transaction(const std::shared_ptr<void> &);
class Context;
std::shared_ptr<Context> storage_context(const Function &, const ib_call &);

// A catalog scan is already bound. Keep its transaction and TableFunction
// alive until the table cursor releases the local, global and bind data.
struct StorageScan {
    std::shared_ptr<void> owner;
    void *function = nullptr;
    std::unique_ptr<void, Destroy> bind;
    std::vector<std::string> names;
    std::vector<LogicalType> types;
};
inline bool is_storage_scan(const Function &fn) {
    return fn.data && fn.module && fn.data == fn.module->storage_state;
}
StorageScan bind_storage_scan(const Function &, const ib_call &, void *client);
}
