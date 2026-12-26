// Exercise registration through the public entry point with the package ABI.
#include "catalog.hpp"
#include "context.hpp"
#include "types.hpp"
#include <atomic>
#include <cassert>
#include <mutex>
#include <unordered_map>

using namespace ibcpp;
namespace {
struct Transaction { uint64_t fields[5]; };
struct Lookup { uint8_t kind = 2; std::vector<std::string> path; };
struct CreateType {
    char prefix[9]{};
    uint8_t kind = 8;
    char other[254]{};
    std::vector<std::string> path{"main", "custom"};
};
static_assert(offsetof(CreateType, path) == 264);

template<class T> T method(void *object, size_t slot) {
    return at<T>(at<void *>(object), slot * sizeof(void *));
}

template<class F> void fails(F &&fn, const char *reason) {
    try {
        fn();
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), reason));
        return;
    }
    assert(false);
}

int destroyed;
struct ProviderInfo {
    virtual ~ProviderInfo() { ++destroyed; }
};
struct Provider {
    void (*bind)();
    std::unique_ptr<ProviderInfo> info;
};

using Definitions = std::vector<std::shared_ptr<const void>>;
struct Registration {
    char prefix[9]{};
    uint8_t kind = 26, conflict = 0;
    char other[253]{};
    std::vector<std::string> path{"main", "test_conflict"};
    std::string blank, alias;
    std::vector<std::string> descriptions;
    std::string name;
    Definitions defs;
};
struct Param {
    std::string name;
    LogicalType type;
    std::shared_ptr<void> value;
    uint8_t kind;
};
struct Definition {
    char prefix[128]{};
    std::vector<Param> parameters;
};
static_assert(offsetof(Registration, defs) == 408 && sizeof(Param) == 64);

template<bool patch> void conflicts(void *schema) {
    using Create = void *(*)(void *, Transaction, Registration &);
    using Get = void *(*)(void *, Transaction, const Lookup &);
    auto create = method<Create>(schema, patch ? 22 : 21);
    auto table = method<Create>(schema, patch ? 26 : 25);
    auto get = method<Get>(schema, patch ? 32 : 31);
    Registration info;
    auto *metric = get(schema, {}, {26, {"array_distance"}});
    assert(metric && metric == get(schema, {}, {26, {"ARRAY_DISTANCE"}}));
    assert(!get(schema, {}, {25, {"array_distance"}}));
    info.alias = "source_function";
    auto a = std::make_shared<Definition>();
    auto b = std::make_shared<Definition>();
    auto c = std::make_shared<Definition>();
    auto d = std::make_shared<Definition>();
    a->parameters = {{"", {}, {}, 0}, {"x", {}, {}, 3}, {"y", {}, {}, 3}};
    b->parameters = {{"arg", {}, {}, 1}, {"Y", {}, {}, 3}, {"x", {}, {}, 3}};
    info.defs = {a};
    auto *first = create(schema, {}, info);
    assert(first && at<std::string>(first, 328) == "source_function");
    info.path.back() = "Test_Conflict";
    info.defs = {b};
    fails([&] { create(schema, {}, info); }, "already exists");
    info.conflict = 1; // IGNORE
    assert(!create(schema, {}, info));
    assert(at<Definitions>(first, 416) == Definitions{a});
    info.conflict = 3; // ALTER
    info.defs = {b, c};
    assert(!create(schema, {}, info));
    auto *updated = get(schema, {}, {26, info.path});
    assert(updated && at<Definitions>(updated, 416) == info.defs);
    info.conflict = 2; // REPLACE
    info.defs = {d};
    auto *replacement = create(schema, {}, info);
    assert(replacement && replacement != updated && at<Definitions>(replacement, 416) == info.defs);
    assert(get(schema, {}, {26, info.path}) == replacement);
    assert(at<Definitions>(updated, 416).size() == 2);

    // Aggregates share scalar names. Table functions have their own set.
    info.kind = 27;
    fails([&] { create(schema, {}, info); }, "conflicting");
    info.kind = 25;
    info.conflict = 0;
    info.defs = {a};
    auto *tbl = table(schema, {}, info);
    assert(tbl);
    info.conflict = 3;
    info.defs = {c, b};
    fails([&] { create(schema, {}, info); }, "overload already exists");
    assert(at<Definitions>(tbl, 416) == Definitions{a});
    info.defs = {c};
    assert(!table(schema, {}, info));
    assert(at<Definitions>(tbl, 416) == Definitions{a});
    assert(!create(schema, {}, info));
    assert((at<Definitions>(tbl, 416) == Definitions{a, c}));
    // The scalar and table share a name, so neither is exported to SQL.
}

using Keys = std::unordered_map<std::string, uint64_t>;
void *cache(void *db, bool patch) { return at<void *>(db, patch ? 1896 : 1840); }

template<bool patch> void install(void *loader) {
    assert(at<std::string>(loader, 8) == "catalog_test");
    assert(at<std::string>(loader, 104) == "main");
    auto *db = at<void *>(loader);
    assert(at<std::weak_ptr<void>>(db).lock().get() == db);
    auto *manager = at<void *>(db, patch ? 1712 : 1656);
    auto *system = at<void *>(manager, 8);
    auto *catalog = at<void *>(system, 392);
    assert(method<std::string (*)(void *)>(catalog, 7)(catalog) == "iceblood");
    assert(at<void *>(catalog, 8) == system && at<void *>(system, 272) == db);

    using Find = void *(*)(void *, Transaction, const Lookup &, uint8_t);
    auto find = method<Find>(catalog, 9);
    auto *schema = find(catalog, {}, {2, {"MaIn"}}, 0);
    assert(schema && at<void *>(schema, 256) == catalog);
    assert(at<void *>(system, 400));
    using Rule = uint8_t (*)(void *, uint8_t);
    fails([&] { method<Rule>(catalog, patch ? 43 : 42)(catalog, 1); }, "user catalog lookup");
    conflicts<patch>(schema);
    assert(!find(catalog, {}, {2, {"other"}}, 1));
    fails([&] { find(catalog, {}, {2, {"other"}}, 0); }, "schema");
    fails([&] { find(catalog, {}, {26, {"main"}}, 0); }, "invalid");

    // The caller gets no catalog entry for a skipped custom type.
    CreateType type;
    using Create = void *(*)(void *, Transaction, CreateType &);
    auto create_type = method<Create>(schema, patch ? 31 : 30);
    assert(!create_type(schema, {}, type));

    struct Setting { bool changed; Value value; };
    auto &settings = at<std::vector<Setting>>(db, patch ? 1336 : 1280);
    for (auto i : {16, 17}) {
        const auto &s = settings.at(i);
        assert(s.changed && !s.value.is_null && s.value.type.id() == 10 && s.value.data.lo == 0);
    }
    auto *files = at<void *>(db, patch ? 1864 : 1808);
    auto *local = at<void *>(db, patch ? 1872 : 1816);
    assert(files && local && files != local && files != at<void *>(db, 88));

    auto *buffers = at<std::shared_ptr<void>>(db, patch ? 1696 : 1640).get();
    auto *external = cache(db, patch);
    assert(external && at<void *>(external) == buffers);
    {
        std::lock_guard<std::mutex> guard(at<std::mutex>(external, 80));
        assert(!at<std::atomic<bool>>(external, 8) && at<std::atomic<uint64_t>>(external, 16) == 0);
        assert(at<Keys>(external, 24).empty());
        at<Keys>(external, 24).emplace("file", 1);
    }
    auto *heap = method<Allocator *(*)(void *)>(buffers, 23)(buffers);
    auto *bytes = heap->allocate(heap->private_data, 32);
    assert(bytes);
    heap->free(heap->private_data, bytes, 32);
    assert(method<void *(*)(void *)>(buffers, 38)(buffers) == db);
    fails([&] { method<void (*)(void *)>(buffers, 36)(buffers); }, "buffer management");

    auto *provider = at<std::shared_ptr<void>>(db, patch ? 1680 : 1624).get();
    assert(!method<bool (*)(void *)>(provider, 3)(provider));
    using Open = void *(*)(void *, const std::string &, const std::string &);
    fails([&] { method<Open>(provider, 5)(provider, "", ""); }, "nested extension loading");

    // Package code constructs its own connections through this callback
    // before registering them in the database's connection manager.
    auto *callbacks = at<void *>(db, patch ? 1656 : 1600);
    auto *registry = at<std::shared_ptr<void>>(callbacks, 48).get();
    auto *guard = at<std::vector<std::shared_ptr<void>>>(registry, 232).at(0).get();
    using Opened = void (*)(void *, void *);
    fails([&] { method<Opened>(guard, 2)(guard, nullptr); }, "nested DuckDB connections");

    // A provider can outlive the temporary loader, including on an exception.
    auto *types = at<void *>(db, patch ? 1632 : 1576);
    auto *casts = at<void *>(types, 8);
    at<std::vector<Provider>>(casts, 24).push_back({nullptr, std::make_unique<ProviderInfo>()});
    if (!patch) throw std::runtime_error("entry point failed");
}

void check(bool patch) {
    int before = destroyed;
    std::weak_ptr<void> owner, files;
    {
        Module m;
        m.name = "catalog_test";
        m.version = patch ? "v2.0.1" : "v2.0.0";
        if (patch) {
            load_catalog(m, install<true>);
            auto *manager = at<void *>(m.db, 1712);
            auto *catalog = at<void *>(at<void *>(manager, 8), 392);
            using Find = void *(*)(void *, Transaction, const Lookup &, uint8_t);
            auto *schema = method<Find>(catalog, 9)(catalog, {}, {2, {"main"}}, 0);
            using Add = void *(*)(void *, Transaction, Registration &);
            Registration late;
            fails([&] { method<Add>(schema, 22)(schema, {}, late); }, "read-only");
        }
        else fails([&] { load_catalog(m, install<false>); }, "entry point failed");
        assert(m.db && m.functions.empty() && destroyed == before);
        assert(m.files && at<void *>(m.db, 88) == m.files.get());
        assert(at<Keys>(cache(m.db, patch), 24).at("file") == 1);
        files = m.files;
        owner = m.catalog;
        assert(!owner.expired());
    }
    assert(owner.expired() && files.expired() && destroyed == before + 1);
}
}

int main() {
    check(false);
    check(true);
    Module unsupported;
    unsupported.version = "v2.1.0";
    fails([&] { load_catalog(unsupported, install<true>); }, "unsupported");
    assert(!unsupported.db);
}
