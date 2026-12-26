// The imports and virtual slots used by an unlinked C++ extension.
#pragma once
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>

namespace duckdb {
struct DatabaseInstance {
    bool ExtensionIsLoaded(const std::string &name);
};
struct DBConfig {
    static DBConfig &GetConfig(DatabaseInstance &);
};
struct ClientContext;
struct Connection {
    std::shared_ptr<ClientContext> context;
    uint64_t id;
    explicit Connection(DatabaseInstance &);
    ~Connection();
};
struct ErrorData {
    bool initialized;
    char reserved[7];
    std::string raw, message;
};
template<class T, bool = true> struct shared_ptr {
    std::shared_ptr<T> value;
};
struct ExtensionCallback {
    virtual ~ExtensionCallback() = default;
    virtual void OnConnectionOpened(ClientContext &) = 0;
    virtual void OnConnectionClosed(ClientContext &) = 0;
    virtual void OnBeginExtensionLoad(DatabaseInstance &, const std::string &) = 0;
    virtual void OnExtensionLoaded(DatabaseInstance &, const std::string &) = 0;
    virtual void OnExtensionLoadFail(DatabaseInstance &, const std::string &, const ErrorData &) = 0;
    static void Register(DBConfig &, shared_ptr<ExtensionCallback>);
};
}

namespace {
struct Hook : duckdb::ExtensionCallback {
    using Database = duckdb::DatabaseInstance;
    Database &db;
    explicit Hook(Database &db) : db(db) {}
    ~Hook() override { std::fputs("graph hook destroyed\n", stderr); }

    void OnConnectionOpened(duckdb::ClientContext &client) override {
        std::fprintf(stderr, "graph open %p\n", static_cast<void *>(&client));
    }
    void OnConnectionClosed(duckdb::ClientContext &client) override {
        std::fprintf(stderr, "graph close %p\n", static_cast<void *>(&client));
    }
    void report(Database &owner, const char *event, const std::string &name) {
        std::fprintf(stderr, "graph %s %s %d\n", event, name.c_str(),
                     &db == &owner ? db.ExtensionIsLoaded(name) : -1);
    }
    void OnBeginExtensionLoad(Database &owner, const std::string &name) override {
        report(owner, "begin", name);
    }
    void OnExtensionLoaded(Database &owner, const std::string &name) override {
        report(owner, "loaded", name);
        if (name == "cpprejected") throw std::runtime_error("loaded callback rejected consumer");
    }
    void OnExtensionLoadFail(Database &owner, const std::string &name, const duckdb::ErrorData &error) override {
        report(owner, "failed", name);
        const char *expected = name == "cpprejected" ? "loaded callback rejected consumer" : "consumer registration failed";
        if (error.initialized && error.raw == expected && db.ExtensionIsLoaded("cpphooks"))
            std::fputs("graph original error\n", stderr);
        // A failing observer must not mask the package's registration error.
        throw std::runtime_error("observer failed");
    }
};
}
