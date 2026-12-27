// Standalone C v2 has no database. Inside the matching C++ worker,
// forward the factory to its session and synchronous catalog snapshot.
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
    ib_factory_services_v1 services{};
    Client *current = nullptr;
    bool rejected = false;

    Factory(duckdb_v2_extension_handle m, const ib_factory_services_v1 *worker) : owner(m) {
        if (worker) services = *worker;
    }
    virtual ~Factory() = default;
    virtual Database &GetDatabase() {
        if (!services.database) unavailable();
        return *static_cast<Database *>(services.database);
    }
    // The loading connection is also available for grammar registration.
    // Nested callbacks borrow its active snapshot until the outer call ends.
    virtual Client *TryGetClientContext() { return current; }
    virtual void WithTransaction(const std::function<void(Client &)> &fn) {
        if (current) return fn(*current);
        if (!services.transaction) unavailable();
        struct Visit {
            Factory &factory;
            const std::function<void(Client &)> &fn;
            ~Visit() { factory.current = nullptr; }
        } visit{*this, fn};
        services.transaction(services.module, [](void *client, const void *data) {
            auto &visit = *static_cast<const Visit *>(data);
            visit.factory.current = static_cast<Client *>(client);
            visit.fn(*visit.factory.current);
        }, &visit);
    }

    [[noreturn]] void unavailable() {
        rejected = true;
        throw std::runtime_error("private DuckDB factory operations are unavailable");
    }
};
}

extern "C" duckdb_v2_factory_handle ib_factory_create(duckdb_v2_extension_handle m,
                                                        const ib_factory_services_v1 *services) {
#if !defined(__linux__) || !defined(__aarch64__) || !defined(__GLIBCXX__) || !_GLIBCXX_USE_CXX11_ABI
    if (services) return nullptr;
#endif
    return reinterpret_cast<duckdb_v2_factory_handle>(new (std::nothrow) Factory(m, services));
}

extern "C" void ib_factory_detach(duckdb_v2_factory_handle f) {
    if (f) reinterpret_cast<Factory *>(f)->services = {};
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
        if (factory.services.transaction) factory.WithTransaction([&](Client &) { entry(input); });
        else entry(input);
    } catch (...) {
        if (!factory.rejected) return "exception during DuckDB C v2 initialization";
    }
    return factory.rejected ? "private DuckDB factory operations are unavailable" : nullptr;
}
