// The runner copies this binary to distinct files so each package owns its
// static objects, registration captures and exception handling code.
#include "cpp_fixture.cpp"
#include "cpp_hooks.hpp"
#include <array>
#include <map>
#include <mutex>
#include <unordered_map>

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
std::string guarded_query(duckdb::DatabaseInstance &db, duckdb::Connection &connection) {
    using Shared = std::shared_ptr<void>;
    auto manager = static_cast<char *>(pointer(&db, legacy ? 1600 : 1656));
    auto owner = std::atomic_load(reinterpret_cast<Shared *>(manager + 48));
    auto &hooks = *reinterpret_cast<std::vector<Shared> *>(static_cast<char *>(owner.get()) + 232);
    auto guard = std::static_pointer_cast<duckdb::ExtensionCallback>(hooks.at(0));
    auto &client = *connection.context;
    guard->OnConnectionOpened(client);
    auto result = connection.Query("select 1");
    guard->OnConnectionClosed(client);
    if (!result || !result->HasError() || result->RowCount() || result->GetError() != private_error)
        throw std::runtime_error("expected a failed private query result");
    std::fprintf(stderr, "graph guarded %p\n", static_cast<void *>(&client));
    return result->GetError();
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
    duckdb::ExtensionCallback::Register(duckdb::DBConfig::GetConfig(db), {std::make_shared<Hook>(db)});
    auto fn = std::make_shared<Scalar>();
    fn->info = std::make_shared<Capture>();
    fn->execute = [&db](Chunk &in, ExpressionState &, Vector &out) {
        for (Index i = 0; i < in.count; ++i) {
            auto n = in.columns.at(0).get<Number>(i);
            if (n == -43) check_recovery(db);
            if (n == -42 && !retained) {
                retained = std::make_unique<duckdb::Connection>(db);
                std::fprintf(stderr, "graph retained %p\n", static_cast<void *>(retained->context.get()));
            }
            out.get<Number>(i) = n + 7;
        }
    };
    Schema(loader, legacy).add(26, "cpp_producer", std::move(fn));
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
