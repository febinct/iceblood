// The runner copies this binary to distinct files so each package owns its
// static objects, registration captures and exception handling code.
#include "cpp_fixture.cpp"
#include "cpp_hooks.hpp"

namespace {
constexpr bool legacy = IB_DUCKDB_PATCH == 0;
const char *package_name = "unknown";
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
    package_name = name;
    auto &db = *static_cast<duckdb::DatabaseInstance *>(pointer(loader, 0));
    if (db.ExtensionIsLoaded(name)) throw std::runtime_error("prematurely loaded package");
    return db;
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
