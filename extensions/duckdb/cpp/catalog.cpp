#include "catalog.hpp"
#include "context.hpp"
#include "registration.hpp"
#include "types.hpp"
#include <array>
#include <functional>
#include <mutex>
#include <typeinfo>
#include <unordered_map>

namespace ibcpp {
namespace {

// A statically linked extension walks the loader, database manager and system
// database in its own code. The first virtual calls are Catalog::LookupSchema
// and SchemaCatalogEntry::CreateFunction (or CreateTableFunction).
struct Loader {
    void *db;
    std::string name, alias, description, schema = "main";
    void *extension_info = nullptr;
};
static_assert(sizeof(Loader) == 144);

struct Transaction {
    void *db, *context, *transaction;
    uint64_t id, bound;
};
static_assert(sizeof(Transaction) == 40);

using Method = void (*)();

[[noreturn]] void unsupported() {
    throw std::runtime_error("unsupported C++ extension catalog operation");
}

template<size_t N> struct VTable {
    // The two Itanium ABI header words precede the address point.
    ptrdiff_t offset_to_top = 0;
    const std::type_info *type;
    std::array<Method, N> methods;

    explicit VTable(const std::type_info &t) : type(&t) { methods.fill(unsupported); }
    template<class F> void set(size_t slot, F fn) { methods.at(slot) = reinterpret_cast<Method>(fn); }
};

struct Entry {
    Method *vptr = nullptr;
    uint64_t oid;
    uint8_t kind;
    void *set = nullptr;
    std::string name;
    bool deleted = false, temporary = false, internal = true;
    std::string extension;
    uint64_t timestamp = 0;
    Value comment;
    std::vector<std::pair<std::string, std::string>> tags;
    std::unordered_map<std::string, size_t> tag_indexes;
    void *child = nullptr, *parent = nullptr;

    Entry(uint64_t oid, uint8_t kind, const std::string &name) : oid(oid), kind(kind), name(name) {}
};
static_assert(sizeof(Entry) == 256 && offsetof(Entry, name) == 32);

struct System {
    Entry entry{1, 9, "system"};
    std::weak_ptr<void> self;
    void *db;
    std::byte storage[112]{};
    void *catalog;
    void *transaction_manager = nullptr;
    int type = 2; // SYSTEM_DATABASE
    void *parent_catalog;
    std::byte options[344]{};
};
static_assert(offsetof(System, catalog) == 392 && sizeof(System) == 768);

struct Manager {
    void *db;
    std::shared_ptr<System> system = std::make_shared<System>();
    std::byte attachments[136]{};
    uint64_t next_oid = 3;
    std::byte counters[112]{};
};
static_assert(offsetof(Manager, system) == 8 && sizeof(Manager) == 280);

// The extension's DBConfig::AddExtensionOption constructs the entries. Give
// those objects native ownership so callbacks can read their default settings.
struct Option {
    std::string description;
    LogicalType type;
    Method set;
    Value value;
    std::byte flags[32];
    std::shared_ptr<void> info;
};
struct Settings {
    std::mutex lock;
    struct Setting { bool changed; Value value; };
    std::vector<Setting> settings;
    std::unordered_map<std::string, Option> parameters;
    uint64_t version = 0;
    ib_wide uuid{};

    void disable_loading(Module &module) {
        // Global settings 16 and 17 are autoinstall_known_extensions and
        // autoload_known_extensions on both supported releases.
        settings.resize(18);
        for (size_t i : {16, 17}) {
            auto &slot = settings[i];
            slot.changed = true;
            slot.value.type = make_type(module, IB_BOOL);
            slot.value.is_null = false;
        }
        ++version;
        uuid.lo = reinterpret_cast<uintptr_t>(this);
    }
};
static_assert(sizeof(Option) == 144 && sizeof(Settings) == 152);

struct Extensions {
    void *db;
    std::mutex lock;
    std::unordered_map<std::string, std::shared_ptr<void>> loaded;
    std::string prefix;
};
static_assert(sizeof(Extensions) == 144);

// TryAutoLoadExtension takes a FileSystem reference before checking whether
// loading is enabled. Reject all I/O through the borrowed reference.
struct FileSystem {
    Method *vptr;
    void *db;
    Method *opener;
    void *opener_db;
};
[[noreturn]] void no_files() {
    throw std::runtime_error("unsupported C++ extension filesystem operation");
}

// The extension owns the code that registers cast providers. Keep its map
// alive through the owning BindCastInfo, including the extension's deleter.
struct Casts {
    struct Provider {
        Method bind;
        std::unique_ptr<void, Destroy> info;
    };
    void *config;
    Provider fallback{unsupported, nullptr};
    std::vector<Provider> providers;
    std::vector<std::pair<Method, Method>> combine_rules;
    void *map = nullptr;
    void *probe = nullptr;
    bool found = false;
};
struct TypeManager {
    Method parse = unsupported;
    Casts *casts;
};
static_assert(sizeof(Casts) == 96 && offsetof(Casts, map) == 72);

// ExtensionCallbackManager uses copy-on-write. Start it with empty containers.
// On the first registration the package publishes its own shared registry,
// and its deleter runs while the package is still loaded.
struct Callbacks {
    struct EmptyRegistry {
        using Map = std::unordered_map<std::string, std::shared_ptr<void>>;
        std::vector<void *> before_grammar[2];
        Map grammar;
        std::vector<void *> before_storage[3];
        Map storage;
        std::vector<void *> before_profiler;
        Map profiler;
    };
    std::mutex lock;
    std::shared_ptr<void> registry = std::make_shared<EmptyRegistry>();
    std::vector<std::string> schemas;
};
static_assert(sizeof(Callbacks) == 88 && sizeof(Callbacks::EmptyRegistry) == 312);
static_assert(offsetof(Callbacks::EmptyRegistry, storage) == 176);

// The size of DBConfig changed between the two supported patch releases.
template<size_t ConfigSize> struct Database {
    std::weak_ptr<void> self;
    std::mutex replacement_lock;
    std::vector<std::shared_ptr<void>> replacement_scans;
    void *file_system = nullptr, *secret_manager = nullptr;
    Allocator *alloc = allocator();
    std::byte options[ConfigSize - 600]{};
    std::shared_ptr<Allocator> default_allocator{alloc, [](Allocator *) {}};
    std::byte config_tail[80]{};
    Settings settings;
    std::byte reserved[24]{};
    std::recursive_mutex config_lock;
    std::byte config_services[120]{};
    TypeManager *types;
    void *collations = nullptr, *indexes = nullptr;
    Callbacks *callbacks;
    std::byte providers[32]{};
    std::shared_ptr<void> buffer_manager;
    Manager *manager;
    std::byte services[40]{};
    Extensions *extensions;
    std::byte validity[96]{};
    FileSystem *files;
    std::byte other_services[72]{};
};
static_assert(offsetof(Database<1624>, manager) == 1656 && offsetof(Database<1624>, default_allocator) == 1136);
static_assert(offsetof(Database<1680>, manager) == 1712 && offsetof(Database<1680>, default_allocator) == 1192);
static_assert(offsetof(Database<1680>, extensions) == 1760 && offsetof(Database<1680>, files) == 1864);
static_assert(offsetof(Database<1680>, types) == 1632 && offsetof(Database<1680>, callbacks) == 1656);

bool same_name(const std::string &a, const std::string &b) {
    auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (fold(a[i]) != fold(b[i])) return false;
    return true;
}

struct Description {
    std::vector<LogicalType> types;
    std::vector<std::string> names;
    std::string description;
    std::vector<std::string> examples, categories;
};
static_assert(sizeof(Description) == 128);

struct FunctionEntry {
    Entry entry;
    void *catalog;
    void *schema;
    std::byte dependencies[56]{};
    std::string alias;
    std::vector<Description> descriptions;
    std::string name;
    std::vector<std::shared_ptr<const void>> overloads;

    FunctionEntry(uint64_t oid, uint8_t kind, const std::string &name, void *catalog, void *schema)
        : entry(oid, kind, name), catalog(catalog), schema(schema), name(name) {}
};
static_assert(offsetof(FunctionEntry, name) == 384 && sizeof(FunctionEntry) == 440);

struct Schema {
    Entry entry{2, 2, "main"};
    void *catalog;
    void *parent = nullptr;

    // Adapter state follows the last field visible to the extension.
    Module *module;
    std::vector<std::unique_ptr<FunctionEntry>> entries;
    VTable<16> functions{typeid(FunctionEntry)};

    FunctionEntry *find(uint8_t kind, const std::string &name) const {
        for (auto &fn : entries)
            if (fn->entry.kind == kind && same_name(fn->name, name)) return fn.get();
        return nullptr;
    }

    static FunctionEntry *lookup(Schema *self, Transaction, const void *info) {
        const auto &path = at<std::vector<std::string>>(info, 8);
        return path.empty() ? nullptr : self->find(at<uint8_t>(info), path.back());
    }

    static void scan(Schema *self, uint8_t kind, const std::function<void(Entry &)> &visit) {
        size_t count = self->entries.size();
        for (size_t i = 0; i < count; ++i) {
            auto &e = self->entries[i]->entry;
            if (kind == e.kind) visit(e);
        }
    }

    static void *parent_catalog(Schema *self) { return self->catalog; }
    static void *parent_schema(Schema *self) { return self->parent; }
    static void *create(Schema *self, Transaction, void *info) {
        if (!info) throw std::runtime_error("missing C++ function registration");
        auto &m = *self->module;
        const auto &path = at<std::vector<std::string>>(info, layout::name_path);
        uint8_t kind = at<uint8_t>(info, layout::catalog_type);
        if (kind != layout::scalar && kind != layout::table && kind != layout::aggregate) {
            m.skip(path.empty() ? "" : path.back(), "unsupported catalog entry");
            return nullptr;
        }
        const auto &name = path.empty() ? at<std::string>(info, layout::function_set) : path.back();
        auto *fn = self->find(kind, name);
        if (!fn) {
            auto owned = std::make_unique<FunctionEntry>(self->entries.size() + 3, kind, name, self->catalog, self);
            fn = owned.get();
            fn->entry.vptr = self->functions.methods.data();
            fn->entry.extension = m.name;
            self->entries.push_back(std::move(owned));
        }
        const auto &defs = at<std::vector<std::shared_ptr<const void>>>(info, layout::function_set + layout::overloads);
        if (defs.size() > 65535 - fn->overloads.size()) throw std::runtime_error("too many C++ overloads");
        fn->overloads.insert(fn->overloads.end(), defs.begin(), defs.end());
        return fn;
    }
};
static_assert(offsetof(Schema, catalog) == 256 && offsetof(Schema, module) == 272);

struct Catalog {
    Method *vptr;
    System *attached;
    std::byte default_table[112]{};
    Schema schema;

    static bool no(Catalog *) { return false; }
    static Schema *lookup(Catalog *self, Transaction, const void *lookup_info, uint8_t on_missing) {
        if (!lookup_info || at<uint8_t>(lookup_info) != 2)
            throw std::runtime_error("invalid C++ schema lookup");
        const auto &path = at<std::vector<std::string>>(lookup_info, 8);
        if (path.size() == 1 && same_name(path[0], self->schema.entry.name)) return &self->schema;
        if (on_missing == 1) return nullptr;
        throw std::runtime_error("C++ extension requires a schema other than main");
    }
};
static_assert(offsetof(Catalog, attached) == 8);

template<size_t ConfigSize> struct Graph {
    Database<ConfigSize> database;
    Manager manager;
    Catalog catalog;
    Extensions extensions{};
    Casts casts;
    TypeManager types;
    Callbacks callbacks;
    FileSystem files{};
    VTable<96> filesystem_table{typeid(FileSystem)};
    VTable<51> catalog_table{typeid(Catalog)};
    VTable<37> schema_table{typeid(Schema)};
    VTable<16> system_table{typeid(System)};

    explicit Graph(Module &module) {
        database.manager = &manager;
        database.types = &types;
        types.casts = &casts;
        casts.config = &database.replacement_lock;
        database.callbacks = &callbacks;
        extensions.db = &database;
        database.extensions = &extensions;
        filesystem_table.methods.fill(no_files);
        files = {filesystem_table.methods.data(), &database, filesystem_table.methods.data(), &database};
        database.files = &files;
        database.settings.disable_loading(module);
        manager.db = &database;
        auto &system = *manager.system;
        system.self = manager.system;
        system.db = &database;
        system.entry.vptr = system_table.methods.data();
        system.catalog = system.parent_catalog = &catalog;
        catalog.attached = &system;
        catalog.vptr = catalog_table.methods.data();
        catalog_table.set(2, Catalog::no); // IsDuckCatalog
        catalog_table.set(9, Catalog::lookup);
        catalog_table.set(10, Catalog::no); // SupportsNestedSchemas

        auto &schema = catalog.schema;
        schema.module = &module;
        schema.catalog = &catalog;
        schema.entry.vptr = schema_table.methods.data();
        schema_table.set(11, Schema::parent_catalog);
        schema_table.set(12, Schema::parent_catalog);
        schema_table.set(16, Schema::parent_schema);
        schema_table.set(19, Schema::scan);
        // 2.0.1 added a Scan overload before the creation methods.
        constexpr size_t create = ConfigSize == 1624 ? 21 : 22;
        schema_table.set(create, Schema::create);
        schema_table.set(create + 4, Schema::create);
        // All use CreateInfo. The dispatcher reports skipped COPY, PRAGMA,
        // collation, coordinate system and custom type registrations by name.
        for (size_t slot = create + 5; slot <= create + 9; ++slot)
            schema_table.set(slot, Schema::create);
        schema_table.set(create + 10, Schema::lookup);
        auto parent = +[](FunctionEntry *f) { return f->catalog; };
        auto owner = +[](FunctionEntry *f) { return f->schema; };
        schema.functions.set(11, parent);
        schema.functions.set(12, parent);
        schema.functions.set(13, owner);
        schema.functions.set(14, owner);
    }
};

template<size_t ConfigSize> void attach(Module &module, void (*entry)(void *)) {
    auto graph = std::make_shared<Graph<ConfigSize>>(module);
    module.db = &graph->database;
    graph->database.self = std::shared_ptr<void>(graph, module.db);
    module.catalog = graph;
    auto initial = graph->callbacks.registry;
    Loader loader{module.db, module.name, {}, {}};
    entry(&loader);
    // A package can look up a just-created function, change its properties
    // or add overloads. Keep its complete catalog until registration finishes.
    // Publish only signatures that the Iceblood binder can distinguish.
    const auto &entries = graph->catalog.schema.entries;
    for (auto &fn : entries) {
        bool conflict = false;
        for (auto &other : entries) {
            if (fn->entry.kind != other->entry.kind && same_name(fn->name, other->name)) {
                conflict = true;
                break;
            }
        }
        if (conflict) module.skip(fn->name, "multiple function kinds share a name");
        else publish(module, fn->entry.kind, fn->name, fn->overloads);
    }
    if (!graph->casts.providers.empty() || !graph->casts.combine_rules.empty())
        module.skip(module.name, "custom cast rules are unavailable in Iceblood SQL");
    if (initial != graph->callbacks.registry)
        module.skip(module.name, "extension hooks are unavailable in Iceblood SQL");
    if (!graph->database.replacement_scans.empty())
        module.skip(module.name, "replacement scans are unavailable in Iceblood SQL");
}

} // namespace

void load_catalog(Module &module, void (*entry)(void *)) {
    if (module.version == "v2.0.0") attach<1624>(module, entry);
    else if (module.version == "v2.0.1") attach<1680>(module, entry);
    else throw std::runtime_error("unsupported C++ catalog ABI " + module.version);
}
}
