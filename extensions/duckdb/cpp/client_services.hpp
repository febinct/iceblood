#pragma once
#include "abi.hpp"

namespace ibcpp {
namespace http { struct Settings; }
// Each request owns its settings and may retain its client's logger.
void populate_http_params(Module &, void *client, http::Settings &);

// The caller owns the opener and its borrowing filesystem wrapper.
std::shared_ptr<void> make_file_opener(Module &, void *client = nullptr);
}

// These worker exports are used by packages that import individual methods.
// Statically linked methods read the same fields on the underlying objects.
namespace duckdb {
#define EXPORT __attribute__((visibility("default")))
struct ClientContext;
struct DatabaseManager;
struct Identifier;
struct Value;
struct ExtensionManager;
struct ConnectionManager;
struct LogManager;
struct DatabaseInstance {
    EXPORT ExtensionManager &GetExtensionManager();
    EXPORT LogManager &GetLogManager() const;
    EXPORT bool ExtensionIsLoaded(const std::string &name);
    EXPORT uint8_t TryGetCurrentSetting(const Identifier &, Value &) const;
    EXPORT static DatabaseInstance &GetDatabase(ClientContext &);
    EXPORT static const DatabaseInstance &GetDatabase(const ClientContext &);
    EXPORT DatabaseManager &GetDatabaseManager();
    EXPORT ConnectionManager &GetConnectionManager();
};
struct ConnectionManager {
    EXPORT static ConnectionManager &Get(DatabaseInstance &);
    EXPORT static ConnectionManager &Get(ClientContext &);
    EXPORT uint64_t GetConnectionCount() const;
    EXPORT std::vector<std::shared_ptr<void>> GetConnectionList();
};
struct ClientData {
    EXPORT static ClientData &Get(ClientContext &);
    EXPORT static const ClientData &Get(const ClientContext &);
};
struct ClientConfig {
    EXPORT static ClientConfig &GetConfig(ClientContext &);
    EXPORT static const ClientConfig &GetConfig(const ClientContext &);
};
struct AttachedDatabase;
struct Catalog;
struct Transaction {
    EXPORT static Transaction &Get(ClientContext &, AttachedDatabase &);
    EXPORT static Transaction &Get(ClientContext &, Catalog &);
    EXPORT static Transaction *TryGet(ClientContext &, AttachedDatabase &);
    EXPORT bool IsReadOnly();
};
struct MetaTransaction {
    EXPORT static MetaTransaction &Get(ClientContext &);
    EXPORT Transaction &GetTransaction(AttachedDatabase &);
    EXPORT Transaction *TryGetTransaction(AttachedDatabase &);
    EXPORT uint64_t GetActiveQuery();
    EXPORT bool IsReadOnly() const;
};
#undef EXPORT
}
