// A standalone C++ storage extension. No engine, bridge or DuckDB headers.
#include "cpp_hooks.hpp"
#include <cassert>
#include <cstdlib>
#include <functional>
#include <optional>
#include <vector>
#include <unordered_map>

namespace {
struct Object {
    virtual ~Object() = default;
};
using State = std::unique_ptr<Object>;
struct Entry;
using Visit = std::function<void(Entry &)>;
struct Snapshot { uint64_t id, bound; };
struct Transaction : Object {
    void *manager;
    std::weak_ptr<void> client;
    uint64_t query = 0;
    bool read_only = true;
    virtual void write() { std::abort(); }
    virtual void modify(uint64_t) { std::abort(); }
    virtual bool native() const { return false; }
    virtual Snapshot view() const { return {18, 71}; }
};
struct Manager : Object {
    void *db;
    Transaction *active = nullptr;
    void *reader = nullptr;
    int64_t generation = 0;
    bool reject_rollback = false;
    explicit Manager(void *db) : db(db) {}
    ~Manager() override { assert(!active); }
    virtual Transaction *start(void *client) {
        assert(!active);
        reader = client;
        ++generation;
        active = new Transaction;
        active->manager = this;
        return active;
    }
    virtual void commit() { std::abort(); }
    virtual void rollback(Transaction *tx) {
        assert(tx == active);
        delete active;
        active = nullptr;
        reader = nullptr;
        if (reject_rollback && generation > 1) throw std::runtime_error("storage rollback failed");
    }
};
struct Type {
    void *vptr = nullptr;
    uint8_t kind = 0, id = 14, physical = 9, immortal = 1;
    uint32_t refs = 0;
    std::string alias;
    void *extension = nullptr;
};
const Type bigint;
struct Buffer {
    virtual ~Buffer() = default;
    virtual int64_t *data() = 0;
    virtual uint64_t capacity() const = 0;
    virtual void resize(uint64_t) = 0;
    virtual void *mask() = 0;
    virtual const void *mask() const = 0;
    virtual void set_size(uint64_t) = 0;
};
struct Vector { const Type *type; std::shared_ptr<Buffer> buffer; };
struct Chunk { std::vector<Vector> columns; std::optional<uint64_t> count; };
struct Bind : Object {
    Manager &manager;
    std::string mode;
    int64_t next, end;
    Bind(Manager &manager, int64_t start) : manager(manager), next(start), end(start + 3) {}
};
struct Function : Object {
    std::string name, extra;
    char reserved[144]{};
    void (*scan)(void *, Bind **, Chunk &) = [](void *client, Bind **input, Chunk &chunk) {
        assert((*input)->manager.reader == client && (*input)->manager.active);
        auto &i = (*input)->next;
        auto &buffer = *chunk.columns.at(0).buffer;
        chunk.count = i < (*input)->end ? 1 : 0;
        if (*chunk.count) buffer.data()[0] = i++;
        buffer.set_size(*chunk.count);
    };
    char callbacks[240]{};
    std::shared_ptr<void> info;
    char scheduling[16]{};
};
static_assert(sizeof(Function) == 496);

template<size_t Count> struct Slots {
    using Fn = void (*)();
    Fn methods[Count]{};
    template<class F> void set(size_t slot, F f) { methods[slot] = reinterpret_cast<Fn>(f); }
};
struct Entry {
    void *vptr;
    uint64_t oid = 1;
    uint8_t kind;
    void *set = nullptr;
    std::string name;
    Slots<28> slots;
    Entry(uint8_t type, std::string name) : vptr(slots.methods), kind(type), name(std::move(name)) {}
};
struct TransactionRef {
    void *database, *client;
    Transaction *transaction;
    Snapshot view;
};
struct Lookup {
    uint8_t type;
    std::vector<std::string> path;
    std::string empty;
    void *at_clause;
    uint32_t offset, length;
};
struct Found {
    Entry *schema = nullptr, *entry = nullptr;
    bool failed = false;
    uint8_t type = 0;
    std::string raw, message;
    std::unordered_map<std::string, std::string> extra;
};
struct Catalog {
    void *vptr;
    void *db;
    Slots<50> slots;
    Entry schema{2, "shop"}, table{1, "items"};
    Manager *manager = nullptr;
    bool initialized = false, ready = false;
    std::string path;

    Catalog(void *db, const std::string &path) : vptr(slots.methods), db(db), path(path) {
        slots.set(1, +[](Catalog *c) { delete c; });
        slots.set(2, +[](Catalog *) { return false; });
        slots.set(4, +[](Catalog *c, void *client, bool builtin) {
            assert(client && !builtin && c->manager);
            c->initialized = true;
        });
        slots.set(5, +[](Catalog *c, void *) { assert(c->initialized); c->ready = true; });
        slots.set(10, +[](Catalog *) { return false; });
        slots.set(12, +[](Catalog *c, void *, Visit visit) {
            assert(c->manager->active && c->ready);
            if (c->path != "lazy") visit(c->schema);
        });
        slots.set(43 + IB_DUCKDB_PATCH, +[](Catalog *c) -> std::optional<std::string> {
            if (c->path == "oversize") return std::string(4096, 'x');
            if (c->path == "malformed") return std::string("\xed\xa0\x80");
            return std::string("shop");
        });
        slots.set(47 + IB_DUCKDB_PATCH, +[](Catalog *c, void *) {
            assert(c->ready && !c->manager->active);
            if (c->path == "sticky") throw std::runtime_error("refused storage detach");
            std::fputs("storage detached\n", stderr);
        });
        schema.set = &table;
        table.set = this;
        schema.slots.set(17, +[](Entry *s, void *, uint8_t type, const Visit &visit) {
            assert(type == 1);
            visit(*static_cast<Entry *>(s->set));
        });
        table.slots.set(16, +[](Entry *) { return false; });
        table.slots.set(19, +[](Entry *, uint64_t i) {
            static const std::string col = "id";
            assert(i == 0);
            return &col;
        });
        table.slots.set(20, +[](Entry *) { return std::vector<const Type *>{&bigint}; });
        table.slots.set(26, +[](Entry *entry, void *client, State &bind) {
            auto &c = *static_cast<Catalog *>(entry->set);
            assert(c.manager->reader == client);
            auto first = c.path == "changing" ? 10 * c.manager->generation : 17;
            auto data = std::make_unique<Bind>(*c.manager, first);
            data->mode = c.path;
            bind = std::move(data);
            Function fn;
            if (c.path.find("delegate") == 0) {
                fn.name = "vgi_native_delegation_marker";
                fn.scan = [](void *, Bind **, Chunk &) { throw std::runtime_error("executed unresolved marker"); };
            }
            return fn;
        });
        if (this->path != "lazy") return;
        slots.set(48 + IB_DUCKDB_PATCH, +[](Catalog *c, TransactionRef tx, const Lookup &request) {
            assert(c->manager->active && c->manager->active == tx.transaction && tx.client == c->manager->reader);
            assert(tx.database && tx.view.id == 18 && tx.view.bound == 71);
            assert(request.type == 1 && !request.at_clause && request.offset == UINT32_MAX && !request.length);
            assert(request.path.size() == 3 && request.path[0] == "shelfdb" && request.path[1] == "shop");
            Found found;
            if (request.path[2] == "blocked") {
                found.failed = true;
                found.message = "storage lookup refused";
            } else if (request.path[2] == "unlisted") {
                found.schema = &c->schema;
                found.entry = &c->table;
            }
            return found;
        });
        table.slots.set(27, +[](Entry *entry, void *client, State &bind, const Lookup &request) {
            auto &c = *static_cast<Catalog *>(entry->set);
            assert(c.manager->reader == client && request.path.at(2) == "unlisted");
            bind = std::make_unique<Bind>(*c.manager, 90);
            return Function{};
        });
    }
};
struct Value {
    const Type *type;
    bool is_null;
    uint64_t lo, hi;
    std::shared_ptr<void> payload;

    const std::string &text() const {
        assert(!is_null && type->id == 25);
        return *reinterpret_cast<const std::string *>(static_cast<char *>(payload.get()) + 16);
    }
    const std::vector<Value> &children() const {
        assert(!is_null && (type->id == 100 || type->id == 102));
        return *reinterpret_cast<const std::vector<Value> *>(static_cast<char *>(payload.get()) + 16);
    }
};
struct Options {
    uint8_t access;
    char flags[7];
    std::string type;
    std::optional<std::string> path;
    std::unordered_map<std::string, Value> options;
};
struct Info {
    char header[16];
    std::string name, path;
    State expression;
    char parsed[sizeof(std::unordered_map<std::string, State>)];
    std::unordered_map<std::string, Value> options;
};
}

namespace duckdb {
struct StorageExtension {
    virtual ~StorageExtension() = default;
    static void Register(DBConfig &, const std::string &, shared_ptr<StorageExtension>);
    static StorageExtension *Find(const DBConfig &, const std::string &);
    std::unique_ptr<Catalog> (*attach)(int *, void *, void *, const std::string &, Info &, Options &) =
        [](int *state, void *client, void *db, const std::string &name, Info &info, Options &options) {
            assert(*state == 117 && client && db && !name.empty() && name == info.name);
            assert(options.type == "shelf" && options.access == 2);
            assert(!info.options.count("read_only") && !options.options.count("read_only"));
            if (info.path == "prefixed") assert(options.path == "ShElF:prefixed");
            else assert(options.path == info.path);
            if (info.path == "typed") {
                const auto &args = options.options;
                assert(args.at("flag").type->id == 10 && args.at("flag").lo == 1);
                assert(args.at("off").type->id == 10 && args.at("off").lo == 0);
                assert(args.at("count").type->id == 13 && args.at("count").lo == 17);
                assert(args.at("quoted").text() == "17");
                assert(args.at("big").type->id == 14 && args.at("big").lo == 3000000000ULL);
                assert(args.at("tags").type->id == 102);
                const auto &entries = args.at("tags").children();
                assert(entries.size() == 2 && entries.at(0).children().at(0).text() == "color");
                assert(entries.at(1).children().at(1).text() == "small");
                assert(args.at("props").type->id == 100 && args.at("props").children().at(0).text() == "page");
            }
            if (info.path == "broken") throw std::runtime_error("rejected storage path");
            return std::make_unique<Catalog>(db, info.path);
        };
    std::unique_ptr<Manager> (*manager)(int *, void *, Catalog &) = [](int *state, void *db, Catalog &catalog) {
        assert(*state == 117 && db == catalog.db);
        if (catalog.path == "no-manager") return std::unique_ptr<Manager>{};
        auto manager = std::make_unique<Manager>(db);
        manager->reject_rollback = catalog.path == "rollback";
        catalog.manager = manager.get();
        return manager;
    };
    std::shared_ptr<int> info = std::make_shared<int>(117);
};
}

extern "C" __attribute__((visibility("default"))) void cppstorage_duckdb_cpp_init(void *loader) {
    auto &config = duckdb::DBConfig::GetConfig(**static_cast<duckdb::DatabaseInstance **>(loader));
    auto extension = std::make_shared<duckdb::StorageExtension>();
    duckdb::StorageExtension::Register(config, "Shelf", {extension});
    assert(duckdb::StorageExtension::Find(config, "SHELF") == extension.get());
    auto state = std::make_shared<duckdb::StorageExtension>();
    state->manager = nullptr;
    duckdb::StorageExtension::Register(config, "NoManager", {state});
    auto native = std::make_shared<duckdb::StorageExtension>();
    native->attach = nullptr;
    native->manager = nullptr;
    duckdb::StorageExtension::Register(config, "LocalState", {native});
    assert(duckdb::StorageExtension::Find(config, "localstate")->info == native->info);
}

// The storage entry returns a marker which is never executable. Only the
// optimizer can swap in the physical scan for the current transaction.
namespace {
struct BoundGet : Object {
    uint8_t kind;
    char node[95];
    uint64_t table;
    char callbacks[40];
    void (*scan)(void *, Bind **, Chunk &);
    char rest[272];
    std::vector<std::string> path;
    char signature[128];
    std::shared_ptr<void> definition;
    State data;
    std::shared_ptr<void> info;
    std::vector<const Type *> types;
    std::vector<std::string> names;
};
static_assert(sizeof(BoundGet) == 672);

void delegate(void **input, State &plan) {
    auto &node = *reinterpret_cast<BoundGet *>(plan.get());
    if (node.kind != 25 || node.path.empty() || node.path.back() != "vgi_native_delegation_marker") return;
    auto &data = dynamic_cast<Bind &>(*node.data);
    assert(input[0] == data.manager.reader && data.manager.active && node.definition && node.table == 0);
    if (data.mode == "delegate_missing") return;
    if (data.mode == "delegate_wrong") node.names.at(0) = "changed";
    node.path.back() = "shelf_scan";
    node.data = std::make_unique<Bind>(data.manager, data.next + 100);
    node.scan = Function{}.scan;
}
}
namespace duckdb {
struct OptimizerExtension {
    void (*after)(void **, State &) = delegate;
    void (*before)() = nullptr;
    std::shared_ptr<void> state;
    static void Register(DBConfig &, OptimizerExtension);
};
}

extern "C" __attribute__((visibility("default"))) void delegated_duckdb_cpp_init(void *loader) {
    cppstorage_duckdb_cpp_init(loader);
    auto &config = duckdb::DBConfig::GetConfig(**static_cast<duckdb::DatabaseInstance **>(loader));
    duckdb::OptimizerExtension::Register(config, {});
}
