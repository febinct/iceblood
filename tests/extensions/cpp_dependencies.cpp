// The runner copies this binary to distinct files so each package owns its
// static objects, registration captures and exception handling code.
#include "cpp_fixture.cpp"
#include "cpp_hooks.hpp"
#include "../../include/iceblood_duckdb.h"
#include <array>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_map>

namespace duckdb {
struct ClientContext {
    void RunFunctionInTransaction(const std::function<void()> &, bool);
};
}

namespace {
constexpr bool legacy = IB_DUCKDB_PATCH == 0;
const char *package_name = "unknown";
// Exercise real relocations for a dlopened library with initial-exec TLS.
thread_local volatile unsigned char local_bytes[4096] __attribute__((tls_model("initial-exec")));
struct Library {
    Library() { std::fputs("graph mapped\n", stderr); }
    ~Library() { std::fprintf(stderr, "graph unload %s\n", package_name); }
} library;
// Constructed before loading the consumer. Its final close can run after
// the consumer's static destructors, while still holding both registrations.
std::unique_ptr<duckdb::Connection> retained;

struct Capture {
    ~Capture() { std::fprintf(stderr, "graph release %s\n", package_name); }
};

struct StartupError : std::exception {
    const char *what() const noexcept override { return "consumer registration failed"; }
    ~StartupError() override { std::fputs("graph exception destroyed\n", stderr); }
};

duckdb::DatabaseInstance &start(void *loader, const char *name) {
    if (local_bytes[4095]) throw std::runtime_error("unexpected shared package TLS");
    local_bytes[4095] = 1;
    package_name = name;
    auto &db = *static_cast<duckdb::DatabaseInstance *>(pointer(loader, 0));
    if (db.ExtensionIsLoaded(name)) throw std::runtime_error("prematurely loaded package");
    return db;
}

// A package with its own ConnectionManager sees the guard in the registry.
// Dispatch that callback on a real client, then use the imported query API
// to exercise its registered transaction state without linking DuckDB.
auto connection_guard(duckdb::DatabaseInstance &db) {
    using Shared = std::shared_ptr<void>;
    auto manager = static_cast<char *>(pointer(&db, legacy ? 1600 : 1656));
    auto owner = std::atomic_load(reinterpret_cast<Shared *>(manager + 48));
    auto &hooks = *reinterpret_cast<std::vector<Shared> *>(static_cast<char *>(owner.get()) + 232);
    return std::static_pointer_cast<duckdb::ExtensionCallback>(hooks.at(0));
}

std::string guarded_query(duckdb::DatabaseInstance &db, duckdb::Connection &connection) {
    auto guard = connection_guard(db);
    auto &client = *connection.context;
    guard->OnConnectionOpened(client);
    // The C function registration path enters a transaction before it
    // touches the system catalog. It must not bypass the private guard.
    bool entered = false;
    try {
        client.RunFunctionInTransaction([&] { entered = true; }, false);
        throw std::runtime_error("unguarded private registration");
    } catch (const std::runtime_error &e) {
        if (entered || std::string(e.what()) != private_error) throw;
    }
    auto result = connection.Query("select 1");
    guard->OnConnectionClosed(client);
    if (!result || !result->HasError() || result->RowCount() || result->GetError() != private_error)
        throw std::runtime_error("expected a failed private query result");
    std::fprintf(stderr, "graph guarded %p\n", static_cast<void *>(&client));
    return result->GetError();
}

const ib_host &query_host() {
    auto host = iceblood_duckdb_host_v1 ? iceblood_duckdb_host_v1() : nullptr;
    if (!host || host->size < sizeof(ib_host)) throw std::runtime_error("missing query host");
    return *host;
}

std::string current_database() {
    auto &host = query_host();
    std::string names(65536, '\1');
    if (host.catalog(host.user, names.data(), names.size()) != 1 || !names.front() ||
        names.find("\0\0", 0, 2) == std::string::npos)
        throw std::runtime_error("missing current database");
    return names.substr(0, names.find('\0'));
}

Number switch_database() {
    if (current_database() == "private_aux") throw std::runtime_error("wrong initial catalog");
    auto &host = query_host();
    constexpr char sql[] = "use private_aux";
    char error[IB_ERROR_SIZE]{};
    ib_query_result result{};
    auto ok = host.query(host.user, sql, sizeof(sql) - 1, &result, error);
    if (result.release) result.release(result.owner);
    if (!ok) throw std::runtime_error(error);
    if (current_database() != "private_aux") throw std::runtime_error("stale catalog after USE");
    return 1;
}

// Packages with their own QueryResult implementation can ask the host
// directly for native rows, without starting their private transaction.
Number private_rows(duckdb::DatabaseInstance &db) {
    auto host = &query_host();
    struct Result : ib_query_result {
        Result() : ib_query_result{} {}
        ~Result() { if (release) release(owner); }
    } rows;
    char error[IB_ERROR_SIZE]{};
    {
        duckdb::Connection connection(db);
        auto guard = connection_guard(db);
        guard->OnConnectionOpened(*connection.context);
        constexpr char sql[] = "select n + ?::bigint from private_items!";
        Number increment = 7;
        uint8_t valid = 1;
        ib_vector arg{IB_BIGINT, &increment, &valid};
        if (!host->query_params(host->user, sql, sizeof(sql) - 2, 1, &arg, &rows, error))
            throw std::runtime_error(error);
        guard->OnConnectionClosed(*connection.context);
    }
    // Verify the restricted path rejects a write. A failed or subsequent
    // successful request must not release the first response's buffers.
    constexpr char write[] = "delete from private_items";
    Result denied;
    if (host->query_plan(host->user, write, sizeof(write) - 1, &denied, error) ||
        !std::strstr(error, "read-only query"))
        throw std::runtime_error("missing read-only plan check");
    constexpr char read[] = "select n from private_items";
    Result check;
    if (!host->query_plan(host->user, read, sizeof(read) - 1, &check, error))
        throw std::runtime_error(error);
    auto value = [](const Result &result) {
        if (result.count != 1 || result.schema.count != 1 || result.columns->type != IB_BIGINT ||
            !*result.columns->valid) throw std::runtime_error("invalid private query result");
        return *static_cast<Number *>(result.columns->data);
    };
    if (value(check) + 7 != value(rows)) throw std::runtime_error("lost private query parameter");
    return value(rows);
}

void check_recovery(duckdb::DatabaseInstance &db) {
    std::weak_ptr<void> previous;
    {
        duckdb::Connection guarded(db);
        previous = *reinterpret_cast<std::weak_ptr<void> *>(guarded.context.get());
        guarded_query(db, guarded);
    }
    if (!previous.expired()) throw std::runtime_error("private client retained after query failure");
    duckdb::Connection healthy(db);
    if (healthy.Query("select * from range(3)")->RowCount() != 3)
        throw std::runtime_error("query failed on subsequent connection");
    std::fprintf(stderr, "graph recovered %p\n", static_cast<void *>(healthy.context.get()));
}

void consume(void *loader, const char *name) {
    auto &db = start(loader, name);
    if (!db.ExtensionIsLoaded("CppHooks")) throw std::runtime_error("missing explicit dependency");
    Schema schema(loader, legacy);
    using Find = void *(*)(void *, Transaction, const Lookup &);
    auto find = reinterpret_cast<Find>(pointer(pointer(schema.entry, 0), (legacy ? 31 : 32) * sizeof(void *)));
    auto entry = static_cast<char *>(find(schema.entry, {}, Lookup{26, {"cpp_producer"}}));
    if (!entry) throw std::runtime_error("missing dependency catalog entry");
    using Overloads = std::vector<std::shared_ptr<const void>>;
    auto producer = std::static_pointer_cast<const Scalar>(reinterpret_cast<Overloads *>(entry + 416)->at(0));

    // A parent can append an overload directly to a dependency's set.
    auto appended = std::make_shared<Scalar>();
    appended->signature.name = "cpp_producer";
    appended->signature.parameters.clear();
    appended->execute = [](Chunk &in, ExpressionState &, Vector &out) {
        for (Index i = 0; i < in.count; ++i) out.get<Number>(i) = 42;
    };
    reinterpret_cast<Overloads *>(entry + 416)->push_back(std::move(appended));

    // The parent retains and calls the dependency's actual registration.
    auto fn = std::make_shared<Scalar>();
    fn->info = std::make_shared<Capture>();
    fn->execute = [producer](Chunk &in, ExpressionState &state, Vector &out) {
        producer->execute(in, state, out);
        for (Index i = 0; i < in.count; ++i) out.get<Number>(i) *= 3;
    };
    schema.add(26, "cpp_consumer", std::move(fn));
    duckdb::Connection client(db);
    std::fprintf(stderr, "graph client %p\n", static_cast<void *>(client.context.get()));
    if (!std::strcmp(name, "cpppartial")) throw StartupError{};
    if (!std::strcmp(name, "cppguard")) throw std::runtime_error(guarded_query(db, client));
}
}

extern "C" __attribute__((visibility("default"))) void cpphooks_duckdb_cpp_init(void *loader) {
    auto &db = start(loader, "cpphooks");
    current_database(); // The host has a catalog before the first worker request.
    duckdb::ExtensionCallback::Register(duckdb::DBConfig::GetConfig(db), {std::make_shared<Hook>(db)});
    auto fn = std::make_shared<Scalar>();
    fn->info = std::make_shared<Capture>();
    fn->execute = [&db](Chunk &in, ExpressionState &, Vector &out) {
        for (Index i = 0; i < in.count; ++i) {
            auto n = in.columns.at(0).get<Number>(i);
            if (n == -45) {
                out.get<Number>(i) = switch_database();
                continue;
            }
            if (n == -44) {
                out.get<Number>(i) = private_rows(db);
                continue;
            }
            if (n == -43) check_recovery(db);
            if (n == -42 && !retained) {
                retained = std::make_unique<duckdb::Connection>(db);
                std::fprintf(stderr, "graph retained %p\n", static_cast<void *>(retained->context.get()));
            }
            out.get<Number>(i) = n + 7;
        }
    };
    Schema schema(loader, legacy);
    schema.add(26, "abs", std::make_shared<Scalar>(*fn));
    schema.add(26, "cpp_producer", std::move(fn));
    // The group must report a real missing callback against the dependency.
    schema.add(32, "cpp_missing_window", std::make_shared<Scalar>());
}

extern "C" __attribute__((visibility("default"))) void cppconsumer_duckdb_cpp_init(void *loader) {
    consume(loader, "cppconsumer");
}

extern "C" __attribute__((visibility("default"))) void cpppartial_duckdb_cpp_init(void *loader) {
    consume(loader, "cpppartial");
}

extern "C" __attribute__((visibility("default"))) void cpprejected_duckdb_cpp_init(void *loader) {
    consume(loader, "cpprejected");
}

extern "C" __attribute__((visibility("default"))) void cppguard_duckdb_cpp_init(void *loader) {
    consume(loader, "cppguard");
}

namespace {
struct SchemaInfo {
    char prefix[9]{};
    uint8_t kind = 2, conflict = 0;
    bool temporary = false, internal = true;
    char reserved[251]{};
    Names path{"cppschemas", ""};
    std::string empty;
    std::unordered_map<std::string, void *> options;
};
static_assert(offsetof(SchemaInfo, options) == 320);

// A package's own DuckSchemaEntry::AddEntry stores the function object
// in the catalog set, bypassing the virtual CreateFunction callback.
struct DirectFunction {
    virtual ~DirectFunction() { std::fputs("released direct function\n", stderr); }
    Index oid = 100;
    uint8_t kind = 26;
    void *set = nullptr;
    std::string name = "cpp_direct";
    bool deleted = false, temporary = false, internal = true;
    char reserved[317]{};
    std::string function = name;
    std::vector<std::shared_ptr<const void>> defs;
};
static_assert(sizeof(DirectFunction) == 440);

std::shared_ptr<Scalar> shifted(Number amount) {
    auto fn = std::make_shared<Scalar>();
    fn->execute = [amount](Chunk &in, ExpressionState &, Vector &out) {
        for (Index i = 0; i < in.count; ++i) out.get<Number>(i) = in.columns.at(0).get<Number>(i) + amount;
    };
    return fn;
}

template<typename T> T &field(void *base, size_t offset) {
    return *reinterpret_cast<T *>(static_cast<char *>(base) + offset);
}
}

extern "C" __attribute__((visibility("default"))) void cppschemas_duckdb_cpp_init(void *loader) {
    auto &db = start(loader, "cppschemas");
    Schema main(loader, legacy);
    auto *catalog = pointer(main.entry, 256);
    using CreateSchema = void *(*)(void *, Transaction, const SchemaInfo &);
    using Find = void *(*)(void *, Transaction, const Lookup &, uint8_t);
    auto create = field<CreateSchema>(pointer(catalog, 0), 8 * sizeof(void *));
    auto find = field<Find>(pointer(catalog, 0), 9 * sizeof(void *));
    SchemaInfo info;
    auto extension = main;
    extension.entry = create(catalog, {}, info);
    if (!extension.entry || extension.entry != find(catalog, {}, {2, {"system", "CppSchemas"}}, 0))
        throw std::runtime_error("missing extension schema");
    auto rejects = [&](const char *reason) {
        try {
            create(catalog, {}, info);
        } catch (const std::runtime_error &e) {
            if (std::strstr(e.what(), reason)) return;
            throw;
        }
        throw std::runtime_error("unexpected schema registration");
    };
    rejects("already exists");
    info.conflict = 1;
    if (create(catalog, {}, info)) throw std::runtime_error("duplicate schema not ignored");
    info.path = {"system", "cppschemas", "inner", ""};
    rejects("nested");
    info.path = {"system", "private_functions", ""};
    info.options.emplace("unsupported", nullptr);
    rejects("schema options");
    info.options.clear();
    auto hidden = main;
    hidden.entry = create(catalog, {}, info);
    auto *callbacks = pointer(&db, legacy ? 1600 : 1656);
    field<Names>(callbacks, 64).push_back("cppschemas");
    main.add(26, "cpp_shadow", shifted(1));
    extension.add(26, "cpp_shadow", shifted(2));
    extension.add(26, "cpp_visible", shifted(3));
    hidden.add(26, "cpp_hidden", shifted(4));
    auto late = shifted(6);
    late->execute = [create, catalog](Chunk &, ExpressionState &, Vector &) {
        SchemaInfo info;
        info.path = {"too_late", ""};
        create(catalog, {}, info);
        throw std::runtime_error("unexpected late registration");
    };
    main.add(26, "cpp_create_late", std::move(late));
    using Manager = void *(*)(void *);
    auto dependencies = field<Manager>(pointer(catalog, 0), (legacy ? 44 : 45) * sizeof(void *));
    auto *manager = dependencies(catalog);
    if (pointer(catalog, legacy ? 80 : 128) != manager || pointer(manager, 0) != catalog)
        throw std::runtime_error("wrong dependency catalog");
    auto *set = static_cast<char *>(main.entry) + 944;
    using Functions = std::map<std::string, std::unique_ptr<DirectFunction>>;
    auto direct = std::make_unique<DirectFunction>();
    direct->set = set;
    direct->defs.push_back(shifted(5));
    auto *raw = direct.get();
    {
        std::lock_guard<std::mutex> write(field<std::mutex>(catalog, legacy ? 88 : 136));
        std::lock_guard<std::mutex> read(field<std::mutex>(set, 8));
        field<Functions>(set, 56).emplace(raw->name, std::move(direct));
    }
    using Get = void *(*)(void *, Transaction, const Lookup &);
    auto get = field<Get>(pointer(main.entry, 0), (legacy ? 31 : 32) * sizeof(void *));
    if (get(main.entry, {}, {26, {"CPP_DIRECT"}}) != raw)
        throw std::runtime_error("direct entry not found");
    using Metrics = std::vector<std::array<std::string, 4>>;
    auto *metrics = pointer(&db, legacy ? 1832 : 1888);
    field<Metrics>(metrics, 48).push_back({"reads", "uint64", "records read", "rows"});

    duckdb::Connection client(db);
    auto *path = pointer(pointer(client.context.get(), legacy ? 552 : 576), 96);
    auto *last = static_cast<char *>(pointer(path, 16)) - (legacy ? 72 : 96);
    if (field<std::string>(last, 0) != "system" || field<std::string>(last, 32) != "cppschemas")
        throw std::runtime_error("missing client extension search path");
}
