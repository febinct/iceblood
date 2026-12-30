#include "catalog.hpp"
#include "catalog_relations.hpp"
#include "aggregates.hpp"
#include "profiling.hpp"
#include "copy.hpp"
#include "logging.hpp"
#include "macros.hpp"
#include "pragma.hpp"
#include "replacement.hpp"
#include "storage.hpp"
#include "aliases.hpp"
#include "casts.hpp"
#include "connection.hpp"
#include "wire.hpp"
#include "client_services.hpp"
#include "config_services.hpp"
#include "context.hpp"
#include "arrow_registry.hpp"
#include "csv.hpp"
#include "engine_services.hpp"
#include "filesystem.hpp"
#include "parser.hpp"
#include "registration.hpp"
#include "resources.hpp"
#include "transactions.hpp"
#include "loaded.hpp"
#include "types.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <new>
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

// Uncached reads and extension reservations share a non-spilling worker
// limit independent of the host query budget.
constexpr uint64_t buffer_limit = uint64_t{1} << 30;
struct Buffers {
    Method *vptr;
    void *db;
    VTable<45> table{typeid(Buffers)};
    std::weak_ptr<void> self;
    BufferBudget budget{buffer_limit};
    std::shared_ptr<void> pool = make_file_buffer_pool(buffer_limit);

    explicit Buffers(void *database) : db(database) {
        vptr = table.methods.data();
        table.methods.fill(+[] { throw std::runtime_error("DuckDB buffer management is unsupported"); });
        table.set(4, +[](Buffers *b, uint8_t tag, uint64_t size, bool disposable) {
            return allocate_file_buffer(b->self.lock(), tag, size, disposable, b->budget, b->pool.get());
        });
        table.set(12, unpin_file_buffer);
        table.set(13, +[](Buffers *b) { return b->budget.used.load(); });
        table.set(14, +[](Buffers *) { return buffer_limit; }); // GetMaxMemory
        // GetUsedSwap counts only this buffer manager's spill files. File
        // buffers are never evicted to disk and the host owns its spills.
        table.set(15, +[](Buffers *) -> uint64_t { return 0; });
        table.set(23, +[](Buffers *) { return allocator(); });
        table.set(24, +[](Buffers *b, uint64_t bytes) { b->budget.reserve(b->pool.get(), bytes); });
        table.set(25, +[](Buffers *b, uint64_t bytes) { b->budget.release(b->pool.get(), bytes); });
        table.set(31, +[](Buffers *) -> const std::string & {
            static const std::string empty;
            return empty;
        });
        auto no_temp = +[](Buffers *) { return false; };
        table.set(33, no_temp);
        table.set(34, no_temp);
        table.set(36, +[](Buffers *b) { return b->pool.get(); });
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
    std::mutex lock;
    Names<std::shared_ptr<System>> attachments;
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
using Casts = CastRegistry;
struct TypeManager {
    decltype(&parse_type) parse = parse_type;
    Casts *casts;
};
static_assert(sizeof(Casts) == 96 && offsetof(Casts, map) == 72);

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
    uint64_t max_memory = buffer_limit, max_swap = 0, threads = 1, async_threads = 0, http_capacity = 0;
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

// NumberOfThreads reads these atomics in the package. Scans are
// synchronous on the worker. There are no background threads or queues.
struct ThreadPool {
    void *db;
    uint8_t kind;
    std::vector<void *> threads, markers;
    // RelaunchThreads runs during client cleanup. Only active includes
    // the calling thread; a nonzero request would start a background worker.
    std::atomic<uint64_t> requested, active;
    void *semaphore = nullptr;
};
struct Scheduler {
    void *db;
    std::mutex lock;
    ThreadPool *pools[2];
    void *queues[2]{};
    ThreadPool regular, async;

    explicit Scheduler(void *database)
        : db(database), pools{&regular, &async}, regular{db, 0, {}, {}, 0, 1}, async{db, 1, {}, {}, 0, 0} {}
};
static_assert(offsetof(Scheduler, pools) == 56);
static_assert(offsetof(ThreadPool, requested) == 64 && offsetof(ThreadPool, active) == 72);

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
    void *callbacks = nullptr;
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

constexpr IdentifierEqual same_name{};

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

// Scalar, aggregate and window functions share a CatalogSet. Packages use
// TryGetFunction (a scalar lookup) to inspect other kinds in that set too.
constexpr uint8_t window_function = layout::window;
bool same_set(uint8_t a, uint8_t b) {
    auto function = [](uint8_t kind) {
        return kind == layout::scalar || kind == layout::aggregate || kind == window_function;
    };
    return a == b || (function(a) && function(b));
}

// A package can copy a host declaration to annotate it or change its bind
// callback. Supply live C++ objects for the entire ScalarFunction copy, but
// no callable address: only Iceblood can bind and execute its built-ins.
struct ScalarDeclaration {
    virtual ~ScalarDeclaration() = default;
    std::string name, extra;
    std::vector<std::string> path;
    std::string empty;
    std::vector<Parameter> parameters;
    std::shared_ptr<void> options;
    LogicalType result;
    uint8_t stability = 0, nulls = 1, errors = 0, properties[4]{};
    std::function<void()> execute;
    Method callbacks[15]{};
    std::shared_ptr<void> info;
    std::vector<uint8_t> argument_properties;
};
static_assert(sizeof(ScalarDeclaration) == 376);

// pkg/engine/moments.blood handles either a constant format or a list of
// formats. The result can specialize at bind time for zones and nanoseconds.
Definitions timestamp_parsers(const std::string &name) {
    Module types;
    auto text = make_type(types, IB_VARCHAR);
    auto formats = make_type(types, types.shape(IB_LIST, {{"", IB_VARCHAR}}));
    Definitions declarations;
    for (bool list : {false, true}) {
        auto fn = std::make_shared<ScalarDeclaration>();
        fn->name = name;
        fn->path = {"system", "main", name};
        fn->errors = name == "strptime";
        fn->parameters = {{"text", text, {}, layout::standard},
                          {list && fn->errors ? "format-list" : "format", list ? formats : text, {}, layout::standard}};
        fn->result = make_type(types, IB_TIMESTAMP);
        declarations.push_back(std::move(fn));
    }
    return declarations;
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

    void alter(const Definitions &defs, bool host_aggregate) {
        if ((entry.kind == layout::aggregate && !host_aggregate) || entry.kind == window_function)
            throw std::runtime_error("cannot alter C++ aggregate or window function " + name);
        // An aggregate package can supply some or all of the host signatures
        // plus new overloads. Only the original defaults can be replaced.
        std::unordered_set<const void *> defaults;
        if (host_aggregate)
            for (auto &def : overloads) defaults.insert(def.get());
        // A duplicate in a later position must leave the original set intact.
        auto merged = overloads;
        for (const auto &def : defs) {
            auto match = std::find_if(merged.begin(), merged.end(), [&](auto &old) {
                return same_overload(old.get(), def.get());
            });
            if (match == merged.end()) {
                if (merged.size() >= 65535) throw std::runtime_error("too many C++ overloads");
                merged.push_back(def);
            } else if (entry.kind == layout::scalar || defaults.erase(match->get())) {
                *match = def;
            } else if (host_aggregate) {
                throw std::runtime_error("C++ aggregate function overload already exists: " + name);
            } else {
                throw std::runtime_error("C++ table function overload already exists: " + name);
            }
        }
        overloads.swap(merged);
    }
};
static_assert(offsetof(FunctionEntry, name) == 384 && sizeof(FunctionEntry) == 440);

// DuckSchemaEntry::GetCatalogSet and CatalogSet::SetDefaultGenerator are
// nonvirtual. The package writes a unique_ptr while holding the set lock.
// Entries generated on demand have the package's own deleting destructor.
struct CatalogSet {
    struct Less {
        bool operator()(const std::string &a, const std::string &b) const {
            auto upper = [](unsigned char c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c; };
            return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
                [&](char x, char y) { return upper(x) < upper(y); });
        }
    };
    using Owned = std::unique_ptr<Entry, Destroy>;
    void *catalog = nullptr;
    std::mutex lock;
    std::map<std::string, Owned, Less> entries;
    std::unique_ptr<void, Destroy> generator;

    template<class F> F method(size_t slot) {
        return at<F>(at<void *>(generator.get()), slot * sizeof(void *));
    }
    bool complete() const { return !generator || at<std::atomic<bool>>(generator.get(), 16); }

    Entry *coordinate(Transaction tx, const std::string &name) {
        std::unique_lock<std::mutex> guard(lock);
        auto found = entries.find(name);
        if (found != entries.end()) return found->second.get();
        if (complete()) return nullptr;
        // Unless the generator requests serialization it may recursively
        // consult the catalog. A concurrent lookup can populate our entry.
        auto *source = generator.get();
        auto create = method<Owned (*)(void *, Transaction, const std::string &)>(3);
        if (!method<bool (*)(void *)>(5)(source)) guard.unlock();
        auto entry = create(source, tx, name);
        if (!entry) return nullptr;
        if (entry->kind != 10 || !same_name(name, entry->name))
            throw std::runtime_error("invalid generated coordinate system");
        entry->set = this;
        entry->timestamp = 0;
        if (!guard.owns_lock()) guard.lock();
        auto result = entries.try_emplace(entry->name, std::move(entry));
        return result.first->second.get();
    }

    void scan_coordinates(const Transaction *tx, const std::function<void(Entry &)> &visit) {
        std::unique_lock<std::mutex> guard(lock);
        if (tx && !complete()) {
            auto names = method<std::vector<std::string> (*)(void *)>(4)(generator.get());
            guard.unlock();
            for (const auto &name : names) {
                if (!coordinate(*tx, name)) throw std::runtime_error("missing generated coordinate system: " + name);
            }
            guard.lock();
            at<std::atomic<bool>>(generator.get(), 16) = true;
        }
        for (auto &item : entries) visit(*item.second);
    }
};
static_assert(sizeof(CatalogSet) == 112);

// DuckSchemaEntry::AddEntry can run entirely inside a package. A system
// entry has no dependency edges but still goes through the dependency
// manager, the catalog write lock and the schema's catalog set.
struct Dependencies {
    void *catalog;
    CatalogSet subjects, dependents;
    explicit Dependencies(void *owner) : catalog(owner) { subjects.catalog = dependents.catalog = owner; }
};
static_assert(sizeof(Dependencies) == 232);

struct Schema {
    Entry entry{2, 2, "main"};
    void *catalog;
    void *parent = nullptr;
    CatalogSet sets[10], coordinates;

    void set_catalog(void *owner) {
        catalog = coordinates.catalog = owner;
        for (auto &set : sets) set.catalog = owner;
    }

    // Adapter state follows the last field visible to the extension.
    Module *module;
    bool published = false;
    TypeRegistry<Entry> types;
    // A client sees its own immutable names and column lists. Pointers from
    // a lookup or scan remain valid through the catalog transaction.
    std::vector<std::shared_ptr<duckdb::CatalogEntry>> relations;
    std::vector<decltype(relations)> old_relations;
    uint64_t listed = 0;
    void load_relations();

    std::vector<std::unique_ptr<FunctionEntry>> entries, replaced;
    VTable<16> functions{typeid(FunctionEntry)};

    // Host declarations can acquire package overloads. Preserve the
    // original set to distinguish a lookup from an attempted replacement.
    std::unordered_map<FunctionEntry *, Definitions> builtins;
    // Reusing a definition under a new name is a new registration.
    std::unordered_map<const Entry *, DefinitionOwners> owners;

    FunctionEntry *builtin(uint8_t kind, const std::string &name, Definitions defs) {
        auto oid = entries.size() + replaced.size() + types.count() + 3;
        auto owned = std::make_unique<FunctionEntry>(oid, kind, name, catalog, this);
        auto *fn = owned.get();
        fn->entry.vptr = functions.methods.data();
        fn->overloads = std::move(defs);
        entries.push_back(std::move(owned));
        builtins.emplace(fn, fn->overloads);
        return fn;
    }

    // Private AddEntry writes into these maps. Keep the original objects
    // (and their package destructors) alive through the last callback.
    const CatalogSet *direct_set(uint8_t kind) const {
        if (kind == layout::table) return &sets[3];
        if (same_set(kind, layout::scalar)) return &sets[6];
        return nullptr;
    }
    Entry *find(uint8_t kind, const std::string &name) const {
        for (auto &fn : entries)
            if (same_set(kind, fn->entry.kind) && same_name(fn->name, name)) return &fn->entry;
        if (auto *set = direct_set(kind)) {
            auto it = set->entries.find(name);
            if (it != set->entries.end() && !it->second->deleted && same_set(kind, it->second->kind))
                return it->second.get();
        }
        return nullptr;
    }

    static void *lookup(Schema *self, Transaction tx, const void *info) {
        const auto &path = at<std::vector<std::string>>(info, 8);
        if (path.empty()) return nullptr;
        const auto kind = at<uint8_t>(info);
        const auto &name = path.back();
        if (kind == 8) return self->types.find(name);
        if (kind == 10) return self->coordinates.coordinate(tx, name);
        if (kind == 1 || kind == 3) {
            self->load_relations();
            for (auto &relation : self->relations)
                if (same_name(relation->name, name)) return relation.get();
            return nullptr;
        }
        if (auto *fn = self->find(kind, name)) return fn;
        if (self->published || kind != layout::scalar || !same_name(self->entry.name, "main")) return nullptr;
        // Host operators and vector metrics are overload targets, not
        // extension entry points. Preserve the host implementation.
        for (auto builtin : {"+", "-", "*", "%", "||",
                             "array_distance", "list_distance", "<->",
                             "array_cosine_distance", "list_cosine_distance", "<=>",
                             "strptime", "try_strptime"}) {
            if (!same_name(name, builtin)) continue;
            Definitions defs;
            if (same_name(name, "strptime") || same_name(name, "try_strptime")) defs = timestamp_parsers(builtin);
            return self->builtin(kind, builtin, std::move(defs));
        }
        return nullptr;
    }

    static void scan(Schema *self, uint8_t kind, const std::function<void(Entry &)> &visit,
                     const Transaction *tx = nullptr) {
        if (kind == 10) return self->coordinates.scan_coordinates(tx, visit);
        if (kind == 8) return self->types.scan(visit);
        if (kind == 1 || kind == 3) {
            self->load_relations();
            // The scan callback accepts the common catalog entry prefix.
            auto snapshot = self->relations;
            for (auto &relation : snapshot) visit(at<Entry>(relation.get()));
            return;
        }
        size_t count = self->entries.size();
        for (size_t i = 0; i < count; ++i) {
            auto &e = self->entries[i]->entry;
            if (same_set(kind, e.kind)) visit(e);
        }
        if (auto *set = self->direct_set(kind))
            for (auto &item : set->entries)
                if (!item.second->deleted && same_set(kind, item.second->kind)) visit(*item.second);
    }

    static void *parent_catalog(Schema *self) { return self->catalog; }
    static void *parent_schema(Schema *self) { return self->parent; }
    void create_macro(Transaction tx, void *info);
    static void *create(Schema *self, Transaction tx, void *info) {
        if (self->published && info) {
            auto kind = at<uint8_t>(info, layout::catalog_type);
            if (kind == 30 || kind == 31) {
                self->create_macro(tx, info);
                // Session macros are owned by the host, like the macros
                // captured during registration. No worker entry is retained.
                return nullptr;
            }
        }
        return self->add(info, true);
    }
    // The dedicated CreateTableFunction slot inserts directly. Only
    // CreateFunction dispatches ALTER to an existing overload set.
    static void *create_table(Schema *self, Transaction, void *info) { return self->add(info, false); }
    void *add(void *info, bool allow_alter) {
        if (published) throw std::runtime_error("C++ system catalog is read-only after registration");
        if (!info) throw std::runtime_error("missing C++ function registration");
        auto &m = *module;
        // A statically linked library can run additional ExtensionLoaders
        // before its own entry point returns. The outer filename alone does
        // not identify the package that supplied a CreateInfo.
        RegistrationOwner registration(m, at<std::string>(info, layout::extension_name));
        const auto &path = at<std::vector<std::string>>(info, layout::name_path);
        uint8_t kind = at<uint8_t>(info, layout::catalog_type);
        auto oid = entries.size() + replaced.size() + types.count() + 3;
        if (kind == 8) return types.create(m, info, catalog, this, functions.methods.data(), oid);
        if (kind != layout::table && !same_set(kind, layout::scalar)) {
            const std::string name = path.empty() ? "" : path.back();
            if (!same_name(entry.name, "main")) {
                m.skip(entry.name + "." + name, "unsupported catalog entry in an extension schema");
                return nullptr;
            }
            bool handled = false;
            switch (kind) {
            case 28: handled = capture_pragma(m, kind, name, info); break;
            case 29: handled = capture_copy(m, kind, name, info); break;
            case 30:
            case 31: handled = capture_macro(m, kind, name, info); break;
            }
            if (!handled) m.skip(name, "unsupported catalog entry " + std::to_string(kind));
            return nullptr;
        }
        const auto &name = path.empty() ? at<std::string>(info, layout::function_set) : path.back();
        const auto conflict = at<Conflict>(info, 10);
        if (conflict > Conflict::alter) throw std::runtime_error("unknown C++ create conflict mode");
        const auto &defs = at<Definitions>(info, layout::function_set + layout::overloads);
        auto current = std::find_if(entries.begin(), entries.end(), [&](auto &fn) {
            return same_set(kind, fn->entry.kind) && same_name(fn->name, name);
        });
        if (current != entries.end()) {
            if (conflict == Conflict::ignore) return nullptr;
            // Engine aggregates are lookup defaults. An extension may
            // still register its own qualified aggregate (e.g. pkg.max).
            // Keep detecting duplicate registrations between packages.
            auto host = builtins.find(current->get());
            bool host_aggregate = kind == layout::aggregate && host != builtins.end() &&
                                  (*current)->entry.extension.empty() && (*current)->overloads == host->second;
            if (conflict == Conflict::error && !host_aggregate)
                throw std::runtime_error("C++ function already exists: " + name);
            if ((*current)->entry.kind != kind)
                throw std::runtime_error("conflicting C++ function kinds: " + name);
            if (conflict == Conflict::alter) {
                if (allow_alter) {
                    (*current)->alter(defs, host_aggregate);
                    if (host_aggregate) (*current)->entry.extension = m.owner();
                    for (auto &def : defs) owners[&(*current)->entry].try_emplace(def, m.owner());
                }
                return nullptr;
            }
        }

        if (defs.size() > 65535) throw std::runtime_error("too many C++ overloads");
        auto owned = std::make_unique<FunctionEntry>(oid, kind, name, catalog, this);
        auto *fn = owned.get();
        fn->entry.vptr = functions.methods.data();
        fn->entry.extension = m.owner();
        for (auto &def : defs) owners[&fn->entry].try_emplace(def, m.owner());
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
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(CatalogSet, lock) == 8 && offsetof(CatalogSet, entries) == 56 && offsetof(CatalogSet, generator) == 104);
static_assert(offsetof(Schema, catalog) == 256 && offsetof(Schema, coordinates) == 1392 && offsetof(Schema, module) == 1504);


struct LookupInfo {
    uint8_t kind;
    std::vector<std::string> path;
    std::string empty;
    void *at_clause = nullptr;
};
struct LookupResult {
    Schema *schema;
    void *entry;
    // ErrorData. An absent entry has no error when RETURN_NULL is requested.
    bool initialized = false;
    uint8_t type = 0;
    std::string message, formatted;
    std::unordered_map<std::string, std::string> extra;

    LookupResult(Schema *schema, void *entry) : schema(schema), entry(entry) {}
};
static_assert(offsetof(LookupInfo, at_clause) == 64 && sizeof(LookupResult) == 144);

// 2.0.1 prepended a mutex to the default table fields. Private catalog
// methods take the write lock directly, so both layouts need live objects.
struct CatalogData {
    std::string default_table, default_schema;
    std::unique_ptr<Dependencies> dependencies;
    std::mutex write_lock;
};
struct LockedCatalogData {
    std::mutex default_table_lock;
    CatalogData data;
};
struct CatalogFields {
    union {
        CatalogData legacy;
        LockedCatalogData current;
    };
    const bool patch;
    explicit CatalogFields(bool patch) : patch(patch) {
        if (patch) new (&current) LockedCatalogData{};
        else new (&legacy) CatalogData{};
    }
    ~CatalogFields() {
        if (patch) current.~LockedCatalogData();
        else legacy.~CatalogData();
    }
    CatalogData &data() { return patch ? current.data : legacy; }
};

struct Catalog {
    Method *vptr = nullptr;
    System *attached = nullptr;
    CatalogFields fields;
    Schema schema;
    bool live = false;
    uint64_t loaded = 0;
    std::vector<std::unique_ptr<Schema>> schemas;
    std::vector<decltype(schemas)> old_schemas;

    explicit Catalog(bool patch) : fields(patch) {}

    void init_schema(Schema &s, const std::string &name, uint64_t oid) {
        s.set_catalog(this);
        s.module = schema.module;
        s.published = true;
        s.entry.vptr = schema.entry.vptr;
        s.entry.name = name;
        s.entry.oid = oid;
        s.entry.temporary = attached->type == 3;
        s.entry.internal = false;
    }

    void require_registration() const {
        if (attached->type != 2 || schema.published)
            throw std::runtime_error("C++ catalog is read-only outside system registration");
    }
    static Dependencies *get_dependencies(Catalog *self) {
        self->require_registration();
        return self->fields.data().dependencies.get();
    }
    static Schema *create_schema(Catalog *self, Transaction, const void *info) {
        self->require_registration();
        if (!info || at<uint8_t>(info, layout::catalog_type) != 2 ||
            at<bool>(info, 11) || !at<bool>(info, 12))
            throw std::runtime_error("expected internal C++ extension schema");
        const auto &path = at<std::vector<std::string>>(info, layout::name_path);
        // QualifiedName omits the empty catalog, but keeps the empty name.
        if ((path.size() != 2 && path.size() != 3) ||
            (path.size() == 3 && !path[0].empty() && !same_name(path[0], "system")) || !path.back().empty())
            throw std::runtime_error("invalid or nested C++ extension schema");
        const auto &name = path[path.size() - 2];
        if (name.empty() || name.size() > 4095 || name.find_first_of(".\0", 0, 2) != std::string::npos)
            throw std::runtime_error("invalid C++ extension schema name");
        if (!at<Names<std::unique_ptr<void, Destroy>>>(info, 320).empty())
            throw std::runtime_error("unsupported C++ extension schema options");
        auto conflict = at<Conflict>(info, 10);
        if (conflict != Conflict::error && conflict != Conflict::ignore)
            throw std::runtime_error("unsupported C++ schema conflict mode");
        if (self->find(name)) {
            if (conflict == Conflict::ignore) return nullptr;
            throw std::runtime_error("C++ schema already exists: " + name);
        }
        auto item = std::make_unique<Schema>();
        self->init_schema(*item, name, self->schemas.size() + 3);
        item->functions = self->schema.functions;
        item->entry.internal = true;
        item->entry.extension = item->module->name;
        item->published = false;
        self->schemas.push_back(std::move(item));
        return self->schemas.back().get();
    }

    void load_schemas() {
        auto epoch = ipc::catalog_epoch();
        if (loaded == epoch || !live || attached->type == 3) return;
        Query rows("select catalog_name, schema_name from information_schema.schemata", true);
        std::vector<std::unique_ptr<Schema>> result;
        for (uint64_t i = 0; i < rows.count(); ++i) {
            if (!same_name(rows.value(0, i).bytes(), attached->entry.name)) continue;
            auto name = rows.value(1, i).bytes();
            if (same_name(name, "main")) continue;
            auto s = std::make_unique<Schema>();
            init_schema(*s, name, result.size() + 3);
            result.push_back(std::move(s));
        }
        // A package can still hold raw entries from the prior listing.
        if (!schemas.empty()) old_schemas.push_back(std::move(schemas));
        schemas = std::move(result);
        loaded = epoch;
    }

    Schema *find(const std::string &name) {
        if (same_name(name, schema.entry.name)) return &schema;
        load_schemas();
        Schema *match = nullptr;
        for (auto &s : schemas) {
            if (!same_name(name, s->entry.name)) continue;
            if (match) throw std::runtime_error("ambiguous Iceblood schema: " + name);
            match = s.get();
        }
        return match;
    }

    // RegisterDBModify asks for a catalog identity before checking the
    // attachment and transaction flags. Fetch permissions lazily so normal
    // scalar callbacks need no additional host round trip. Iceblood has no
    // MVCC catalog version to supply to the package.
    static std::optional<uint64_t> version(Catalog *self, void *client) {
        // sql.kept_name folds db.main.f to db.f, which can denote a schema
        // in the session. Only the host's default macro namespace has an
        // unambiguous mapping. Never let USE redirect a replacement.
        auto *db = self->attached;
        if (self->live && client && ipc::has_query_host() && same_name(db->entry.name, "iceberg")) {
            Query current("select database_name from duckdb_databases() "
                          "where database_name = current_database() and current_schema() = 'main' and not readonly", true);
            if (current.count() == 1 && same_name(current.value(0, 0).bytes(), db->entry.name) &&
                allow_catalog_creation(*self->schema.module, client, db))
                db->type = 0; // READ_WRITE_DATABASE
        }
        return std::nullopt;
    }

    static bool no(Catalog *) { return false; }
    static uint8_t lookup_rule(Catalog *, uint8_t) { return 0; } // STANDARD
    static Schema *lookup(Catalog *self, Transaction, const void *lookup_info, uint8_t on_missing) {
        if (!lookup_info || at<uint8_t>(lookup_info) != 2)
            throw std::runtime_error("invalid C++ schema lookup");
        const auto &path = at<std::vector<std::string>>(lookup_info, 8);
        // GetSchema(context, catalog, schema) uses [catalog, "", schema].
        // A nonempty middle component would denote a nested namespace.
        bool qualified = path.size() == 2 || (path.size() == 3 && path[1].empty());
        if (path.size() == 1 || (qualified && (path[0].empty() || same_name(path[0], self->attached->entry.name)))) {
            if (auto *s = self->find(path.back())) return s;
        }
        if (on_missing == 1) return nullptr;
        throw std::runtime_error("C++ extension requested an unknown schema: " + self->attached->entry.name +
                                 "." + (path.empty() ? "" : path.back()));
    }
    static LookupResult lookup_entry(Catalog *self, Transaction tx, const LookupInfo &info) {
        if (info.at_clause) throw std::runtime_error("C++ catalog time travel is unsupported");
        auto &path = info.path;
        if (path.empty() || path.size() > 3) throw std::runtime_error("invalid C++ catalog lookup");
        auto *s = &self->schema;
        if (path.size() >= 2 && !path[path.size() - 2].empty()) s = self->find(path[path.size() - 2]);
        return {s, s ? Schema::lookup(s, tx, &info) : nullptr};
    }
    static void scan(Catalog *self, void *, std::function<void(Schema &)> visit) {
        self->load_schemas();
        // A visitor can issue nested SQL and enumerate the catalog again.
        std::vector<Schema *> snapshot;
        for (auto &s : self->schemas) snapshot.push_back(s.get());
        visit(self->schema);
        for (auto *s : snapshot) visit(*s);
    }
};
static_assert(offsetof(Catalog, attached) == 8);
static_assert(offsetof(Catalog, fields.legacy.dependencies) == 80 && offsetof(Catalog, fields.legacy.write_lock) == 88);
static_assert(offsetof(Catalog, fields.current.data.dependencies) == 128 &&
              offsetof(Catalog, fields.current.data.write_lock) == 136);
#pragma GCC diagnostic pop

// DuckDB stores user tables and views in a single namespace. A name-only
// lookup must also work for tables whose column types Iceblood cannot export.
std::string quote_identifier(const std::string &s) {
    std::string out(1, '"');
    for (char c : s) {
        if (!c) throw std::runtime_error("NUL in Iceblood identifier");
        if (c == '"') out += c;
        out += c;
    }
    return out + '"';
}

std::string describe(const duckdb::StandardEntry &entry) {
    auto &catalog = *static_cast<Catalog *>(entry.catalog);
    auto &schema = *static_cast<Schema *>(entry.schema);
    auto prefix = quote_identifier(catalog.attached->entry.name) + "." +
                  quote_identifier(schema.entry.name) + ".";
    return "select * from " + prefix + quote_identifier(entry.name) + " limit 0";
}

struct Column {
    std::string name;
    LogicalType type;
    uint8_t compression = 0;
    uint64_t storage, index;
    uint8_t category = 0;
    void *expression = nullptr;
    Value comment;
    std::vector<std::pair<std::string, std::string>> tags;
    Names<size_t> tag_indexes;

    Column(const std::string &name, const LogicalType &type, uint64_t i)
        : name(name), type(type), storage(i), index(i) {}
};
struct Columns {
    std::vector<Column> columns;
    Names<uint64_t> indexes;
    std::vector<uint64_t> physical;
    bool duplicates = false;

    uint64_t find(const std::string &name, bool optional) const {
        auto it = indexes.find(name);
        if (it != indexes.end()) return it->second;
        if (optional) return UINT64_MAX;
        throw std::runtime_error("no such Iceblood column: " + name);
    }
};
static_assert(sizeof(Column) == 208 && sizeof(Columns) == 112);

struct Table final : duckdb::TableCatalogEntry, std::enable_shared_from_this<Table> {
    const uint64_t listed_at = ipc::catalog_epoch();
    mutable std::string identity;
    mutable std::unique_ptr<Columns> data;
    Table(Schema &s, uint64_t oid, const std::string &name)
        : TableCatalogEntry(oid, 1, name, s.entry.temporary, s.catalog, &s) {}

    const Columns &columns() const {
        if (data) return *data;
        if (listed_at != ipc::catalog_epoch()) throw std::runtime_error("stale Iceblood table lookup");
        auto &db = *static_cast<Catalog *>(catalog)->attached;
        identity = relation_identity(db.entry.name, static_cast<Schema *>(schema)->entry.name, name);
        Query q(describe(*this), true);
        auto result = std::make_unique<Columns>();
        for (size_t i = 0; i < q.names.size(); ++i) {
            if (!result->indexes.emplace(q.names[i], i).second)
                throw std::runtime_error("ambiguous Iceblood column: " + q.names[i]);
            result->columns.emplace_back(q.names[i], q.types.at(i), i);
            result->physical.push_back(i);
        }
        data = std::move(result);
        return *data;
    }
    bool HasGeneratedColumns() const override { return false; }
    Owned GetStatistics(void *, uint64_t) override { return {}; }
    VirtualColumns GetVirtualColumns() const override { return {}; }
    std::vector<uint64_t> GetRowIdColumns() const override { return {}; }

    duckdb::TableFunction GetScanFunction(void *, std::unique_ptr<duckdb::FunctionData> &bind) override {
        auto &db = *static_cast<Catalog *>(catalog)->attached;
        auto &space = static_cast<Schema *>(schema)->entry.name;
        auto owner = db.self.lock();
        auto &cols = columns();
        if (!owner || identity.empty() || identity != relation_identity(db.entry.name, space, name))
            throw std::runtime_error("Iceblood table changed before scan bind");
        tables::Names names;
        for (auto &column : cols.columns) names.push_back(quote_identifier(column.name));
        std::string source = quote_identifier(db.entry.name) + "." + quote_identifier(space) + ".";
        return bind_catalog_scan(shared_from_this(), std::move(owner), db.entry.name, space, identity,
                                 source + quote_identifier(name), std::move(names), bind);
    }
    duckdb::TableFunction GetScanFunction(void *client, std::unique_ptr<duckdb::FunctionData> &bind,
                                          const void *lookup) override {
        if (!lookup) throw std::runtime_error("missing Iceblood table lookup");
        auto &info = *static_cast<const LookupInfo *>(lookup);
        if (info.at_clause) throw std::runtime_error("C++ catalog time travel is unsupported");
        auto &path = info.path;
        auto &db = *static_cast<Catalog *>(catalog)->attached;
        auto &space = static_cast<Schema *>(schema)->entry.name;
        if (info.kind != 1 || path.empty() || path.size() > 3 || !same_name(path.back(), name) ||
            (path.size() >= 2 && !path[path.size() - 2].empty() && !same_name(path[path.size() - 2], space)) ||
            (path.size() == 3 && !path[0].empty() && !same_name(path[0], db.entry.name)))
            throw std::runtime_error("mismatched Iceblood table lookup");
        return GetScanFunction(client, bind);
    }
    bool ColumnExists(const std::string &name) const override { return columns().indexes.count(name) != 0; }
    const void *GetColumn(const std::string &name) const override {
        auto &list = columns();
        return &list.columns.at(list.find(name, false));
    }
    const void *GetColumn(uint64_t i) const override { return &columns().columns.at(i); }
    std::vector<LogicalType> GetTypes() const override {
        std::vector<LogicalType> types;
        for (auto &col : columns().columns) types.push_back(col.type);
        return types;
    }
    const void *GetColumns() const override { return &columns(); }
    uint64_t GetColumnIndex(std::string &name, bool optional) const override {
        auto &list = columns();
        auto index = list.find(name, optional);
        if (index != UINT64_MAX) name = list.columns.at(index).name;
        return index;
    }
};

struct View final : duckdb::ViewCatalogEntry {
    View(Schema &s, uint64_t oid, const std::string &name)
        : ViewCatalogEntry(oid, 3, name, s.entry.temporary, s.catalog, &s) {}
    std::shared_ptr<Info> GetColumnInfo() const override {
        std::lock_guard<std::mutex> guard(lock);
        if (!data) {
            Query q(describe(*this), true);
            data = std::make_shared<Info>(Info{q.types, q.names});
            state = 0;
        }
        return data;
    }
};

// Packages can bind CREATE MACRO before passing it to CreateFunction.
// Preserve the host transaction, including rollback and read-only checks.
void Schema::create_macro(Transaction tx, void *info) {
    auto &owner = *static_cast<Catalog *>(catalog);
    if (!owner.live || !ipc::has_query_host() || !creating_catalog_entry(tx.transaction, owner.attached))
        throw std::runtime_error("C++ catalog transaction is read-only");
    const auto &path = at<std::vector<std::string>>(info, layout::name_path);
    if (path.size() != 3 || !same_name(path[0], owner.attached->entry.name) || !same_name(path[1], entry.name) ||
        !same_name(entry.name, "main") || path[2].find('.') != std::string::npos || at<bool>(info, 11) || at<bool>(info, 12))
        throw std::runtime_error("invalid bound session macro");
    auto conflict = at<Conflict>(info, 10);
    if (conflict > Conflict::replace) throw std::runtime_error("unsupported session macro conflict mode");
    auto sql = macro_statement(at<uint8_t>(info, layout::catalog_type), path[2], info);
    std::string prefix = conflict == Conflict::replace ? "create or replace macro " : "create macro ";
    if (conflict == Conflict::ignore) prefix += "if not exists ";
    sql.replace(0, sizeof("create macro ") - 1, prefix);

    // MacroFunction::ToSQL belongs to the package. Ask the same parser
    // that will execute its output to reject appended statements first.
    ib_query_result parsed{};
    if (!ipc::extract(sql, parsed)) throw std::runtime_error("host SQL extraction unavailable");
    std::unique_ptr<void, decltype(parsed.release)> release(parsed.owner, parsed.release);
    if (parsed.count != 1) throw std::runtime_error("expected exactly one CREATE MACRO");
    Query staged(sql);
    ipc::invalidate_catalog();
}

void Schema::load_relations() {
    auto &owner = *static_cast<Catalog *>(catalog);
    auto epoch = ipc::catalog_epoch();
    if (listed == epoch || !owner.live) return;
    Query rows("select table_catalog, table_schema, table_name, table_type from information_schema.tables", true);
    std::vector<std::shared_ptr<duckdb::CatalogEntry>> result;
    for (uint64_t i = 0; i < rows.count(); ++i) {
        if (!same_name(rows.value(0, i).bytes(), owner.attached->entry.name) ||
            !same_name(rows.value(1, i).bytes(), entry.name)) continue;
        auto name = rows.value(2, i).bytes();
        auto oid = i + 1;
        if (rows.value(3, i).bytes() == "VIEW") result.push_back(std::make_shared<View>(*this, oid, name));
        else result.push_back(std::make_shared<Table>(*this, oid, name));
    }
    if (!relations.empty()) old_relations.push_back(std::move(relations));
    relations = std::move(result);
    listed = epoch;
}

// Package binders ask for a collation even for a binary-comparable key.
// Iceblood passes ordinary VARCHARs with binary comparison. For non-binary
// physical representations report the key function to the package binder,
// which may need to rewrite the argument or reject the call.
using Collation = std::vector<std::string> (*)(void *, const LogicalType &, int);
std::vector<std::string> collation_keys(void *, const LogicalType &type, int) {
    switch (type.id()) {
    case timetz_id: return {"timetz_byte_comparable"};
    case bit_id: return {"bitstring_byte_comparable"};
    case 27: return {"normalized_interval"};
    case variant_id: return {"variant_comparator"};
    default: return {};
    }
}

template<size_t ConfigSize> struct Graph {
    Module *owner;
    Database<ConfigSize> database;
    // Function and hook destructors can still ask which packages are loaded.
    Extensions extensions;
    std::vector<Collation> collations{collation_keys};
    Metrics metrics;
    ArrowRegistry arrow;
    Scheduler scheduler{&database};
    ExternalFileCache file_cache;
    std::shared_ptr<void> parser = make_parser_cache();
    std::shared_ptr<void> opener, files, local_files, resources, config;
    Manager manager;
    std::shared_ptr<void> transactions;
    Catalog catalog{ConfigSize == 1680};
    Casts casts;
    TypeManager types;
    std::shared_ptr<void> engine;
    VTable<51> catalog_table{typeid(Catalog)};
    VTable<37> schema_table{typeid(Schema)};
    VTable<16> system_table{typeid(System)};

    explicit Graph(Module &module) : owner(&module), extensions(&database, module) {
        auto buffers = std::make_shared<Buffers>(&database);
        buffers->self = buffers;
        // DatabaseInstance::GetBufferPool reads the configuration directly.
        // It must observe the same charges as BufferManager::GetBufferPool.
        database.buffer_pool = buffers->pool;
        database.buffer_manager = std::move(buffers);
        file_cache.buffers = database.buffer_manager.get();
        database.file_cache = &file_cache;
        database.arrow = &arrow;
        database.manager = &manager;
        database.parser = parser.get();
        database.scheduler = &scheduler;
        database.types = &types;
        database.collations = &collations;
        types.casts = &casts;
        casts.config = &database.replacement_lock;
        casts.fallback.bind = default_cast_binder(ConfigSize == 1680);
        database.extensions = &extensions;
        database.metrics = &metrics;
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
        catalog.fields.data().dependencies = std::make_unique<Dependencies>(&catalog);
        catalog.vptr = catalog_table.methods.data();
        catalog_table.set(2, Catalog::no); // IsDuckCatalog
        catalog_table.set(6, Catalog::version);
        catalog_table.set(7, +[](Catalog *) -> std::string { return "iceblood"; });
        catalog_table.set(8, Catalog::create_schema);
        catalog_table.set(9, Catalog::lookup);
        catalog_table.set(10, Catalog::no); // SupportsNestedSchemas
        catalog_table.set(11, +[](Catalog *c, void *, const std::string &name) { return c->find(name) != nullptr; });
        catalog_table.set(12, Catalog::scan);
        if constexpr (ConfigSize == 1680) {
            catalog_table.set(13, +[](Catalog *c, void *client, const void *) {
                std::vector<Schema *> result;
                Catalog::scan(c, client, [&](Schema &s) { result.push_back(&s); });
                return result;
            });
        }
        constexpr size_t rule = ConfigSize == 1624 ? 42 : 43;
        catalog_table.set(rule, Catalog::lookup_rule);
        catalog_table.set(rule + 1, +[](Catalog *) { return std::optional<std::string>("main"); });
        catalog_table.set(rule + 2, Catalog::get_dependencies);
        catalog_table.set(rule + 6, Catalog::lookup_entry);

        auto &schema = catalog.schema;
        schema.module = &module;
        schema.set_catalog(&catalog);
        schema.entry.vptr = schema_table.methods.data();
        schema_table.set(11, Schema::parent_catalog);
        schema_table.set(12, Schema::parent_catalog);
        schema_table.set(16, Schema::parent_schema);
        using Visit = std::function<void(Entry &)>;
        auto scan_client = +[](Schema *s, void *client, uint8_t kind, const Visit &visit) {
            Transaction tx{s->module->db, client, nullptr, 0, 1};
            Schema::scan(s, kind, visit, &tx);
        };
        schema_table.set(17, scan_client);
        schema_table.set(18, +[](Schema *s, Transaction tx, uint8_t kind, const Visit &visit) {
            Schema::scan(s, kind, visit, &tx);
        });
        schema_table.set(19, +[](Schema *s, uint8_t kind, const Visit &visit) { Schema::scan(s, kind, visit); });
        if constexpr (ConfigSize == 1680) {
            struct Scan { uint8_t kind; const Visit &visit; };
            schema_table.set(20, +[](Schema *s, void *client, const Scan &info) {
                Transaction tx{s->module->db, client, nullptr, 0, 1};
                Schema::scan(s, info.kind, info.visit, &tx);
            });
        }
        // 2.0.1 added a Scan overload before the creation methods.
        constexpr size_t create = ConfigSize == 1624 ? 21 : 22;
        schema_table.set(create, Schema::create);
        schema_table.set(create + 4, Schema::create_table);
        // All use CreateInfo. Report skipped COPY, PRAGMA, collation
        // and coordinate system registrations by name.
        for (size_t slot = create + 5; slot <= create + 9; ++slot)
            schema_table.set(slot, Schema::create);
        schema_table.set(create + 10, Schema::lookup);
        auto parent = +[](FunctionEntry *f) { return f->catalog; };
        auto owner = +[](FunctionEntry *f) { return f->schema; };
        schema.functions.set(11, parent);
        schema.functions.set(12, parent);
        schema.functions.set(13, owner);
        schema.functions.set(14, owner);
        // Packages can copy a table function at registration or look it
        // up during a scan, after the system catalog becomes read-only.
        schema.builtin(layout::table, "read_csv", csv_functions());
        schema.builtin(layout::scalar, "/", {division_definition(false)});
        schema.builtin(layout::scalar, "//", {division_definition(true)});
        for (const auto *name : {"max", "min", "any_value", "sum", "count", "count_star"})
            schema.builtin(layout::aggregate, name, aggregate_definitions(name));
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
        resources = make_resource_services(module);
        config = make_config_services(module);
        engine = make_engine_services(module);
    }
};

// AddFunctionOverload and private catalog writes need not go through
// Schema::add. Record new definitions after each package finishes, before
// the next entry point is allowed to mutate the same overload sets.
void record_owners(Module &module, Catalog &catalog) {
    auto record = [&](Schema &schema) {
        for (auto &fn : schema.entries) {
            auto host = schema.builtins.find(fn.get());
            for (auto &def : fn->overloads) {
                if (host != schema.builtins.end() &&
                    std::find(host->second.begin(), host->second.end(), def) != host->second.end()) continue;
                schema.owners[&fn->entry].try_emplace(def, module.name);
            }
        }
        for (auto kind : {layout::table, layout::scalar}) {
            for (auto &item : schema.direct_set(kind)->entries) {
                auto &entry = *item.second;
                if (entry.deleted || !same_set(entry.kind, kind) || !entry.internal) continue;
                RegistrationOwner registration(module, entry.extension);
                for (auto &def : at<Definitions>(&entry, offsetof(FunctionEntry, overloads)))
                    schema.owners[&entry].try_emplace(def, module.owner());
            }
        }
    };
    record(catalog.schema);
    for (auto &schema : catalog.schemas) record(*schema);
    if (module.loading_dependency)
        for (auto &item : registered_settings(module))
            module.setting_owners.try_emplace(item.first, module.name);
}

void publish_functions(Module &module, Catalog &catalog) {
    // The first matching schema wins for an unqualified reference. A table
    // lookup is independent of the scalar, aggregate and window namespace.
    std::vector<Schema *> path{&catalog.schema};
    for (auto &name : extension_schemas(module)) {
        auto *schema = catalog.find(name);
        if (!schema) throw std::runtime_error("unknown C++ extension search schema: " + name);
        if (std::find(path.begin(), path.end(), schema) == path.end()) path.push_back(schema);
    }
    auto visit = [&](Schema &schema) {
        auto emit = [&](const Entry &entry, const Definitions &overloads) {
            RegistrationOwner registration(module, entry.extension);
            const auto &name = entry.name;
            if (name.find('.') != std::string::npos)
                return module.skip(name, "unsupported function name");
            if (&schema != &catalog.schema) {
                publish(module, entry.kind, schema.entry.name + "." + name, overloads, schema.owners[&entry]);
                for (auto *candidate : path) {
                    if (candidate == &schema) return publish(module, entry.kind, name, overloads, schema.owners[&entry]);
                    if (candidate->find(entry.kind, name)) return;
                }
                return;
            }
            publish(module, entry.kind, name, overloads, schema.owners[&entry]);
        };
        for (auto &fn : schema.entries) {
            auto host = schema.builtins.find(fn.get());
            if (host != schema.builtins.end()) {
                if (fn->overloads == host->second) continue;
                // Never send host declarations back as package callbacks.
                Definitions added;
                for (const auto &def : fn->overloads)
                    if (std::find(host->second.begin(), host->second.end(), def) == host->second.end())
                        added.push_back(def);
                if (added.empty()) module.skip(fn->name, "cannot remove an Iceblood built-in");
                else emit(fn->entry, added);
            } else emit(fn->entry, fn->overloads);
        }
        for (auto kind : {layout::table, layout::scalar}) {
            for (auto &item : schema.direct_set(kind)->entries) {
                auto &entry = *item.second;
                if (entry.deleted) continue;
                if (!same_set(entry.kind, kind) || !entry.internal || !same_name(item.first, entry.name)) {
                    module.skip(item.first, "unsupported direct C++ catalog entry");
                    continue;
                }
                if (schema.find(kind, entry.name) != &entry)
                    throw std::runtime_error("conflicting C++ catalog entries: " + entry.name);
                emit(entry, at<Definitions>(&entry, offsetof(FunctionEntry, overloads)));
            }
        }
    };
    for (auto &schema : catalog.schemas) visit(*schema);
    visit(catalog.schema);
}

template<size_t ConfigSize> void attach(Module &module, void (*entry)(void *)) {
    auto graph = std::static_pointer_cast<Graph<ConfigSize>>(module.catalog);
    if (!graph) {
        graph = std::make_shared<Graph<ConfigSize>>(module);
        module.db = &graph->database;
        graph->database.self = std::shared_ptr<void>(graph, module.db);
        module.catalog = graph;
        graph->connect(module);
    } else if (graph->catalog.schema.published) {
        throw std::runtime_error("C++ system catalog is read-only after registration");
    }
    {
        auto info = graph->extensions.current(module);
        std::lock_guard<std::mutex> loading(info->lock);
        if (info->is_loaded) throw std::runtime_error("DuckDB extension already loaded: " + module.name);
        Loader loader{module.db, info->orig_ext_name, info->alias, {}, "main", info.get()};
        run_load_hooks(module, [&] {
            entry(&loader);
            graph->catalog.schema.published = !module.loading_dependency;
            for (auto &schema : graph->catalog.schemas) schema->published = !module.loading_dependency;
            graph->extensions.finish(module, loader.description);
        });
    }
    record_owners(module, graph->catalog);
    // The parent can still extend or replace a dependency's registrations.
    if (module.loading_dependency) return;
    check_config_services(module, graph->config.get());
    check_resource_services(module, graph->resources.get());
    // A package can look up a just-created function, change its properties
    // or add overloads. Keep its complete catalog until registration finishes.
    // Publish only signatures that the Iceblood binder can distinguish.
    publish_functions(module, graph->catalog);
    publish_macros(module);
    publish_pragmas(module);
    publish_copies(module);
    publish_filesystem(module);
    publish_logging(module);
    if (graph->casts.map) publish_casts(module, graph->casts.map, &graph->casts, ConfigSize == 1680);
    else if (!graph->casts.providers.empty()) module.skip(module.name, "unsupported custom cast provider");
    if (!graph->casts.combine_rules.empty()) module.skip(module.name, "custom type combination rules are unavailable");
    publish_replacements(module, graph->database.replacement_scans, graph->database.replacement_lock);
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(Graph<1624>, database) == sizeof(Module *));
static_assert(offsetof(Graph<1680>, database) == sizeof(Module *));
#pragma GCC diagnostic pop

Manager &databases(Module &m) { return *at<Manager *>(m.db, m.version == "v2.0.0" ? 1656 : 1712); }

std::shared_ptr<System> attachment(Module &module, const std::string &name, bool temporary) {
    struct Attachment {
        std::shared_ptr<void> graph;
        System db;
        Catalog catalog;
        std::shared_ptr<void> transactions;
        explicit Attachment(bool patch) : catalog(patch) {}
    };
    auto owner = std::make_shared<Attachment>(module.version == "v2.0.1");
    // The manager owns the user databases. Only a client owns temp.
    if (temporary) owner->graph = module.catalog;
    auto &manager = databases(module);
    auto &db = owner->db;
    auto &catalog = owner->catalog;
    auto &source = *static_cast<Catalog *>(manager.system->catalog);
    std::shared_ptr<System> result(owner, &db);
    db.self = result;
    db.db = db.validity.db = module.db;
    db.entry.vptr = manager.system->entry.vptr;
    db.entry.name = name;
    db.entry.oid = temporary ? 0 : manager.next_oid++;
    db.entry.internal = false;
    db.entry.temporary = temporary;
    db.type = temporary ? 3 : 1; // TEMP_DATABASE or READ_ONLY_DATABASE
    db.catalog = db.parent_catalog = &catalog;
    owner->transactions = make_transaction_manager(&db);
    db.transaction_manager = owner->transactions.get();
    catalog.attached = &db;
    catalog.vptr = source.vptr;
    catalog.live = ipc::has_query_host();
    catalog.schema.entry.vptr = source.schema.entry.vptr;
    catalog.schema.module = &module;
    catalog.init_schema(catalog.schema, "main", 2);
    return result;
}
} // namespace

Module &connection_module(void *db) {
    if (!db) throw std::runtime_error("missing C++ database");
    return *at<Module *>(static_cast<unsigned char *>(db) - sizeof(Module *));
}

const LogicalType *registered_type(Module &module, const std::string &name) {
    if (!module.db || !module.catalog) return nullptr;
    auto &catalog = *static_cast<Catalog *>(databases(module).system->catalog);
    if (auto *type = catalog.schema.types.lookup_type(name)) return type;
    for (auto &schema : extension_schemas(module)) {
        auto *entry = catalog.find(schema);
        if (entry) {
            if (auto *type = entry->types.lookup_type(name)) return type;
        }
    }
    return nullptr;
}

std::shared_ptr<void> make_storage_database(Module &module, const std::string &name,
                                            const std::string &path, void *extension) {
    auto db = std::make_shared<System>();
    auto &manager = databases(module);
    db->self = db;
    db->db = db->validity.db = module.db;
    db->entry.vptr = manager.system->entry.vptr;
    db->entry.name = name;
    db->entry.oid = manager.next_oid++;
    db->entry.internal = false;
    db->type = 1; // READ_ONLY_DATABASE
    db->parent_catalog = manager.system->catalog;
    db->storage_extension = extension;
    db->path = path;
    return db;
}

std::shared_ptr<void> make_temporary_catalog(Module &module) {
    return attachment(module, "temp", true);
}

std::vector<std::shared_ptr<void>> attached_catalogs(Module &module) {
    auto &manager = databases(module);
    std::lock_guard<std::mutex> guard(manager.lock);
    std::vector<std::shared_ptr<void>> result;
    result.reserve(manager.attachments.size());
    // The storage provider owns the transaction of an attached database.
    for (auto &item : manager.attachments)
        if (!item.second->storage_extension) result.push_back(item.second);
    return result;
}

std::string relation_identity(const std::string &database, const std::string &schema, const std::string &table) {
    auto literal = [](const std::string &name) {
        std::string out = "'";
        for (char c : name) {
            if (!c) throw std::runtime_error("NUL in Iceblood identifier");
            if (c == '\'') out += c;
            out += c;
        }
        return out + "'";
    };
    Query q("select token from iceblood_relation_identity(" + literal(database) + "," + literal(schema) +
            "," + literal(table) + ")", true);
    if (q.count() != 1 || q.types.size() != 1 || q.types[0].id() != 25)
        throw std::runtime_error("invalid Iceblood relation identity");
    auto token = q.value(0, 0);
    return token.is_null ? std::string{} : token.bytes();
}

// DatabaseManager::GetDatabase(name) reads its map in package code before
// the first virtual call. Publish a fresh set of attachments for this client.
// Older transactions retain the attachments they can still refer to.
std::string refresh_catalog(Module &module) {
    auto names = ipc::catalog();
    auto &manager = databases(module);
    Names<std::shared_ptr<System>> attachments;
    auto current = names.substr(0, names.find('\0'));
    for (size_t start = 0; start < names.size();) {
        auto end = names.find('\0', start);
        auto name = names.substr(start, end - start);
        if (name.empty() || same_name(name, "system") || same_name(name, "temp"))
            throw std::runtime_error("invalid Iceblood database name");
        auto added = attachments.emplace(name, attachment(module, name, false));
        if (!added.second) throw std::runtime_error("ambiguous Iceblood database name: " + name);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    std::lock_guard<std::mutex> guard(manager.lock);
    // Preserve the native attachment while the name remains visible. A
    // second client may open during a statement that already uses it.
    for (auto &item : manager.attachments)
        if (item.second->storage_extension && attachments.count(item.first)) attachments[item.first] = item.second;
    manager.attachments.swap(attachments);
    manager.default_database = current;
    return current.empty() ? "system" : current;
}

void load_catalog(Module &module, void (*entry)(void *)) {
    if (module.version == "v2.0.0") attach<1624>(module, entry);
    else if (module.version == "v2.0.1") attach<1680>(module, entry);
    else throw std::runtime_error("unsupported C++ catalog ABI " + module.version);
}
}
