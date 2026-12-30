// Exercise registration through the public entry point with the package ABI.
#include "catalog.hpp"
#include "aggregates.hpp"
#include "catalog_relations.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include "wire.hpp"
#include <functional>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>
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
    std::string padding;
    LogicalType type;
    void *query = nullptr;
    TypeConstructors constructors;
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
    char padding[5]{};
    std::string extension;
    char other[216]{};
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
    std::shared_ptr<void> options;
    LogicalType result;
    void (*callbacks[40])(){};
};
static_assert(offsetof(Registration, defs) == 408 && sizeof(Param) == 64);
static_assert(offsetof(Definition, callbacks) == 176);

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
    // Registration only. These callbacks must be present for publication.
    auto usable = std::make_shared<Definition>();
    auto callback = +[] {};
    usable->callbacks[0] = callback;
    usable->callbacks[5] = callback;

    // Expressions and FROM can resolve the same name independently.
    // Keep the nested result signature of the scalar overload.
    Module types;
    d->result = make_type(types, types.shape(IB_LIST, {{"", IB_INTEGER}}));
    d->callbacks[7] = callback; // Scalar bind
    info.defs = {usable};
    info.conflict = 2;
    assert(table(schema, {}, info));

    // A skipped scalar sharing a table name must not hide its sibling.
    info.conflict = 0;
    info.kind = 26;
    info.path.back() = "only_table";
    info.defs = {a};
    assert(create(schema, {}, info));
    info.kind = 25;
    info.defs = {usable};
    info.path.back() = "ONLY_TABLE";
    assert(table(schema, {}, info));
    // Reverse order, with a skipped table and a usable scalar.
    info.path.back() = "only_scalar";
    info.defs = {a};
    assert(table(schema, {}, info));
    info.kind = 26;
    auto scalar = std::make_shared<Definition>();
    scalar->result = make_type(types, IB_INTEGER);
    scalar->callbacks[7] = callback;
    info.defs = {scalar};
    assert(create(schema, {}, info));

    // Only the host knows the complete set of built-ins in each namespace.
    // All five callbacks must reach its resolver.
    for (auto name : {"Current_Query", "stem", "sum_no_overflow", "parquet_metadata", "read_json_objects_auto"}) {
        info.path.back() = name;
        assert(create(schema, {}, info));
    }
}

// A dependency can supply a declaration that a later package looks up
// through the shared scalar/aggregate/window namespace. Only the final
// scalar and table sets are eligible for publication.
template<bool patch> void declarations(void *loader) {
    auto *db = at<void *>(loader);
    auto &module = connection_module(db);
    auto *manager = at<void *>(db, patch ? 1712 : 1656);
    auto *catalog = at<void *>(at<void *>(manager, 8), 392);
    using Find = void *(*)(void *, Transaction, const Lookup &, uint8_t);
    auto *schema = method<Find>(catalog, 9)(catalog, {}, {2, {"main"}}, 0);
    using Create = void *(*)(void *, Transaction, Registration &);
    using Get = void *(*)(void *, Transaction, const Lookup &);
    auto create = method<Create>(schema, patch ? 22 : 21);
    auto get = method<Get>(schema, patch ? 32 : 31);
    Registration info;
    info.path.back() = "window_and_table";
    info.kind = 32;
    if (module.loading_dependency) {
        // The system reader already exists before the first package loads.
        Registration duplicate;
        duplicate.kind = 25;
        duplicate.path.back() = "Read_CSV";
        auto *reader = get(schema, {}, {25, duplicate.path});
        assert(reader && !get(schema, {}, {26, duplicate.path}));
        duplicate.defs = at<Definitions>(reader, 416);
        fails([&] { create(schema, {}, duplicate); }, "already exists");

        info.defs = {std::shared_ptr<Definition>(new Definition, [db](Definition *def) {
            // This catalog-only overload dies during graph teardown.
            auto *extensions = at<Extensions *>(db, patch ? 1760 : 1704);
            assert(extensions->is_loaded("dependency") && extensions->is_loaded("parent"));
            delete def;
        })};
        auto *entry = create(schema, {}, info);
        assert(entry && at<uint8_t>(entry, 16) == 32);
        assert(get(schema, {}, {32, info.path}) == entry);
        assert(!get(schema, {}, {25, info.path}));
        info.path.back() = "parent_replaces";
        info.kind = 26;
        auto def = std::make_shared<Definition>();
        def->result = make_type(module, IB_BIGINT);
        def->callbacks[7] = +[] {};
        info.defs = {def};
        assert(create(schema, {}, info));
        return;
    }
    auto *window = get(schema, {}, {26, {"WINDOW_AND_TABLE"}});
    assert(window && at<uint8_t>(window, 16) == 32 && at<Definitions>(window, 416).size() == 1);
    assert(at<std::string>(window, 72) == "dependency");
    using Visit = std::function<void(char &)>;
    int count = 0;
    method<void (*)(void *, uint8_t, const Visit &)>(schema, 19)(schema, 26, [&](char &e) {
        if (&e == window) ++count;
    });
    assert(count == 1);
    info.kind = 26;
    info.conflict = 3;
    fails([&] { create(schema, {}, info); }, "conflicting");
    info.kind = 25;
    auto table = std::make_shared<Definition>();
    table->callbacks[0] = table->callbacks[5] = +[] {};
    info.defs = {table};
    assert(create(schema, {}, info));
    info.kind = 26;
    info.path.back() = "parent_replaces";
    auto def = std::make_shared<Definition>();
    def->result = make_type(module, IB_INTEGER);
    def->callbacks[7] = +[] {};
    info.defs = {def};
    assert(!create(schema, {}, info));
    assert(at<Definitions>(get(schema, {}, {26, info.path}), 416) == info.defs);

    // A library can invoke another loader with its own registered name.
    info.path.back() = "linked_value";
    info.extension = "linked";
    // Reuse the same definition under a different name and owner.
    auto *linked = create(schema, {}, info);
    assert(linked && at<std::string>(linked, 72) == "linked");

    auto *minus = get(schema, {}, {26, {"-"}});
    assert(minus && !get(schema, {}, {25, {"-"}}));
    assert(!get(schema, {}, {26, {"unknown_operator"}}));
    at<Definitions>(minus, 416).push_back(def);
    assert(at<Definitions>(get(schema, {}, {26, {"-"}}), 416) == Definitions{def});
    auto text = make_type(module, IB_VARCHAR);
    for (auto name : {"STRPTIME", "Try_Strptime"}) {
        auto *parse = get(schema, {}, {26, {name}});
        assert(parse && !get(schema, {}, {25, {name}}));
        auto &defs = at<Definitions>(parse, 416);
        assert(defs.size() == 2);
        for (size_t i = 0; i < defs.size(); ++i) {
            auto *raw = defs[i].get();
            const auto &params = at<std::vector<Param>>(raw, 128);
            assert(params.size() == 2 && params[0].type == text);
            if (i) assert(params[1].type.id() == 101 && params[1].type.child() == text);
            else assert(params[1].type == text);
            assert(at<LogicalType>(raw, 168) == make_type(module, IB_TIMESTAMP));
            assert(!at<std::function<void()>>(raw, 184) && !at<void *>(raw, 232));
        }
        defs[0] = def;
    }
}

template<bool patch> void shared_catalog() {
    Module m;
    m.version = patch ? "v2.0.1" : "v2.0.0";
    m.name = "dependency";
    m.loading_dependency = true;
    load_catalog(m, declarations<patch>);
    auto *db = m.db;
    assert(db && m.functions.empty());
    fails([&] { load_catalog(m, declarations<patch>); }, "already loaded");
    m.name = "parent";
    m.loading_dependency = false;
    load_catalog(m, declarations<patch>);
    assert(m.db == db && m.functions.size() == 6 && m.shapes.empty());
    assert(m.functions[0]->name == "parent_replaces" && m.functions[0]->desc.result == IB_INTEGER);
    assert(m.functions[1]->name == "window_and_table" && m.functions[1]->desc.kind == IB_TABLE);
    assert(!(m.functions[0]->desc.flags & IB_REGISTRATION_OWNER));
    assert(m.functions[2]->name == "linked_value" && (m.functions[2]->desc.flags & IB_REGISTRATION_OWNER));
    assert(!std::strcmp(m.functions[2]->desc.name, "linked:linked_value"));
    // The parent appended this symbolic overload to a host declaration.
    assert(m.functions[3]->name == "-" && m.functions[3]->desc.result == IB_INTEGER);
    assert(!(m.functions[3]->desc.flags & IB_REGISTRATION_OWNER));
    assert(m.functions[4]->name == "strptime" && m.functions[4]->desc.result == IB_INTEGER);
    assert(m.functions[5]->name == "try_strptime" && m.functions[5]->desc.result == IB_INTEGER);
    fails([&] { load_catalog(m, declarations<patch>); }, "read-only");
}

template<bool patch> void copy_aggregates(void *loader) {
    auto *db = at<void *>(loader);
    auto &module = connection_module(db);
    auto *manager = at<void *>(db, patch ? 1712 : 1656);
    auto *catalog = at<void *>(at<void *>(manager, 8), 392);
    using Find = void *(*)(void *, Transaction, const Lookup &, uint8_t);
    auto *schema = method<Find>(catalog, 9)(catalog, {}, {2, {"main"}}, 0);
    using Create = void *(*)(void *, Transaction, Registration &);
    using Get = void *(*)(void *, Transaction, const Lookup &);
    auto create = method<Create>(schema, patch ? 22 : 21);
    auto get = method<Get>(schema, patch ? 32 : 31);

    // Like core_functions, register SUM with both an existing signature and
    // an additional overload. Leave other host signatures for lookup only.
    auto *sum = get(schema, {}, {26, {"SUM"}});
    assert(sum && sum == get(schema, {}, {27, {"sum"}}));
    auto &overloads = at<Definitions>(sum, 416);
    Registration totals;
    totals.kind = 27;
    totals.conflict = 3;
    totals.path.back() = "sum";
    totals.defs = {aggregate_definitions("sum").back(), aggregate_definitions("count_star").front()};
    if (module.loading_dependency) {
        auto original = overloads;
        assert(original.size() == 7);
        totals.defs.push_back(aggregate_definitions("sum").back());
        fails([&] { create(schema, {}, totals); }, "overload already exists");
        assert(overloads == original && at<std::string>(sum, 72).empty());
        totals.defs.pop_back();
        assert(!create(schema, {}, totals));
        original.back() = totals.defs.front();
        original.push_back(totals.defs.back());
        assert(overloads == original);
    } else {
        auto before = overloads;
        fails([&] { create(schema, {}, totals); }, "cannot alter");
        totals.conflict = 0;
        fails([&] { create(schema, {}, totals); }, "already exists");
        assert(overloads == before);
    }
    assert(at<std::string>(sum, 72) == "dep" && overloads.size() == 8);

    for (std::string name : {"max", "min", "any_value"}) {
        auto source = module.loading_dependency ? name : "dep_" + name;
        auto *entry = get(schema, {}, {26, {source}});
        assert(entry && at<uint8_t>(entry, 16) == 27 && entry == get(schema, {}, {27, {source}}));
        assert(!get(schema, {}, {25, {source}}));
        assert(at<std::string>(entry, 72) == (module.loading_dependency ? "" : "dep"));
        Registration info;
        info.kind = 27;
        info.path.back() = module.name + "_" + name;
        info.defs = at<Definitions>(entry, 416);
        assert(info.defs.size() == 2 && create(schema, {}, info));
        if (!module.loading_dependency && name == "max") {
            // A separate qualified overload must not collide with the
            // engine fallback. Only the first package may register it.
            info.path.back() = "max";
            auto *owned = create(schema, {}, info);
            assert(owned && at<std::string>(owned, 72) == "parent");
            fails([&] { create(schema, {}, info); }, "already exists");
        }
    }
}

template<bool patch> void aggregate_catalog() {
    Module m;
    m.version = patch ? "v2.0.1" : "v2.0.0";
    m.name = "dep";
    m.loading_dependency = true;
    load_catalog(m, copy_aggregates<patch>);
    assert(m.functions.empty());
    m.name = "parent";
    m.loading_dependency = false;
    load_catalog(m, copy_aggregates<patch>);
    assert(m.functions.size() == 16);
    int executed = 0, totals = 0;
    for (const auto &fn : m.functions) {
        const auto &f = fn->desc;
        if (fn->name == "sum") {
            assert(f.kind == IB_AGGREGATE && f.flags & IB_REGISTRATION_OWNER);
            assert(!std::strcmp(f.name, "dep:sum") && (f.flags & IB_QUALIFY_ON_CONFLICT));
            assert(!f.argc || (f.argc == 1 && f.args[0] == IB_DOUBLE));
            ++totals;
            continue;
        }
        const bool dependency = fn->name.find("dep_") == 0;
        assert(f.kind == IB_AGGREGATE && f.flags & IB_RESOLVE_SCALAR);
        assert(bool(f.flags & IB_REGISTRATION_OWNER) == dependency);
        assert(f.name == (dependency ? "dep:" : "") + fn->name);
        if (fn->name == "max") {
            assert(f.flags & IB_QUALIFY_ON_CONFLICT);
            continue;
        }
        if (f.argc != 1 || f.args[0] != IB_ANY) continue;
        // Keep both groups alive through combine. Ignore NULLs and compare
        // signed INTEGERs at their real width, including negative values.
        ib_call_with_types frame{};
        auto &call = frame.base;
        char error[IB_ERROR_SIZE]{};
        int64_t data[]{17, 2, -7}, answer = 0;
        uint8_t valid[]{0, 1, 1}, present = 0;
        ib_vector arg{IB_INTEGER, data, valid}, out{IB_INTEGER, &answer, &present};
        call.error = error;
        call.user = fn.get();
        call.argc = frame.present = 1;
        call.args = &arg;
        std::vector<std::max_align_t> left(1 + f.state_size / sizeof(std::max_align_t)), right(left.size());
        call.state = left.data();
        assert(f.init(&call));
        call.count = 3;
        assert(f.update(&call));
        call.state = right.data();
        assert(f.init(&call));
        valid[0] = 1;
        assert(f.update(&call));
        call.state = left.data();
        call.other = right.data();
        assert(f.combine(&call));
        call.other = nullptr;
        call.count = 1;
        call.out = &out;
        assert(f.finalize(&call) && present);
        assert(answer == (fn->name.find("_max") != std::string::npos ? 17 :
                          fn->name.find("_min") != std::string::npos ? -7 : 2));
        if (call.release) call.release(call.owner);
        assert(f.destroy(&call));
        call.state = right.data();
        assert(f.destroy(&call));
        ++executed;
    }
    assert(executed == 6 && totals == 2);
}

int live_coordinates;
struct Coordinate {
    virtual ~Coordinate() { --live_coordinates; }
    uint64_t oid = 1;
    uint8_t kind = 10;
    void *set = nullptr;
    std::string name;
    bool flags[3]{};
    std::string extension;
    uint64_t timestamp = 1;

    explicit Coordinate(std::string name) : name(std::move(name)) { ++live_coordinates; }
};

struct Generator {
    virtual ~Generator() = default;
    void *catalog;
    std::atomic<bool> complete{false};
    int calls = 0;
    virtual std::unique_ptr<Coordinate> by_client(void *, const std::string &) { assert(false); return {}; }
    virtual std::unique_ptr<Coordinate> by_transaction(Transaction, const std::string &name) {
        ++calls;
        if (name == "unknown") return {};
        return std::make_unique<Coordinate>(name);
    }
    virtual std::vector<std::string> names() { return {"EPSG:3857", "EPSG:4326"}; }
    virtual bool serialized() const { return false; }
};

template<bool patch> void coordinates(void *schema) {
    // Match a statically linked SetDefaultGenerator on the eleventh set.
    auto *set = static_cast<char *>(schema) + 1392;
    auto *source = new Generator;
    source->catalog = at<void *>(set);
    assert(source->catalog == at<void *>(schema, 256));
    {
        std::lock_guard<std::mutex> lock(at<std::mutex>(set, 8));
        at<std::unique_ptr<Generator>>(set, 104).reset(source);
    }
    using Get = void *(*)(void *, Transaction, const Lookup &);
    auto get = method<Get>(schema, patch ? 32 : 31);
    assert(!get(schema, {}, {10, {"unknown"}}));
    auto *entry = static_cast<Coordinate *>(get(schema, {}, {10, {"EPSG:4326"}}));
    assert(entry && entry->set == set && !entry->timestamp);
    assert(get(schema, {}, {10, {"epsg:4326"}}) == entry);
    assert(source->calls == 2 && live_coordinates == 1);
    using Visit = std::function<void(Coordinate &)>;
    std::vector<std::string> names;
    method<void (*)(void *, Transaction, uint8_t, const Visit &)>(schema, 18)(schema, {}, 10,
        [&](Coordinate &entry) { names.push_back(entry.name); });
    assert((names == std::vector<std::string>{"EPSG:3857", "EPSG:4326"}));
    assert(source->complete && live_coordinates == 2);
    assert(!get(schema, {}, {10, {"absent"}}) && source->calls == 3);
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
    assert(method<Rule>(catalog, patch ? 43 : 42)(catalog, 1) == 0);
    conflicts<patch>(schema);
    coordinates<patch>(schema);
    assert(!find(catalog, {}, {2, {"other"}}, 1));
    fails([&] { find(catalog, {}, {2, {"other"}}, 0); }, "schema");
    fails([&] { find(catalog, {}, {26, {"main"}}, 0); }, "invalid");

    // The caller gets no catalog entry for a skipped custom type.
    CreateType type;
    using Create = void *(*)(void *, Transaction, CreateType &);
    auto create_type = method<Create>(schema, patch ? 31 : 30);
    assert(!create_type(schema, {}, type));
    auto &module = connection_module(db);
    assert(!registered_type(module, "custom"));
    using Collation = std::vector<std::string> (*)(void *, const LogicalType &, int);
    auto *collations = at<std::vector<Collation> *>(db, patch ? 1640 : 1584);
    assert(collations && collations->size() == 1);
    assert(collations->front()(nullptr, make_type(module, IB_INTEGER), 0).empty());
    assert(collations->front()(nullptr, make_type(module, IB_VARCHAR), 0).empty());
    assert(collations->front()(nullptr, make_type(module, IB_INTERVAL), 0) ==
           std::vector<std::string>{"normalized_interval"});
    type.type = make_type(module, IB_INTEGER);
    assert(create_type(schema, {}, type));
    auto *original = registered_type(module, "CUSTOM");
    assert(original && *original == type.type);
    type.type = make_type(module, IB_BIGINT);
    at<uint8_t>(&type, 10) = 2; // REPLACE
    assert(create_type(schema, {}, type));
    assert(*registered_type(module, "custom") == type.type && original->id() == 13);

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
    assert(method<uint64_t (*)(void *)>(buffers, 14)(buffers) == (uint64_t{1} << 30));
    auto *scheduler = at<void *>(db, patch ? 1736 : 1680);
    assert(at<void *>(scheduler) == db);
    // Cleanup must not request background threads in either pool.
    for (size_t offset : {56, 64}) assert(at<std::atomic<uint64_t>>(at<void *>(scheduler, offset), 64) == 0);
    assert(at<std::atomic<uint64_t>>(at<void *>(scheduler, 56), 72) == 1);
    assert(at<std::atomic<uint64_t>>(at<void *>(scheduler, 64), 72) == 0);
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
    fails([&] { method<void (*)(void *)>(buffers, 39)(buffers); }, "buffer management");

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
    using Parse = LogicalType (*)(const std::string &, void *);
    auto parse = at<Parse>(types);
    assert(parse("bigINT", nullptr).id() == 14);
    assert(parse(" TIMESTAMP WITH TIME ZONE ", nullptr).id() == 32);
    assert(parse("int []", nullptr).child().id() == 13);
    assert(parse("Decimal(18, 4)[][]", nullptr).child().child() == make_type(Module{}, IB_DECIMAL(18, 4)));
    fails([&] { parse("decimal(12,13)", nullptr); }, "unsupported");
    fails([&] { parse("decimal()", nullptr); }, "modifier");
    fails([&] { parse("int); drop table t; --", nullptr); }, "unsupported");
    at<std::vector<Provider>>(casts, 24).push_back({nullptr, std::make_unique<ProviderInfo>()});
    if (!patch) throw std::runtime_error("entry point failed");
}

// Exercise the actual request protocol with one schema, one table and a
// view. This unit fixture also covers quoted names, 2.0.0's different slots,
// repeated lookups and a host error during lazy column discovery.
struct Metadata {
    uint8_t valid[3]{1, 1, 1};
    ib_string db[3]{{"Warehouse", 9}, {"Warehouse", 9}, {"Other", 5}};
    ib_string spaces[3]{{"Sales", 5}, {"Sales", 5}, {"private", 7}};
    ib_string names[3]{{"in\"voices", 9}, {"latest", 6}, {"wrong", 5}};
    ib_string kinds[3]{{"BASE TABLE", 10}, {"VIEW", 4}, {"BASE TABLE", 10}};
    ib_field fields[4]{{"db", IB_VARCHAR}, {"schema", IB_VARCHAR}, {"name", IB_VARCHAR}, {"type", IB_VARCHAR}};
    ib_vector data[4]{{IB_VARCHAR, db, valid}, {IB_VARCHAR, spaces, valid},
                      {IB_VARCHAR, names, valid}, {IB_VARCHAR, kinds, valid}};
    ib_field columns[2]{{"Number", IB_BIGINT}, {"customer", IB_VARCHAR}};
    ib_vector empty[2]{{IB_BIGINT, nullptr, nullptr}, {IB_VARCHAR, nullptr, nullptr}};
    ib_field token_field{"token", IB_VARCHAR};
    ib_string token{"first", 5};
    ib_vector token_data{IB_VARCHAR, &token, valid};
    std::atomic<bool> replaced{false}, changed{false};
    static constexpr size_t rows = 2049;
    int64_t numbers[rows]{};
    ib_string customers[rows]{};
    uint8_t present[rows]{}, populated[rows]{};
    ib_field selected[3]{{"c0", IB_VARCHAR}, {"c1", IB_BIGINT}, {"c2", IB_VARCHAR}};
    ib_vector values[3]{{IB_VARCHAR, customers, populated}, {IB_BIGINT, numbers, present},
                        {IB_VARCHAR, customers, populated}};
    int scans = 0;

    Metadata() {
        for (size_t i = 0; i < rows; ++i) {
            numbers[i] = i + 8;
            present[i] = 1;
        }
        customers[rows - 1] = {"long customer name", 18};
        populated[rows - 1] = 1;
    }

    static int32_t query(void *self, const char *sql, uint64_t length, ib_query_result *result, char *error) {
        auto &m = *static_cast<Metadata *>(self);
        std::string text(sql, length);
        if (text.find("from information_schema.schemata") != std::string::npos) {
            *result = {1, {2, m.fields, 0, nullptr}, m.data, nullptr, nullptr};
        } else if (text.find("from information_schema.tables") != std::string::npos) {
            *result = {3, {4, m.fields, 0, nullptr}, m.data, nullptr, nullptr};
        } else if (text.find("iceblood_relation_identity") != std::string::npos) {
            assert(text.find("'Warehouse'") != std::string::npos && text.find("'Sales'") != std::string::npos);
            assert(text.find(R"('in"voices')") != std::string::npos);
            if (m.replaced) m.token = {"second", 6};
            *result = {1, {1, &m.token_field, 0, nullptr}, &m.token_data, nullptr, nullptr};
        } else if (text == R"(select "customer" as c0, "Number" as c1, "customer" as c2 from "Warehouse"."Sales"."in""voices" where "Number" is not null and "Number" > 7)") {
            ++m.scans;
            if (m.changed) m.selected[0].name = "unexpected";
            *result = {rows, {3, m.selected, 0, nullptr}, m.values, nullptr, nullptr};
        } else if (text == R"(select * from "Warehouse"."Sales"."in""voices" limit 0)") {
            *result = {0, {2, m.columns, 0, nullptr}, m.empty, nullptr, nullptr};
        } else {
            assert(text == R"(select * from "Warehouse"."Sales"."latest" limit 0)");
            std::strcpy(error, "view is invalid");
            return 0;
        }
        return 1;
    }
};

struct Qualified {
    uint8_t kind;
    std::vector<std::string> path;
    std::string empty{};
    void *at_clause = nullptr;
};
struct Result {
    void *schema, *entry;
    bool error;
    uint8_t kind;
    std::string message, formatted;
    std::unordered_map<std::string, std::string> extra;
};

// The public logical-get and bound-expression layouts are verified with
// the release headers in cpp_layout.cpp. The callback owns erased filters.
struct ScanGet {
    uint8_t prefix[8]{}, kind = 25, header[95]{};
    uint64_t table = 0;
    uint8_t function[488]{};
    duckdb::FunctionData *bind;
    uint8_t remaining[584]{};
    std::vector<tables::ColumnIndex> columns{tables::ColumnIndex(1), tables::ColumnIndex(0)};
};
static_assert(offsetof(ScanGet, bind) == 600 && offsetof(ScanGet, columns) == 1192);

struct Condition {
    virtual ~Condition() = default;
    uint8_t type, kind;
    std::string alias;
    uint64_t location = 0;
    LogicalType result;
    void *stats = nullptr;
    Condition(uint8_t type, uint8_t kind, const Module &m) : type(type), kind(kind), result(make_type(m, IB_BOOL)) {}
};

struct Compare : Condition {
    uint8_t function[400]{};
    duckdb::TableFunction::Expressions args;
    void *bind = nullptr;
    explicit Compare(const Module &m) : Condition(28, 33, m) {}
};
struct NotNull : Condition {
    duckdb::TableFunction::Expressions args;
    explicit NotNull(const Module &m) : Condition(15, 34, m) {}
};
static_assert(sizeof(Compare) == 504 && sizeof(NotNull) == 96);

void catalog_scan(Module &m, void *client, duckdb::TableCatalogEntry &table, const Qualified &path, Metadata &host) {
    std::unique_ptr<duckdb::FunctionData> bind, other;
    auto fn = table.GetScanFunction(client, bind, &path);
    auto declaration = table.GetScanFunction(client, other);
    assert(fn.projection_pushdown && !fn.filter_pushdown && fn.get_table_entry(bind.get()) == &table);
    assert(declaration.get_table_entry(other.get()) == &table && other->Equals(*bind));
    assert(!bind->SupportStatementCache() && !table.HasGeneratedColumns() && !table.GetStatistics(client, 0));
    assert(table.GetVirtualColumns().empty() && table.GetRowIdColumns().empty());
    auto copy = bind->Copy();
    assert(copy->Equals(*bind));
    ScanGet get;
    get.bind = copy.get();
    auto number = make_type(m, IB_BIGINT);
    auto ref = [&] { return make_column_ref(m, number, 1, "untrusted alias"); };
    auto check = std::make_unique<NotNull>(m);
    check->args.push_back(ref());
    auto compare = std::make_unique<Compare>(m);
    compare->args.push_back(ref());
    Value seven{number, false};
    seven.data.lo = 7;
    compare->args.push_back(make_constant_expression(m, seven, ""));
    duckdb::TableFunction::Expressions filters;
    filters.emplace_back(check.release());
    filters.push_back(ref());
    filters.emplace_back(compare.release());
    auto text = make_type(m, IB_VARCHAR);
    auto collated = std::make_unique<Compare>(m);
    collated->args.push_back(make_column_ref(m, text, 0, "customer"));
    Value label{text, false};
    label.set_bytes("X");
    collated->args.push_back(make_constant_expression(m, label, ""));
    auto *unconsumed = collated.get();
    filters.emplace_back(collated.release());
    auto *residual = filters[1].get();
    fn.pushdown_complex_filter(client, &get, copy.get(), filters);
    assert(filters.size() == 2 && filters.front().get() == residual && filters.back().get() == unconsumed);
    assert(!copy->Equals(*bind));
    tables::InitInput init(copy.get(), 2);
    init.projection = {1, 0, 1};
    auto global = fn.init_global(client, init);
    assert(method<uint64_t (*)(void *)>(global.get(), 2)(global.get()) == 1);
    tables::ScanInput input{copy.get(), nullptr, global.get()};
    Chunk output(m, std::vector<uint64_t>{IB_VARCHAR, IB_BIGINT, IB_VARCHAR}, 0);
    fn.function(client, input, output.chunk());
    assert(output.size() == 2048 && chunk_value(output.chunk(), 0, 0).is_null);
    assert(chunk_value(output.chunk(), 1, 0).data.lo == 8);
    host.changed = true;
    fails([&] { fn.init_global(client, init); }, "schema changed");
    host.replaced = true;
    fails([&] { fn.init_global(client, init); }, "table changed");
    fails([&] { table.GetScanFunction(client, other); }, "table changed");
    // An open cursor still owns its original result across catalog changes.
    fn.function(client, input, output.chunk());
    assert(output.size() == 1 && chunk_value(output.chunk(), 0, 0).bytes() == "long customer name");
    assert(chunk_value(output.chunk(), 1, 0).data.lo == 2056);
    assert(chunk_value(output.chunk(), 2, 0).bytes() == "long customer name");
    fn.function(client, input, output.chunk());
    assert(!output.size());
    init.projection = {2};
    fails([&] { fn.init_global(client, init); }, "projection");
    init.indexes[0].index = UINT64_MAX;
    fails([&] { fn.init_global(client, init); }, "scan column");
}

void user_catalog(bool patch) {
    Module m;
    m.name = "catalog_test";
    m.version = patch ? "v2.0.1" : "v2.0.0";
    load_catalog(m, [](void *) {});
    assert(&connection_module(m.db) == &m && attached_catalogs(m).empty());
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    Metadata metadata;
    std::thread host([&] {
        ib_host api{};
        api.size = sizeof(ib_host);
        api.user = &metadata;
        api.query_plan = api.describe_plan = Metadata::query;
        ipc::Storage storage;
        ipc::Reply reply;
        ipc::receive_reply(sockets[0], reply, storage, &api);
        assert(reply.error.empty());
    });
    {
        ipc::QueryScope scope(sockets[1], std::string("Session\0Warehouse", 17));
        Context ctx(m);
        auto *client = ctx.client();
        auto *manager = at<void *>(m.db, patch ? 1712 : 1656);
        auto &databases = at<Names<std::shared_ptr<void>>>(manager, 72);
        assert(databases.size() == 2 && at<std::string>(manager, 128) == "Session");
        auto *db = databases.at("warehouse").get();
        assert(db && at<std::string>(db, 32) == "Warehouse" && at<int>(db, 408) == 1);
        auto *data = at<void *>(client, patch ? 576 : 552);
        assert(at<std::string>(data, 104) == "Session");
        auto *meta = at<void *>(client, patch ? 600 : 576);
        auto &opened = at<std::vector<void *>>(meta, 232);
        assert(opened.size() == 4);
        assert(at<Names<void *>>(meta, 376).at("session") == databases.at("Session").get());
        assert(at<Names<void *>>(meta, 376).at("temp") == at<void *>(data, 16));
        auto *catalog = at<void *>(db, 392);
        using Find = Result (*)(void *, Transaction, const Qualified &);
        auto find = method<Find>(catalog, patch ? 49 : 48);
        // The reader stays in system.main after publication. Neither
        // Iceblood SQL nor an attached catalog gets a second read_csv.
        assert(m.functions.empty() && m.shapes.empty() && m.fields.empty());
        assert(!find(catalog, {}, {25, {"Warehouse", "main", "read_csv"}}).entry);
        auto *system = at<void *>(at<void *>(manager, 8), 392);
        auto reader = find(system, {}, {25, {"system", "MAIN", "READ_CSV"}});
        assert(!reader.error && reader.schema && reader.entry);
        assert(at<std::string>(reader.entry, 384) == "read_csv");
        auto &defs = at<Definitions>(reader.entry, 416);
        assert(defs.size() == 2);
        for (size_t i = 0; i < defs.size(); ++i) {
            auto *raw = defs[i].get();
            const auto &args = at<std::vector<Param>>(raw, 128);
            assert(args.size() == 2 && args[1].kind == 4); // **options
            if (i) assert(args[0].type.id() == 101 && is_any(args[0].type.child()));
            else assert(args[0].type == make_type(m, IB_VARCHAR));
            // Bind, global initialization and scan must all be callable.
            assert(at<void *>(raw, 176) && at<void *>(raw, 200) && at<void *>(raw, 216));
        }
        auto absent = find(catalog, {}, {1, {"Warehouse", "private", "wrong"}});
        assert(!absent.error && !absent.schema && !absent.entry);
        Qualified path{1, {"Warehouse", "SALES", "in\"VOICES"}};
        auto found = find(catalog, {}, path);
        assert(!found.error && found.schema && found.entry);
        // Debug packages check this cast before asking if the table has
        // DuckDB storage. The base address must also be the table address.
        auto *entry = static_cast<duckdb::CatalogEntry *>(found.entry);
        auto *table = dynamic_cast<duckdb::TableCatalogEntry *>(entry);
        assert(table && table == found.entry && !dynamic_cast<duckdb::ViewCatalogEntry *>(entry));
        assert(table->ParentCatalog() == catalog && table->ParentSchema() == found.schema);
        assert(!table->IsDuckTable() && !table->TryGetDuckTableEntry());
        fails([&] { table->GetStorage(); }, "no native DuckDB storage");
        std::unique_ptr<duckdb::FunctionData> bind;
        using Schema = void *(*)(void *, Transaction, const Lookup &, uint8_t);
        assert(method<Schema>(catalog, 9)(catalog, {}, {2, {"Warehouse", "Sales"}}, 0) == found.schema);
        assert(at<std::string>(found.entry, 32) == "in\"voices");
        assert(!at<bool>(found.entry, 66) && at<void *>(found.entry, 264) == found.schema);
        assert(found.entry == find(catalog, {}, path).entry);
        path.at_clause = client;
        fails([&] { find(catalog, {}, path); }, "time travel");
        fails([&] { table->GetScanFunction(client, bind, &path); }, "time travel");
        path.at_clause = nullptr;
        Qualified wrong{1, {"Other", "Sales", "in\"voices"}};
        fails([&] { table->GetScanFunction(client, bind, &wrong); }, "mismatched");
        using Get = const void *(*)(void *, const std::string &);
        auto get = method<Get>(found.entry, 18);
        auto *column = get(found.entry, "CUSTOMER");
        assert(at<std::string>(column) == "customer" && at<LogicalType>(column, 32).id() == 25);
        assert(at<LogicalType>(get(found.entry, "number"), 32).id() == 14);
        fails([&] { get(found.entry, "missing"); }, "no such");
        using Visit = std::function<void(char &)>;
        using Scan = void (*)(void *, uint8_t, const Visit &);
        std::vector<std::string> names;
        method<Scan>(found.schema, 19)(found.schema, 1, [&](char &e) { names.push_back(at<std::string>(&e, 32)); });
        assert((names == std::vector<std::string>{"in\"voices", "latest"}));
        auto *view = find(catalog, {}, {1, {"Sales", "latest"}}).entry;
        assert(view && at<uint8_t>(view, 16) == 3);
        auto *view_entry = static_cast<duckdb::CatalogEntry *>(view);
        assert(dynamic_cast<duckdb::ViewCatalogEntry *>(view_entry) == view);
        assert(!dynamic_cast<duckdb::TableCatalogEntry *>(view_entry));
        using Info = std::shared_ptr<void> (*)(void *);
        fails([&] { method<Info>(view, 16)(view); }, "view is invalid");
        // A second client can overlap a retained cursor. Its default
        // attachment must leave this transaction's lookup targets alive.
        Context other(m);
        assert(databases.at("warehouse").get() != db);
        assert(at<Names<void *>>(meta, 376).at("wAreHouse") == db);
        assert(get(found.entry, "customer") == column);
        catalog_scan(m, client, *table, path, metadata);
        ipc::send_reply(sockets[1], {});
    }
    host.join();
    assert(metadata.scans == 2);
    close(sockets[0]);
    close(sockets[1]);
    Context legacy(m);
    assert(attached_catalogs(m).empty());
}

// The package calls the default binder after checking its registered
// providers. 2.0.1 added a stability byte to the returned object.
struct Parameters {
    void *data = nullptr;
    bool strict = false;
    std::string *error = nullptr;
    void *other[4]{};
    bool nullify_parent = false;
};
struct OldCast {
    bool (*execute)(const void *, void *, uint64_t, Parameters &);
    void *init;
    std::unique_ptr<void, Destroy> data;
    void *statistics;
};
struct NewCast : OldCast { uint8_t stability; };
static_assert(sizeof(OldCast) == 32 && sizeof(NewCast) == 40 && sizeof(Parameters) == 64);

struct CastResponse {
    uint8_t valid[2]{1, 0};
    int64_t data[2]{23, 0};
    ib_field field{"converted", IB_INTEGER};
    ib_vector column{IB_INTEGER, data, valid};
    int calls = 0, released = 0;

    static int32_t query(void *state, const char *sql, uint64_t length, ib_query_result *result, char *) {
        auto &self = *static_cast<CastResponse *>(state);
        ++self.calls;
        assert(std::string(sql, length).find(';') == std::string::npos);
        *result = {2, {1, &self.field, 0, nullptr}, &self.column,
                   [](void *p) { ++static_cast<CastResponse *>(p)->released; }, &self};
        return 1;
    }
};

template<class Bound> void cast_values(bool patch) {
    Module m;
    m.name = "catalog_test";
    m.version = patch ? "v2.0.1" : "v2.0.0";
    load_catalog(m, [](void *) {});
    auto *types = at<void *>(m.db, patch ? 1632 : 1576);
    auto *casts = at<void *>(types, 8);
    using Bind = Bound (*)(void *, const LogicalType &, const LogicalType &);
    auto bind = at<Bind>(casts, 8);
    auto text = make_type(m, IB_VARCHAR), integer = make_type(m, IB_INTEGER);
    auto cast = bind(nullptr, text, integer);
    assert(cast.execute && !cast.init && !cast.data && !cast.statistics);
    assert(bind(nullptr, text, make_type(m, m.shape(IB_LIST, {{"", IB_FLOAT}}))).execute);
    assert(!bind(nullptr, text, pointer_type()).execute);
    if constexpr (std::is_same_v<Bound, NewCast>) {
        assert(cast.stability == 0);
        assert(bind(nullptr, text, make_type(m, IB_TIMESTAMPTZ)).stability == 2);
    }

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    CastResponse response;
    std::thread host([&] {
        ib_host api{};
        api.size = sizeof(ib_host);
        api.user = &response;
        api.query_plan = api.describe_plan = CastResponse::query;
        ipc::Storage storage;
        ipc::Reply reply;
        ipc::receive_reply(sockets[0], reply, storage, &api);
        assert(reply.error.empty());
    });
    {
        ipc::QueryScope scope(sockets[1]);
        ib_string values[3]{{"23", 2}, {}, {"';--", 4}};
        uint8_t valid[3]{1, 0, 1};
        ib_vector arg{IB_VARCHAR, values, valid};
        Chunk input(m, &arg, 1, 3), output(m, std::vector<uint64_t>{IB_INTEGER}, 3);
        Parameters p;
        std::string error;
        p.error = &error;
        assert(!cast.execute(input.vector(), output.vector(), 3, p));
        assert(error.find("integer") != std::string::npos);
        auto value = chunk_value(output.chunk(), 0, 0);
        assert(!value.is_null && value.data.lo == 23);
        assert(chunk_value(output.chunk(), 0, 1).is_null && chunk_value(output.chunk(), 0, 2).is_null);
        p.error = nullptr;
        fails([&] { cast.execute(input.vector(), output.vector(), 3, p); }, "cannot cast");
        p.strict = true;
        fails([&] { cast.execute(input.vector(), output.vector(), 3, p); }, "strict");
        ipc::send_reply(sockets[1], {});
    }
    host.join();
    assert(response.calls == 2 && response.released == 2);
    close(sockets[0]);
    close(sockets[1]);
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
        assert(m.db && destroyed == before);
        if (patch) {
            assert(m.functions.size() == 9 && m.shapes.size() == 1 && m.fields.size() == 1);
            size_t index = 4;
            for (auto name : {"Current_Query", "stem", "sum_no_overflow", "parquet_metadata", "read_json_objects_auto"}) {
                auto &fn = *m.functions[index++];
                assert(fn.name == name && fn.desc.kind == IB_SCALAR && (fn.desc.flags & IB_QUALIFY_ON_CONFLICT));
            }
            assert(m.functions[0]->desc.kind == IB_SCALAR && m.functions[0]->desc.result == IB_NESTED(0));
            assert(m.functions[1]->desc.kind == IB_TABLE && m.functions[0]->name == m.functions[1]->name);
            assert(m.functions[2]->name == "ONLY_TABLE" && m.functions[2]->desc.kind == IB_TABLE);
            assert(m.functions[3]->name == "only_scalar" && m.functions[3]->desc.kind == IB_SCALAR);
        } else assert(m.functions.empty() && m.shapes.empty() && m.fields.empty());
        assert(m.files && at<void *>(m.db, 88) == m.files.get());
        assert(at<Keys>(cache(m.db, patch), 24).at("file") == 1);
        files = m.files;
        owner = m.catalog;
        assert(!owner.expired());
    }
    assert(owner.expired() && files.expired() && destroyed == before + 1 && !live_coordinates);
}
}

int main() {
    check(false);
    check(true);
    shared_catalog<false>();
    shared_catalog<true>();
    aggregate_catalog<false>();
    aggregate_catalog<true>();
    cast_values<OldCast>(false);
    cast_values<NewCast>(true);
    user_catalog(false);
    user_catalog(true);
    Module unsupported;
    unsupported.version = "v2.1.0";
    fails([&] { load_catalog(unsupported, install<true>); }, "unsupported");
    assert(!unsupported.db);
}
