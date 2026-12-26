#include "catalog.hpp"
#include "client_services.hpp"
#include "config_services.hpp"
#include "context.hpp"
#include "engine_services.hpp"
#include "filesystem.hpp"
#include "registration.hpp"
#include "transactions.hpp"
#include "loaded.hpp"
#include "types.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <type_traits>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>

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

// The package can request the worker's heap allocator via BufferManager.
// There is no storage engine behind it. In particular, a package starting
// a nested database cannot allocate, pin or spill DuckDB blocks.
struct Buffers {
    Method *vptr;
    void *db;
    VTable<45> table{typeid(Buffers)};

    explicit Buffers(void *database) : db(database) {
        vptr = table.methods.data();
        table.methods.fill(+[] { throw std::runtime_error("DuckDB buffer management is unsupported"); });
        table.set(23, +[](Buffers *) { return allocator(); });
        table.set(31, +[](Buffers *) -> const std::string & {
            static const std::string empty;
            return empty;
        });
        auto no_temp = +[](Buffers *) { return false; };
        table.set(33, no_temp);
        table.set(34, no_temp);
        auto owner = +[](Buffers *self) { return self->db; };
        table.set(37, owner);
        table.set(38, owner);
    }
};

// ExternalFileCache::SetEnabled is compiled into packages. Keep the lock
// and key counts alive until all object cache entries have been released.
// The adapter reads local files directly, with no cached blocks.
struct ExternalFileCache {
    void *buffers = nullptr;
    std::atomic<bool> enabled{false};
    std::atomic<uint64_t> generation{0};
    std::unordered_map<std::string, uint64_t> keys;
    std::mutex lock;
};
static_assert(offsetof(ExternalFileCache, enabled) == 8 && offsetof(ExternalFileCache, generation) == 16);
static_assert(offsetof(ExternalFileCache, keys) == 24 && offsetof(ExternalFileCache, lock) == 80);
static_assert(sizeof(ExternalFileCache) == 128);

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

struct Validity {
    std::mutex lock;
    std::atomic<bool> invalid{false};
    std::string message;
    void *db;
};
static_assert(sizeof(Validity) == 96);

struct System {
    Entry entry{1, 9, "system"};
    std::weak_ptr<void> self;
    void *db;
    Validity validity;
    void *stored_path = nullptr, *storage = nullptr;
    void *catalog;
    void *transaction_manager = nullptr;
    int type = 2; // SYSTEM_DATABASE
    void *parent_catalog;
    void *storage_extension = nullptr;
    uint8_t recovery = 0;
    int visibility = 0;
    bool ephemeral = false, initial = false, closed = false, closing = false;
    std::shared_ptr<std::mutex> close_lock = std::make_shared<std::mutex>();
    std::optional<uint64_t> vacuum_threshold;
    std::unordered_map<std::string, Value> options;
    std::optional<std::string> path;
    std::string deleter;
    Value payload;
    std::string resource_type, resource_name, borrowed_resource;
    std::shared_ptr<void> grammar;
};
static_assert(offsetof(System, catalog) == 392 && sizeof(System) == 768);

struct Manager {
    void *db;
    std::shared_ptr<System> system = std::make_shared<System>();
    // The package has its own system catalog. Iceblood's SQL databases
    // are not DuckDB attachments, so there is no default attachment.
    std::mutex lock;
    std::unordered_map<std::string, std::shared_ptr<System>> attachments;
    std::string default_database;
    std::atomic<uint64_t> next_oid{3}, query{0}, transaction{0}, remote_count{0};
    std::mutex teardown_lock;
    std::vector<std::unique_ptr<void, Destroy>> pending;
    std::shared_ptr<void> paths;
};
static_assert(offsetof(Manager, system) == 8 && sizeof(Manager) == 280);

static_assert(sizeof(Extensions) == 144);

// A statically linked extension can reach the provider independently of
// the autoload settings. Refuse nested installation and loading there too.
struct NoExtensions {
    virtual ~NoExtensions() = default;
    virtual std::string name() const { return "none"; }
    virtual bool supported() const { return false; }
    virtual std::unique_ptr<void, Destroy> install(void *, void *, const std::string &, const std::string &,
                                                  void *, void *) {
        throw std::runtime_error("extension installation is disabled");
    }
    virtual void *open(const std::string &, const std::string &) {
        throw std::runtime_error("nested extension loading is disabled");
    }
    virtual void *lookup(void *, const std::string &) { return nullptr; }
    virtual std::string error() { return "nested extension loading is disabled"; }
};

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

// Package-created connections would run an embedded SQL engine. Only
// Iceblood's callback contexts can access the adapter's service graph.
struct ConnectionGuard {
    virtual ~ConnectionGuard() = default;
    virtual void opened(void *) { throw std::runtime_error("nested DuckDB connections are unsupported"); }
    virtual void closed(void *) {}
    virtual void begin_load(void *, const std::string &) {}
    virtual void loaded(void *, const std::string &) {}
    virtual void failed(void *, const std::string &, const void *) {}
};

// ExtensionCallbackManager uses copy-on-write.
// On the first registration the package publishes its own shared registry,
// and its deleter runs while the package is still loaded.
struct Callbacks {
    struct Registry {
        using Map = std::unordered_map<std::string, std::shared_ptr<void>>;
        std::vector<void *> before_grammar[2];
        Map grammar;
        std::vector<void *> before_storage[3];
        Map storage;
        std::vector<std::shared_ptr<void>> callbacks{std::make_shared<ConnectionGuard>()};
        Map profiler;
    };
    std::mutex lock;
    std::shared_ptr<void> registry = std::make_shared<Registry>();
    std::vector<std::string> schemas;
};
static_assert(sizeof(Callbacks) == 88 && sizeof(Callbacks::Registry) == 312);
static_assert(offsetof(Callbacks::Registry, storage) == 176 && offsetof(Callbacks::Registry, callbacks) == 232);

// The package reads configuration directly, including while constructing
// a connection. Empty strings, sets and maps must have live libstdc++ state.
struct AllowedPaths {
    std::unordered_set<std::string> paths;
};
struct CurrentPaths {
    std::unordered_set<std::string> paths, configuration_env;
};
template<size_t ConfigSize> struct Options {
    using Values = std::unordered_map<std::string, Value>;
    std::string database_path, database_type;
    uint8_t access_mode = 2; // READ_ONLY
    Values main_options;
    uint64_t checkpoint_size = 0;
    bool load_extensions = false;
    std::string repository;
    uint64_t max_memory = UINT64_MAX, max_swap = 0, threads = 1, async_threads = 0, http_capacity = 0;
    bool use_temp = false;
    std::string temp_directory;
    std::byte checkpoint_flags[8]{};
    std::string storage_version;
    std::byte storage_flags[24]{};
    std::set<uint8_t> disabled_optimizers;
    LogicalType variant;
    Values defaults;
    std::vector<std::string> extension_directories;
    uint8_t debug_init = 0, debug_order = 0;
    Values user_options, unrecognized;
    uint64_t flush_threshold = UINT64_MAX;
    bool legacy_variant = false;
    std::string user_agent, proxy;
    uint64_t header_size = 0;
    bool abort_on_wal_failure = false;
    std::conditional_t<ConfigSize == 1680, CurrentPaths, AllowedPaths> allowed;
    std::set<std::string> directories;
    std::unordered_set<std::string> configs;
    bool logging = false;
    uint8_t log_mode = 0, log_level = 30;
    std::string log_storage = "memory";
    std::unordered_set<std::string> enabled_types, disabled_types;
    uint64_t block_allocator_size = 0;
    std::optional<uint64_t> write_buffer;
};
static_assert(sizeof(Options<1624>) == 1008 && sizeof(Options<1680>) == 1064);

struct LinkedExtension {
    std::string name;
    std::function<void(void *)> load, callback;
};

// The size of DBConfig changed between the two supported patch releases.
template<size_t ConfigSize> struct Database {
    std::weak_ptr<void> self;
    std::mutex replacement_lock;
    std::vector<std::shared_ptr<void>> replacement_scans;
    void *file_system = nullptr, *secret_manager = nullptr;
    Allocator *alloc = allocator();
    void *block_allocator = nullptr;
    Options<ConfigSize> options;
    void *error_manager = nullptr;
    std::shared_ptr<Allocator> default_allocator{alloc, [](Allocator *) {}};
    std::shared_ptr<void> buffer_pool, config_buffer_manager, encryption, cache_entry, paths;
    Settings settings;
    std::vector<LinkedExtension> linked;
    std::conditional_t<ConfigSize == 1680, std::recursive_mutex, std::mutex> config_lock;
    std::mutex allowed_paths_lock, optimizers_lock;
    void *compression = nullptr, *encoding = nullptr, *arrow = nullptr;
    TypeManager *types;
    void *collations = nullptr, *indexes = nullptr;
    Callbacks *callbacks;
    bool user_config = false;
    void *http = nullptr;
    std::shared_ptr<void> provider = std::make_shared<NoExtensions>();
    std::shared_ptr<void> buffer_manager;
    Manager *manager;
    void *resource_types = nullptr, *resources = nullptr, *scheduler = nullptr;
    void *cache = nullptr, *connections = nullptr;
    Extensions *extensions;
    Validity validity;
    void *files = nullptr, *local_files = nullptr, *logger = nullptr;
    void *metrics = nullptr, *file_cache = nullptr, *results = nullptr, *parser = nullptr;
    // 2.0.1 added OSUtil before the two C extension entry points.
    void *other_services[ConfigSize == 1680 ? 3 : 2]{};
};
static_assert(sizeof(Database<1624>) == 1880 && sizeof(Database<1680>) == 1944);
// std::set makes these two records non-standard-layout. The adapter
// targets the GNU ABI, whose offsetof also supports these records.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(Options<1680>, extension_directories) == 432 && offsetof(Options<1680>, allowed) == 672);
static_assert(offsetof(Database<1680>, file_system) == 88 && offsetof(Database<1680>, secret_manager) == 96);
static_assert(offsetof(Database<1680>, error_manager) == 1184 && offsetof(Database<1680>, provider) == 1680);
static_assert(offsetof(Database<1680>, cache) == 1744 && offsetof(Database<1680>, connections) == 1752);
static_assert(offsetof(Database<1680>, file_cache) == 1896 && offsetof(Database<1624>, file_cache) == 1840);
static_assert(offsetof(Database<1680>, local_files) == 1872 && offsetof(Database<1680>, logger) == 1880);
static_assert(offsetof(Database<1624>, manager) == 1656 && offsetof(Database<1624>, default_allocator) == 1136);
static_assert(offsetof(Database<1680>, manager) == 1712 && offsetof(Database<1680>, default_allocator) == 1192);
static_assert(offsetof(Database<1680>, extensions) == 1760 && offsetof(Database<1680>, files) == 1864);
static_assert(offsetof(Database<1680>, types) == 1632 && offsetof(Database<1680>, callbacks) == 1656);
#pragma GCC diagnostic pop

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

using Definitions = std::vector<std::shared_ptr<const void>>;
enum class Conflict : uint8_t { error, ignore, replace, alter };
struct Parameter {
    std::string name;
    LogicalType type;
    std::shared_ptr<const void> default_value;
    uint8_t kind;

    uint8_t position_kind() const { return kind == layout::standard ? uint8_t(layout::positional) : kind; }
};
static_assert(sizeof(Parameter) == layout::parameter_size && offsetof(Parameter, kind) == layout::parameter_kind);

// Defaults, result types and names of positional parameters do not
// distinguish overloads. Keyword-only arguments can appear in any order.
bool same_overload(const void *a, const void *b) {
    if (!a || !b) throw std::runtime_error("missing C++ function definition");
    const auto &left = at<std::vector<Parameter>>(a, layout::signature);
    const auto &right = at<std::vector<Parameter>>(b, layout::signature);
    if (left.size() != right.size()) return false;
    auto next = right.begin();
    for (auto &arg : left) {
        if (arg.kind == layout::keyword) {
            auto match = std::find_if(right.begin(), right.end(), [&](auto &p) {
                return p.kind == layout::keyword && same_name(p.name, arg.name);
            });
            if (match == right.end() || !(match->type == arg.type)) return false;
        } else {
            while (next != right.end() && next->kind == layout::keyword) ++next;
            if (next == right.end() || next->position_kind() != arg.position_kind() || !(next->type == arg.type))
                return false;
            ++next;
        }
    }
    return true;
}

struct FunctionEntry {
    Entry entry;
    void *catalog;
    void *schema;
    std::byte dependencies[56]{};
    std::string alias;
    std::vector<Description> descriptions;
    std::string name;
    Definitions overloads;

    FunctionEntry(uint64_t oid, uint8_t kind, const std::string &name, void *catalog, void *schema)
        : entry(oid, kind, name), catalog(catalog), schema(schema), name(name) {}

    void alter(const Definitions &defs) {
        if (entry.kind == layout::aggregate)
            throw std::runtime_error("cannot alter C++ aggregate function " + name);
        // A duplicate in a later position must leave the original set intact.
        auto merged = overloads;
        for (const auto &def : defs) {
            auto match = std::find_if(merged.begin(), merged.end(), [&](auto &old) {
                return same_overload(old.get(), def.get());
            });
            if (match == merged.end()) {
                if (merged.size() >= 65535) throw std::runtime_error("too many C++ overloads");
                merged.push_back(def);
            } else if (entry.kind == layout::scalar) {
                *match = def;
            } else {
                throw std::runtime_error("C++ table function overload already exists: " + name);
            }
        }
        overloads.swap(merged);
    }
};
static_assert(offsetof(FunctionEntry, name) == 384 && sizeof(FunctionEntry) == 440);

struct Schema {
    Entry entry{2, 2, "main"};
    void *catalog;
    void *parent = nullptr;

    // Adapter state follows the last field visible to the extension.
    Module *module;
    bool published = false;
    std::vector<std::unique_ptr<FunctionEntry>> entries, replaced;
    VTable<16> functions{typeid(FunctionEntry)};

    FunctionEntry *find(uint8_t kind, const std::string &name) const {
        for (auto &fn : entries)
            if (fn->entry.kind == kind && same_name(fn->name, name)) return fn.get();
        return nullptr;
    }

    static FunctionEntry *lookup(Schema *self, Transaction, const void *info) {
        const auto &path = at<std::vector<std::string>>(info, 8);
        if (path.empty()) return nullptr;
        const auto kind = at<uint8_t>(info);
        const auto &name = path.back();
        if (auto *fn = self->find(kind, name)) return fn;
        // The host owns these metrics (pkg/engine/vectors.blood). Packages
        // can append overloads to a catalog entry. Host callbacks are never
        // exposed to them, and publication keeps Iceblood's implementation.
        if (self->published || kind != layout::scalar || !same_name(self->entry.name, "main")) return nullptr;
        for (auto metric : {"array_distance", "list_distance", "<->",
                            "array_cosine_distance", "list_cosine_distance", "<=>"}) {
            if (!same_name(name, metric)) continue;
            auto owned = std::make_unique<FunctionEntry>(self->entries.size() + self->replaced.size() + 3,
                                                         kind, name, self->catalog, self);
            owned->entry.vptr = self->functions.methods.data();
            auto *fn = owned.get();
            self->entries.push_back(std::move(owned));
            return fn;
        }
        return nullptr;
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
    static void *create(Schema *self, Transaction, void *info) { return self->add(info, true); }
    // The dedicated CreateTableFunction slot inserts directly. Only
    // CreateFunction dispatches ALTER to an existing overload set.
    static void *create_table(Schema *self, Transaction, void *info) { return self->add(info, false); }
    void *add(void *info, bool allow_alter) {
        if (published) throw std::runtime_error("C++ system catalog is read-only after registration");
        if (!info) throw std::runtime_error("missing C++ function registration");
        auto &m = *module;
        const auto &path = at<std::vector<std::string>>(info, layout::name_path);
        uint8_t kind = at<uint8_t>(info, layout::catalog_type);
        if (kind != layout::scalar && kind != layout::table && kind != layout::aggregate) {
            m.skip(path.empty() ? "" : path.back(), "unsupported catalog entry");
            return nullptr;
        }
        const auto &name = path.empty() ? at<std::string>(info, layout::function_set) : path.back();
        const auto conflict = at<Conflict>(info, 10);
        if (conflict > Conflict::alter) throw std::runtime_error("unknown C++ create conflict mode");
        const auto &defs = at<Definitions>(info, layout::function_set + layout::overloads);
        // Scalars and aggregates share a namespace. Table functions have
        // a separate set, even when Iceblood cannot publish both kinds.
        auto current = std::find_if(entries.begin(), entries.end(), [&](auto &fn) {
            return (fn->entry.kind == layout::table) == (kind == layout::table) && same_name(fn->name, name);
        });
        if (current != entries.end()) {
            if (conflict == Conflict::ignore) return nullptr;
            if (conflict == Conflict::error) throw std::runtime_error("C++ function already exists: " + name);
            if ((*current)->entry.kind != kind)
                throw std::runtime_error("conflicting C++ function kinds: " + name);
            if (conflict == Conflict::alter) {
                if (allow_alter) (*current)->alter(defs);
                return nullptr;
            }
        }

        if (defs.size() > 65535) throw std::runtime_error("too many C++ overloads");
        auto owned = std::make_unique<FunctionEntry>(entries.size() + replaced.size() + 3, kind, name, catalog, this);
        auto *fn = owned.get();
        fn->entry.vptr = functions.methods.data();
        fn->entry.extension = m.name;
        fn->alias = at<std::string>(info, 320);
        fn->descriptions = at<std::vector<Description>>(info, 352);
        fn->overloads = defs;
        if (current == entries.end()) {
            entries.push_back(std::move(owned));
        } else {
            // Keep pointers returned to earlier registration calls valid.
            replaced.push_back(std::move(*current));
            *current = std::move(owned);
        }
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
    static uint8_t lookup_rule(Catalog *, uint8_t) {
        throw std::runtime_error("DuckDB user catalog lookup is unsupported");
    }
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
    ExternalFileCache file_cache;
    std::shared_ptr<void> opener, files, local_files, config;
    Manager manager;
    std::shared_ptr<void> transactions;
    Catalog catalog;
    Extensions extensions;
    Casts casts;
    TypeManager types;
    Callbacks callbacks;
    std::shared_ptr<void> engine;
    VTable<51> catalog_table{typeid(Catalog)};
    VTable<37> schema_table{typeid(Schema)};
    VTable<16> system_table{typeid(System)};

    explicit Graph(Module &module) : extensions(&database, module) {
        database.buffer_manager = std::make_shared<Buffers>(&database);
        file_cache.buffers = database.buffer_manager.get();
        database.file_cache = &file_cache;
        database.manager = &manager;
        database.types = &types;
        types.casts = &casts;
        casts.config = &database.replacement_lock;
        database.callbacks = &callbacks;
        database.extensions = &extensions;
        database.validity.db = &database;
        database.settings.disable_loading(module);
        manager.db = &database;
        auto &system = *manager.system;
        system.self = manager.system;
        system.validity.db = system.db = &database;
        system.entry.vptr = system_table.methods.data();
        system.catalog = system.parent_catalog = &catalog;
        transactions = make_transaction_manager(&system);
        system.transaction_manager = transactions.get();
        catalog.attached = &system;
        catalog.vptr = catalog_table.methods.data();
        catalog_table.set(2, Catalog::no); // IsDuckCatalog
        catalog_table.set(7, +[](Catalog *) -> std::string { return "iceblood"; });
        catalog_table.set(9, Catalog::lookup);
        catalog_table.set(10, Catalog::no); // SupportsNestedSchemas
        catalog_table.set(ConfigSize == 1624 ? 42 : 43, Catalog::lookup_rule);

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
        schema_table.set(create + 4, Schema::create_table);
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

    // Service constructors and their package callbacks borrow the database.
    // Establish its shared identity before exposing any borrowed references.
    void connect(Module &module) {
        module.files = make_filesystem(module);
        database.file_system = module.files.get();
        opener = make_file_opener(module, nullptr);
        files = make_filesystem(module, opener.get());
        local_files = make_local_filesystem(module, opener.get());
        database.files = files.get();
        database.local_files = local_files.get();
        config = make_config_services(module);
        engine = make_engine_services(module);
    }
};

template<size_t ConfigSize> void attach(Module &module, void (*entry)(void *)) {
    auto graph = std::make_shared<Graph<ConfigSize>>(module);
    module.db = &graph->database;
    graph->database.self = std::shared_ptr<void>(graph, module.db);
    module.catalog = graph;
    graph->connect(module);
    auto initial = graph->callbacks.registry;
    {
        auto info = graph->extensions.current(module);
        std::lock_guard<std::mutex> loading(info->lock);
        Loader loader{module.db, info->orig_ext_name, info->alias, {}, "main", info.get()};
        entry(&loader);
        graph->catalog.schema.published = true;
        graph->extensions.finish(module, loader.description);
    }
    check_config_services(module, graph->config.get());
    // A package can look up a just-created function, change its properties
    // or add overloads. Keep its complete catalog until registration finishes.
    // Publish only signatures that the Iceblood binder can distinguish.
    const auto &entries = graph->catalog.schema.entries;
    for (auto &fn : entries) {
        if (fn->entry.extension.empty()) {
            if (!fn->overloads.empty()) module.skip(fn->name, "cannot extend an Iceblood built-in");
            continue;
        }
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

// GetDatabases(context) includes a temporary attachment even when there are
// no user databases. Give each client its own empty, read-only catalog. An
// extension can retain the attachment past the end of the callback.
std::shared_ptr<void> make_temporary_catalog(Module &module) {
    struct Temporary {
        std::shared_ptr<void> graph;
        System db;
        Catalog catalog;
        std::shared_ptr<void> transactions;
    };
    auto owner = std::make_shared<Temporary>();
    owner->graph = module.catalog;
    auto &manager = *at<Manager *>(module.db, module.version == "v2.0.0" ? 1656 : 1712);
    auto &db = owner->db;
    auto &catalog = owner->catalog;
    auto &source = *static_cast<Catalog *>(manager.system->catalog);
    std::shared_ptr<void> attachment(owner, &db);
    db.self = attachment;
    db.db = db.validity.db = module.db;
    db.entry.vptr = manager.system->entry.vptr;
    db.entry.name = "temp";
    db.entry.oid = 0;
    db.type = 3; // TEMP_DATABASE
    db.catalog = db.parent_catalog = &catalog;
    owner->transactions = make_transaction_manager(&db);
    db.transaction_manager = owner->transactions.get();
    catalog.attached = &db;
    catalog.vptr = source.vptr;
    catalog.schema.entry.vptr = source.schema.entry.vptr;
    catalog.schema.catalog = &catalog;
    catalog.schema.module = &module;
    catalog.schema.published = true;
    return attachment;
}

void load_catalog(Module &module, void (*entry)(void *)) {
    if (module.version == "v2.0.0") attach<1624>(module, entry);
    else if (module.version == "v2.0.1") attach<1680>(module, entry);
    else throw std::runtime_error("unsupported C++ catalog ABI " + module.version);
}
}
