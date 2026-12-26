// Some packages use the private virtual factory interface behind the C
// handle. They cannot get a DatabaseInstance from the C adapter. Reject
// that request before the package tries to plan a query on the handle.
#define DUCKDB_V2_API_ALLOW_UNSTABLE 1
#define DUCKDB_BUILD_STATIC_EXTENSION
#include <duckdb_extension_v2.h>
#include <functional>
#include <new>
#include <stdexcept>
#include "factory.h"

namespace {
struct Database;
struct Client;
struct Factory {
    duckdb_v2_extension_handle owner;
    bool rejected = false;

    explicit Factory(duckdb_v2_extension_handle m) : owner(m) {}
    virtual ~Factory() = default;
    virtual Database &GetDatabase() { unavailable(); }
    virtual Client *TryGetClientContext() { return nullptr; }
    virtual void WithTransaction(const std::function<void(Client &)> &) { unavailable(); }

    [[noreturn]] void unavailable() {
        rejected = true;
        throw std::runtime_error("private DuckDB factory operations are unavailable");
    }
};
}

extern "C" duckdb_v2_factory_handle ib_factory_create(duckdb_v2_extension_handle m) {
    return reinterpret_cast<duckdb_v2_factory_handle>(new (std::nothrow) Factory(m));
}

extern "C" void ib_factory_destroy(duckdb_v2_factory_handle f) {
    delete reinterpret_cast<Factory *>(f);
}

extern "C" duckdb_v2_extension_handle ib_factory_module(duckdb_v2_factory_handle f) {
    return f ? reinterpret_cast<Factory *>(f)->owner : nullptr;
}

extern "C" const char *ib_factory_start(duckdb_v2_factory_handle f, void (*entry)(duckdb_v2_extension_input *),
                                        duckdb_v2_extension_input *input) {
    auto &factory = *reinterpret_cast<Factory *>(f);
    try {
        entry(input);
    } catch (...) {
        if (!factory.rejected) return "exception during DuckDB C v2 initialization";
    }
    return factory.rejected ? "private DuckDB factory operations are unavailable" : nullptr;
}
