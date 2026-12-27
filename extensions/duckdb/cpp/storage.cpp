#include "storage.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "tables.hpp"
#include <functional>
#include <optional>
#include <unistd.h>

namespace ibcpp {
namespace {
using Shared = std::shared_ptr<void>;
using Owned = std::unique_ptr<void, Destroy>;
using Values = std::unordered_map<std::string, Value>;
// std::function forwards a reference as the entry itself. A pointer
// parameter would instead receive the address of the pointer.
struct CatalogEntry;
using Visit = std::function<void(CatalogEntry &)>;

template<class T> T method(void *object, size_t slot) {
    return at<T>(at<void *>(object), slot * sizeof(void *));
}

// The parser has already bound the path and the options. There are no
// expressions or owned external resources in an Iceblood ATTACH.
struct Info {
    virtual ~Info() = default;
    virtual void serialize(void *) const { throw std::runtime_error("cannot serialize storage ATTACH"); }
    uint8_t kind = 1;
    std::string name, path;
    Owned expression;
    Names<Owned> parsed;
    Values options;
    uint8_t conflict = 0;
    Owned resource;
};
struct Options {
    uint8_t access = 2, recovery = 0; // READ_ONLY
    std::string type;
    std::optional<std::string> original_path;
    Values options;
    std::vector<std::string> table_path;
    std::string empty;
    bool main = false;
    int visibility = 0;
    bool ephemeral = false;
    void *stored_path = nullptr;
    std::optional<uint64_t> threshold;
    std::string deleter;
    Value payload;
    std::string resource_type, resource_name, borrowed;
    Shared header;
};
static_assert(sizeof(Info) == 216 && sizeof(Options) == 424);
static_assert(offsetof(Options, options) == 80 && offsetof(Options, stored_path) == 208);

struct Provider {
    void *vptr;
    Owned (*attach)(void *, void *, void *, const std::string &, Info &, Options &);
    Owned (*manager)(void *, void *, void *);
    Shared info;
};
static_assert(sizeof(Provider) == 40);

std::vector<std::string> fields(const std::string &s) {
    std::vector<std::string> result;
    for (size_t pos = 0;;) {
        auto end = s.find('\0', pos);
        result.push_back(s.substr(pos, end - pos));
        if (end == std::string::npos) return result;
        pos = end + 1;
    }
}

Value text_value(Module &m, std::string text) {
    Value result;
    result.type = make_type(m, IB_VARCHAR);
    result.set_bytes(std::move(text));
    return result;
}

std::string token() {
    unsigned char id[16];
    if (getentropy(id, sizeof(id))) throw std::runtime_error("cannot allocate storage handle");
    std::string result;
    for (auto b : id) {
        constexpr char hex[] = "0123456789abcdef";
        result += hex[b >> 4];
        result += hex[b & 15];
    }
    return result;
}

// The host requires UTF-8 identifiers and the scan ABI limits each to
// 4095 bytes. Check the default schema before publishing an attachment.
bool valid_name(const std::string &name) {
    if (name.empty() || name.size() >= 4096) return false;
    for (size_t i = 0; i < name.size();) {
        unsigned char first = name[i++];
        if (!first) return false;
        if (first < 0x80) continue;
        if (first < 0xc2 || first > 0xf4) return false;
        size_t rest = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (rest > name.size() - i) return false;
        unsigned char second = name[i];
        // Reject overlong sequences, surrogates and scalars above U+10FFFF.
        if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
            (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90)) return false;
        for (size_t j = 0; j < rest; ++j) if ((name[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

const std::string &entry_name(void *entry, uint8_t kind) {
    if (!entry || at<uint8_t>(entry, 16) != kind) throw std::runtime_error("unexpected storage catalog entry");
    auto &name = at<std::string>(entry, 32);
    if (!valid_name(name))
        throw std::runtime_error("invalid storage entry name");
    return name;
}

struct Snapshot {
    std::shared_ptr<Context> context;
    Shared transaction;

    void open(Module &m, const Shared &db) {
        if (context) return;
        auto owner = std::make_shared<Context>(m);
        transaction = storage_transaction(m, owner->client(), db);
        context = std::move(owner);
    }
    void close(bool failed) {
        if (!context) return;
        if (failed) context->fail("storage statement failed");
        finish_storage_transaction(transaction);
    }
};

struct Attachment {
    Shared db;
    Owned catalog, manager;
    std::shared_ptr<Snapshot> snapshot;

    void begin() {
        if (snapshot) throw std::runtime_error("concurrent storage statements are unsupported");
        snapshot = std::make_shared<Snapshot>();
    }

    void end(bool failed) {
        auto read = std::exchange(snapshot, nullptr);
        if (!read) throw std::runtime_error("no active storage statement");
        if (read.use_count() != 1) throw std::runtime_error("open cursor at storage statement end");
        read->close(failed);
    }

    Attachment(Module &m, void *client, Provider &provider, const std::string &type, const std::string &payload) {
        auto args = fields(payload);
        if (args.size() < 3 || args.size() % 2 != 1 || args[0].empty() || args[2].size() != 1 ||
            args[2][0] < '0' || args[2][0] > '2')
            throw std::runtime_error("invalid storage ATTACH");
        Info info;
        Options options;
        info.name = args[0];
        info.path = args[1];
        info.conflict = args[2][0] - '0';
        options.type = type;
        options.original_path = info.path;
        for (size_t i = 3; i < args.size(); i += 2) {
            if (!options.options.emplace(args[i], text_value(m, args[i + 1])).second)
                throw std::runtime_error("duplicate storage option " + args[i]);
        }
        info.options = options.options;
        info.options["type"] = text_value(m, type);
        auto &ro = info.options["read_only"];
        ro.type = make_type(m, IB_BOOL);
        ro.is_null = false;
        ro.data.lo = 1;
        db = make_storage_database(m, info.name, info.path, &provider);
        auto *state = provider.info.get();
        catalog = provider.attach(state, client, db.get(), at<std::string>(db.get(), 32), info, options);
        if (!catalog) throw std::runtime_error("storage ATTACH returned no catalog");
        auto *c = catalog.get();
        if (at<void *>(c, 8) != db.get() || method<bool (*)(void *)>(c, 2)(c) || options.access != 2)
            throw std::runtime_error("storage requires an external read-only catalog");
        at<void *>(db.get(), 392) = c;
        manager = provider.manager(state, db.get(), c);
        if (!manager || at<void *>(manager.get(), 8) != db.get())
            throw std::runtime_error("storage returned an invalid transaction manager");
        at<void *>(db.get(), 400) = manager.get();
        at<Values>(db.get(), 480) = options.options;
        auto tx = storage_transaction(m, client, db);
        method<void (*)(void *, void *, bool)>(c, 4)(c, client, false);
        method<void (*)(void *, void *)>(c, 5)(c, client);
        if (method<bool (*)(void *)>(c, 10)(c))
            throw std::runtime_error("nested storage schemas are unsupported");
        finish_storage_transaction(tx);
    }

    std::string default_schema(Module &m) {
        using Default = std::optional<std::string> (*)(void *);
        auto schema = method<Default>(catalog.get(), m.version == "v2.0.0" ? 43 : 44)(catalog.get());
        if (schema && !valid_name(*schema))
            throw std::runtime_error("invalid default storage schema");
        return schema.value_or("main");
    }

    void detach(Module &m, void *client) {
        using Detach = void (*)(void *, void *);
        method<Detach>(catalog.get(), m.version == "v2.0.0" ? 47 : 48)(catalog.get(), client);
    }

    void visit(void *client, const std::string &schema, const Visit &callback) {
        using Schemas = void (*)(void *, void *, Visit);
        using Tables = void (*)(void *, void *, uint8_t, const Visit &);
        method<Schemas>(catalog.get(), 12)(catalog.get(), client, [&](CatalogEntry &entry) {
            const auto &name = entry_name(&entry, 2);
            if (schema.empty()) callback(entry);
            else if (IdentifierEqual{}(name, schema)) method<Tables>(&entry, 17)(&entry, client, 1, callback);
        });
    }

    std::string list(Module &m, const std::string &schema) {
        // Browsing outside SQL has no statement, so scope that read to this call.
        auto read = snapshot ? snapshot : std::make_shared<Snapshot>();
        read->open(m, db);
        std::string result;
        visit(read->context->client(), schema, [&](CatalogEntry &entry) {
            const auto &name = entry_name(&entry, schema.empty() ? 2 : 1);
            if (!result.empty()) result += '\0';
            result += name;
            if (result.size() > (16u << 20)) throw std::runtime_error("storage catalog exceeds 16 MiB");
        });
        if (!snapshot) read->close(false);
        return result;
    }
};

struct Storage {
    Module &module;
    Names<Shared> providers;
    std::unordered_map<std::string, std::shared_ptr<Attachment>> attached;
    std::string scan_name = "__ib_storage_" + token();

    explicit Storage(Module &m) : module(m) {}
    std::optional<std::string> dispatch(const std::string &action, const std::string &key, const std::string &payload) {
        if (action == "find" || action == "attach") {
            auto found = providers.find(key);
            if (found == providers.end()) found = providers.find(Extensions::key(key));
            if (found == providers.end()) return std::nullopt;
            if (action == "find") return scan_name;
            Context ctx(module);
            auto id = token();
            auto db = std::make_shared<Attachment>(module, ctx.client(), at<Provider>(found->second.get()), key, payload);
            try {
                // The reply is a 32-byte handle, NUL and a checked identifier.
                auto result = id + '\0' + db->default_schema(module);
                if (!attached.emplace(id, db).second) throw std::runtime_error("duplicate storage handle");
                return result;
            } catch (...) {
                try { db->detach(module, ctx.client()); } catch (...) {} // Keep the registration error.
                throw;
            }
        }
        auto it = attached.find(key);
        if (it == attached.end()) return std::nullopt;
        auto &db = it->second;
        if (action == "list") return db->list(module, payload);
        if (action == "begin") {
            if (db.use_count() != 1) throw std::runtime_error("storage catalog still in use");
            db->begin();
        } else if (action == "end") {
            db->end(payload == "failed");
        } else if (action == "detach" || action == "discard") {
            if (db.use_count() != 1 || db->snapshot) throw std::runtime_error("storage catalog still in use");
            try {
                Context ctx(module);
                db->detach(module, ctx.client());
            } catch (...) {
                // An unpublished replacement has no host reference left to retry it.
                if (action == "discard") attached.erase(it);
                throw;
            }
            attached.erase(it);
        } else throw std::runtime_error("unknown storage operation");
        return "";
    }
};

// AArch64 returns the nontrivial TableFunction by indirect result. Destroy
// the in-place result with its complete (non-deleting) virtual destructor.
struct Definition {
    alignas(8) unsigned char data[496];
    ~Definition() { method<void (*)(void *)>(data, 0)(data); }
};
struct OpenScan {
    std::shared_ptr<Attachment> attachment;
    std::shared_ptr<Snapshot> read;
    Definition definition;

    OpenScan(std::shared_ptr<Attachment> db, void *entry, void *client, Owned &bind)
        : attachment(std::move(db)), read(attachment->snapshot),
          definition(method<Definition (*)(void *, void *, Owned &)>(entry, 26)(entry, client, bind)) {}
};

std::string argument(const ib_call &call, size_t i) {
    if (call.argc != 3 || !call.args || call.args[i].type != IB_VARCHAR || !call.args[i].valid ||
        !call.args[i].valid[0] || !call.args[i].data)
        throw std::runtime_error("invalid storage scan arguments");
    auto s = at<ib_string>(call.args[i].data);
    if (!s.data || !s.size || s.size >= 4096) throw std::runtime_error("invalid storage scan name");
    return std::string(s.data, s.size);
}
std::shared_ptr<Attachment> scan_database(const Function &fn, const ib_call &call) {
    auto &state = at<Storage>(fn.data.get());
    auto it = state.attached.find(argument(call, 0));
    if (it == state.attached.end()) throw std::runtime_error("unknown storage handle");
    if (!it->second->snapshot) throw std::runtime_error("storage scan requires an active statement");
    return it->second;
}
}

std::shared_ptr<Context> storage_context(const Function &fn, const ib_call &call) {
    auto db = scan_database(fn, call);
    db->snapshot->open(*fn.module, db->db);
    return db->snapshot->context;
}

StorageScan bind_storage_scan(const Function &fn, const ib_call &call, void *client) {
    auto db = scan_database(fn, call);
    if (!db->snapshot->context || db->snapshot->context->client() != client)
        throw std::runtime_error("storage scan outside its snapshot");
    auto schema = argument(call, 1), table = argument(call, 2);
    StorageScan out;
    db->visit(client, schema, [&](CatalogEntry &item) {
        auto *entry = &item;
        if (!IdentifierEqual{}(entry_name(entry, 1), table)) return;
        if (out.owner) throw std::runtime_error("ambiguous storage table " + table);
        if (method<bool (*)(void *)>(entry, 16)(entry))
            throw std::runtime_error("generated storage columns are unsupported");
        out.types = method<std::vector<LogicalType> (*)(void *)>(entry, 20)(entry);
        if (out.types.empty() || out.types.size() > 1024) throw std::runtime_error("invalid storage table width");
        for (size_t i = 0; i < out.types.size(); ++i) {
            auto *column = method<void *(*)(void *, uint64_t)>(entry, 19)(entry, i);
            out.names.push_back(at<std::string>(column));
        }
        auto scan = std::make_shared<OpenScan>(db, entry, client, out.bind);
        out.function = scan->definition.data;
        out.owner = std::move(scan);
    });
    if (!out.owner) throw std::runtime_error("no such storage table " + schema + "." + table);
    return out;
}

void publish_storage(Module &m, const Names<Shared> &providers) {
    if (providers.empty()) return;
    auto state = std::make_shared<Storage>(m);
    for (const auto &[name, extension] : providers) {
        if (!extension || name.empty() || !at<Provider>(extension.get()).attach || !at<Provider>(extension.get()).manager)
            m.skip(name, "storage registration requires attach and transaction manager callbacks");
        else state->providers.emplace(name, extension);
    }
    if (state->providers.empty()) return;
    m.storage_state = state;
    add_hook(m, "storage", [state](const auto &action, const auto &key, const auto &payload) {
        return state->dispatch(action, key, payload);
    });

    // Bound's declaration is empty until GetScanFunction supplies the
    // per-table callbacks. The dynamic table adapter does the actual scan.
    struct Declaration {
        std::byte prefix[40]{};
        std::string extra;
        std::byte signature[104]{}, callbacks[288]{};
        Shared info;
        std::byte scheduling[16]{};
    };
    static_assert(sizeof(Declaration) == 496 && offsetof(Declaration, callbacks) == 176);
    auto fn = std::make_unique<Function>();
    fn->module = &m;
    fn->name = state->scan_name;
    fn->args = {IB_VARCHAR, IB_VARCHAR, IB_VARCHAR};
    fn->table.base.positional = fn->args.size();
    fn->definition = std::make_shared<Declaration>();
    fn->data = state;
    register_table(m, *fn, fn->definition.get());
    m.add(std::move(fn));
}
}

namespace duckdb {
struct DBConfig;
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
struct StorageExtension {
    __attribute__((visibility("default"))) static void Register(DBConfig &, const std::string &, shared_ptr<StorageExtension>);
    __attribute__((visibility("default"))) static StorageExtension *Find(const DBConfig &, const std::string &);
};

static ibcpp::Module &storage_module(const DBConfig &config) {
    return ibcpp::connection_module(reinterpret_cast<unsigned char *>(const_cast<DBConfig *>(&config)) - 16);
}
void StorageExtension::Register(DBConfig &config, const std::string &name, shared_ptr<StorageExtension> ext) {
    ibcpp::add_storage(storage_module(config), name, std::move(ext.value));
}
StorageExtension *StorageExtension::Find(const DBConfig &config, const std::string &name) {
    auto &m = storage_module(config);
    auto *manager = ibcpp::at<void *>(m.db, m.version == "v2.0.0" ? 1600 : 1656);
    auto snapshot = std::atomic_load(&ibcpp::at<std::shared_ptr<void>>(manager, 48));
    auto &providers = ibcpp::at<ibcpp::Names<std::shared_ptr<void>>>(snapshot.get(), 176);
    auto it = providers.find(name);
    return it == providers.end() ? nullptr : static_cast<StorageExtension *>(it->second.get());
}
}
