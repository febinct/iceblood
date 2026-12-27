// A standalone C++ storage extension. No engine, bridge or DuckDB headers.
#include "cpp_hooks.hpp"
#include <cassert>
#include <cstdlib>
#include <functional>
#include <optional>
#include <vector>

namespace {
struct Object {
    virtual ~Object() = default;
};
using State = std::unique_ptr<Object>;
struct Entry;
using Visit = std::function<void(Entry &)>;
struct Transaction : Object {
    void *manager;
    std::weak_ptr<void> client;
    uint64_t query = 0;
    bool read_only = true;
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
    int64_t next, end;
    Bind(Manager &manager, int64_t start) : manager(manager), next(start), end(start + 3) {}
};
struct Function : Object {
    char reserved[208]{};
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
    Slots<27> slots;
    Entry(uint8_t type, std::string name) : vptr(slots.methods), kind(type), name(std::move(name)) {}
};
struct Catalog {
    void *vptr;
    void *db;
    Slots<49> slots;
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
            visit(c->schema);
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
            bind = std::make_unique<Bind>(*c.manager, first);
            return Function{};
        });
    }
};
struct Options {
    uint8_t access;
    char flags[7];
    std::string type;
    std::optional<std::string> path;
};
struct Info { char header[16]; std::string name, path; };
}

namespace duckdb {
struct StorageExtension {
    virtual ~StorageExtension() = default;
    static void Register(DBConfig &, const std::string &, shared_ptr<StorageExtension>);
    static StorageExtension *Find(const DBConfig &, const std::string &);
    std::unique_ptr<Catalog> (*attach)(int *, void *, void *, const std::string &, Info &, Options &) =
        [](int *state, void *client, void *db, const std::string &name, Info &info, Options &options) {
            assert(*state == 117 && client && db && !name.empty() && name == info.name);
            assert(options.type == "shelf" && options.access == 2 && options.path == info.path);
            if (info.path == "broken") throw std::runtime_error("rejected storage path");
            return std::make_unique<Catalog>(db, info.path);
        };
    std::unique_ptr<Manager> (*manager)(int *, void *, Catalog &) = [](int *state, void *db, Catalog &catalog) {
        assert(*state == 117 && db == catalog.db);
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
}
