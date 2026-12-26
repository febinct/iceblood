#include "config_services.hpp"
#include "catalog.hpp"
#include "http.hpp"
#include <algorithm>
#include <type_traits>
#include <deque>
#include <map>
#include <unordered_set>

namespace ibcpp {
namespace {
using Method = void (*)();
using Shared = std::shared_ptr<void>;
using Owned = std::unique_ptr<void, Destroy>;
using String = std::string;
template<class T> using Registry = std::unordered_map<String, T>;

// The package implements registration, duplicate checks and lookup. Keep
// provider metadata and the nested parameter types alive until unload.
struct SecretProvider {
    String type, provider;
    Method create;
    Registry<LogicalType> parameters;
};
struct ProviderSet {
    String type;
    Registry<SecretProvider> providers;
};
struct SecretType {
    String name;
    Method deserialize;
    String provider, extension;
};
struct SecretConfig {
    uint8_t persistence = 1; // temporary
    String path, default_path, storage;
    bool persistent = false;
};
struct Secrets {
    std::mutex lock;
    Registry<ProviderSet> functions;
    Registry<SecretType> types;
    Registry<Owned> stores;
    // The registry starts with no stores. Do not run the package's lazy
    // initializer, which would open local files and construct a catalog.
    std::atomic<bool> initialized{true};
    SecretConfig config;
    void *db;

    explicit Secrets(void *db) : db(db) {}
    [[noreturn]] static void unavailable() {
        throw std::runtime_error("persistent secrets are unavailable in Iceblood");
    }
    virtual ~Secrets() = default;
    virtual void enable(bool on) { if (on) unavailable(); }
    virtual void reset_enabled() {}
    virtual bool enabled() { return false; }
    virtual void set_storage(const String &) { unavailable(); }
    virtual void reset_storage() {}
    virtual String storage() { return {}; }
    virtual void set_path(const String &) { unavailable(); }
    virtual void reset_path() {}
    virtual String path() { return {}; }
};
static_assert(sizeof(SecretProvider) == 128 && sizeof(ProviderSet) == 88 && sizeof(SecretType) == 104);
static_assert(sizeof(SecretConfig) == 112 && sizeof(Secrets) == 352);

struct IndexType {
    String name;
    Method build[7];
    Shared info;
    Method plan, create;
};
struct Indexes {
    std::mutex lock;
    std::map<String, IndexType> types;
};
static_assert(sizeof(IndexType) == 120 && offsetof(IndexType, info) == 88);

struct DisabledSink {
    [[noreturn]] static void unavailable() { throw std::runtime_error("extension logging is disabled"); }
    virtual ~DisabledSink() = default;
    virtual String name() { return "none"; }
    virtual void write(int64_t, uint8_t, const String &, const String &, void *) { unavailable(); }
    virtual void write_chunk(void *, void *) { unavailable(); }
    virtual void flush_all() {}
    virtual void flush(uint8_t) {}
    virtual void truncate() { unavailable(); }
    virtual bool enabled(uint8_t) { return false; }
    virtual bool can_scan(uint8_t) { return false; }
    virtual Owned make_scan(uint8_t) const { unavailable(); }
    virtual bool scan(void *, void *) const { unavailable(); }
    virtual void start(void *) const { unavailable(); }
    virtual std::optional<uint64_t> count(uint8_t) const { return {}; }
    virtual Owned replace(void *, void *, uint8_t) { unavailable(); }
    virtual void configure(void *, void *) { unavailable(); }
};
struct LogType {
    String name;
    uint8_t level;
    bool structured;
    LogicalType type;
};
struct Logs {
    std::mutex lock;
    bool enabled = false;
    uint8_t mode = 0, level = 30;
    String storage = "none";
    std::unordered_set<String> include, exclude;
    Shared logger = std::make_shared<DisabledLogger>(this);
    Shared sink = std::make_shared<DisabledSink>();
    void *db;
    uint64_t next = 0;
    Registry<Shared> sinks;
    Registry<std::unique_ptr<LogType>> types;
};
static_assert(sizeof(LogType) == 48 && sizeof(Logs) == 360);
static_assert(offsetof(Logs, logger) == 200 && offsetof(Logs, sinks) == 248);

// Packages run the transport manager's nonvirtual code. They insert pool
// buckets directly into this map, and may leave reusable clients here until
// teardown. Destroy clients before releasing any provider publications.
struct ClientKey {
    uint64_t provider, connection, session, domain, origin_hash, config_hash;
};
struct KeyHash {
    // Only package code inserts or looks up buckets. Its libstdc++ nodes
    // include the cached hash because the hash operator can throw.
    size_t operator()(const ClientKey &) const = delete;
};
struct TransportConfig {
    String proxy;
    uint64_t port;
    String username, password;
    bool override_verify, verify;
};
struct ClientBucket {
    ClientKey key;
    String origin;
    TransportConfig config;
    std::vector<Owned> idle;
    uint64_t reserved;
    std::optional<uint64_t> non_empty_index;
};
struct Publication {
    Shared provider;
    uint8_t policy = 1; // EPHEMERAL
    uint64_t epoch = 0, connection = 0;
    bool poisoned = false;
};
struct Transport {
    std::mutex lock;
    std::vector<std::unique_ptr<Publication>> providers;
    uint64_t capacity = 16, reserved = 0;
    std::unordered_multimap<ClientKey, ClientBucket, KeyHash> buckets;
    std::vector<void *> idle;
    std::deque<void *> waiters;
    bool closed = false;
    uint64_t current = 0, next = 1;
    bool initialized = true;

    explicit Transport(Module &m) {
        providers.push_back(std::make_unique<Publication>(Publication{http::make_provider(m)}));
        buckets.reserve(capacity);
        idle.reserve(capacity);
    }
};
static_assert(sizeof(TransportConfig) == 112 && sizeof(ClientBucket) == 240 && sizeof(Publication) == 48);
static_assert(sizeof(Transport) == 280 && offsetof(Transport, current) == 256);

std::atomic<uint64_t> blocked_queries{0};

// A package's private ConnectionManager publishes its own ClientContext.
// Allow metadata and connection callbacks, but never let the package plan
// SQL on the worker's catalog. These callbacks cannot return a QueryResult.
// Guard both paths: Prepare can begin a transaction without a query, and
// Query can run in a transaction that has already begun.
struct PrivateState {
    static constexpr const char *reason = "private DuckDB query execution is unsupported";
    [[noreturn]] static void unavailable() {
        if (!blocked_queries.fetch_add(1, std::memory_order_relaxed))
            std::fputs("DuckDB partial: private DuckDB query execution is unsupported\n", stderr);
        throw std::runtime_error(reason);
    }
    virtual ~PrivateState() = default;
    virtual void query(void *) { unavailable(); }
    virtual void end() {}
    virtual void end(void *) {}
    virtual void end(void *, HookError *) {}
};
// 2.0.1 added three statement events before TransactionBegin.
struct StatementState : PrivateState {
    virtual void statement(void *) { unavailable(); }
    virtual void finish(void *) {}
    virtual void finish(void *, HookError *) {}
};
template<class Base> struct TransactionState : Base {
    virtual void begin(void *transaction, void *) {
        // BeginTransaction publishes current_transaction before notifying
        // observers. A second ExtractPlan on the same connection would skip
        // this callback. Invalidate only this transaction until rollback.
        if (transaction) {
            auto *validity = static_cast<uint8_t *>(transaction) + 24;
            std::lock_guard<std::mutex> guard(at<std::mutex>(validity));
            at<String>(validity, 56) = Base::reason;
            at<std::atomic<bool>>(validity, 48).store(true, std::memory_order_release);
        }
        Base::unavailable();
    }
    virtual void commit(void *, void *) {}
    virtual void rollback(void *, void *) {}
    virtual void rollback(void *, void *, HookError *) {}
    virtual bool can_rebind() { return false; }
    virtual int planning_error(void *, void *, HookError *) { return 0; }
    virtual int finalize_prepare(void *, void *, uint8_t) { return 0; }
    virtual int rebind(void *, void *, int) { return 0; }
    virtual void profile(void *) {}
    virtual void start_task(void *) {}
    virtual void stop_task(void *) {}
};

template<bool patch> struct ConnectionGuard {
    void *db;
    explicit ConnectionGuard(void *db) : db(db) {}
    virtual ~ConnectionGuard() = default;
    virtual void opened(void *client) {
        if (!client || at<Shared>(client, 16).get() != db)
            throw std::runtime_error("nested DuckDB connections require a matching client database");
        auto *registry = at<void *>(client, patch ? 80 : 56);
        if (!registry) throw std::runtime_error("missing private client state registry");
        // ConnectionManager holds its own lock here. Only mutate the
        // client's registry, including RegisteredStateManager's snapshot.
        using Base = std::conditional_t<patch, StatementState, PrivateState>;
        auto state = std::make_shared<TransactionState<Base>>();
        std::lock_guard<std::mutex> lock(at<std::mutex>(registry));
        auto &states = at<Registry<Shared>>(registry, 48);
        if (!states.emplace("iceblood.private_connection", std::move(state)).second)
            throw std::runtime_error("duplicate private connection state");
        std::atomic_store(&at<Shared>(registry, 104), Shared{});
        at<std::atomic<bool>>(registry, 120).store(true, std::memory_order_release);
    }
    // The context can outlive the connection. Its registry owns the guard
    // also when a subsequent open callback throws and closed is never called.
    virtual void closed(void *) {}
    virtual void begin_load(void *, const String &) {}
    virtual void loaded(void *, const String &) {}
    virtual void failed(void *, const String &, const void *) {}
};

// ExtensionCallbackManager publishes immutable snapshots. Copies must retain
// every category, including those only the package's own parser can use.
template<bool patch> struct Hooks {
    // 2.0.1 inserted pre_bind before post_bind and get_sql_value.
    struct Planner { Method methods[patch ? 3 : 2]; Shared info; };
    struct Optimizer { Method optimize, pre; Shared info; };
    using Map = std::unordered_map<String, Shared, IdentifierHash, IdentifierEqual>;
    std::vector<Shared> dialects;
    std::vector<ParserHook> parsers;
    Map grammars;
    std::vector<Planner> planners;
    std::vector<Optimizer> optimizers;
    std::vector<Shared> operators;
    Map storage;
    std::vector<Shared> callbacks;
    Map profilers;

    explicit Hooks(void *db) : callbacks{std::make_shared<ConnectionGuard<patch>>(db)} {}
};
struct Callbacks {
    std::mutex lock;
    Shared registry;
    std::vector<String> schemas;

    explicit Callbacks(const Module &m) {
        if (m.version == "v2.0.0") registry = std::make_shared<Hooks<false>>(m.db);
        else registry = std::make_shared<Hooks<true>>(m.db);
    }
    template<class F> void visit(const Module &m, F use) const {
        auto owner = std::atomic_load(&registry);
        if (m.version == "v2.0.0") use(at<Hooks<false>>(owner.get()));
        else use(at<Hooks<true>>(owner.get()));
    }
    template<class F> void add(const Module &m, F append) {
        std::lock_guard<std::mutex> guard(lock);
        visit(m, [&](const auto &current) {
            auto next = std::make_shared<std::decay_t<decltype(current)>>(current);
            append(*next);
            std::atomic_store(&registry, Shared(std::move(next)));
        });
    }
};
static_assert(sizeof(Callbacks) == 88 && sizeof(Hooks<true>) == 312 && sizeof(Hooks<false>) == 312);
static_assert(offsetof(Hooks<true>, parsers) == 24 && offsetof(Hooks<false>, parsers) == 24);
static_assert(offsetof(Hooks<true>, callbacks) == 232 && offsetof(Hooks<false>, callbacks) == 232);
static_assert(sizeof(Hooks<true>::Planner) == 40 && sizeof(Hooks<false>::Planner) == 32);
static_assert(sizeof(Hooks<true>::Optimizer) == 32);

Callbacks &callbacks(Module &m) {
    return *at<Callbacks *>(m.db, m.version == "v2.0.0" ? 1600 : 1656);
}

struct Services {
    Secrets secrets;
    std::map<uint16_t, String> errors;
    Indexes indexes;
    Logs logs;
    Transport http;
    Callbacks hooks;

    explicit Services(Module &m) : secrets(m.db), http(m), hooks(m) { logs.db = m.db; }
};

Settings &global(Module &m) {
    return at<Settings>(m.db, m.version == "v2.0.0" ? 1232 : 1288);
}

String fold(String key) {
    for (char &c : key)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return key;
}
}

void Settings::disable_loading(Module &module) {
    settings.resize(18);
    for (size_t i : {16, 17}) {
        auto &slot = settings[i];
        slot.first = true;
        slot.second.type = make_type(module, IB_BOOL);
        slot.second.is_null = false;
    }
    ++version;
    // Packages cache the global settings by address, version and UUID.
    // Distinguish successive databases even if an address is reused.
    static std::atomic<uint64_t> next{1};
    uuid.lo = next.fetch_add(1, std::memory_order_relaxed);
}

std::shared_ptr<void> make_config_services(Module &m) {
    auto services = std::make_shared<Services>(m);
    const size_t patch = m.version == "v2.0.0" ? 0 : 56;
    at<void *>(m.db, 96) = &services->secrets;
    at<void *>(m.db, 1128 + patch) = &services->errors;
    at<void *>(m.db, 1592 + patch) = &services->indexes;
    at<void *>(m.db, 1600 + patch) = &services->hooks;
    at<void *>(m.db, 1616 + patch) = &services->http;
    at<void *>(m.db, 1824 + patch) = &services->logs;
    return services;
}

void check_config_services(Module &m, void *services) {
    auto &s = *static_cast<Services *>(services);
    s.hooks.visit(m, [&](const auto &hooks) {
        if (!hooks.parsers.empty() || !hooks.dialects.empty() || !hooks.grammars.empty())
            m.skip(m.name, "parser extensions cannot change Iceblood SQL syntax");
        if (!hooks.planners.empty() || !hooks.optimizers.empty() || !hooks.operators.empty())
            m.skip(m.name, "planning hooks are unavailable in Iceblood SQL");
        if (!hooks.storage.empty()) m.skip(m.name, "storage hooks are unavailable in Iceblood SQL");
        if (!hooks.profilers.empty()) m.skip(m.name, "extension profiling is disabled");
    });
    if (!s.secrets.functions.empty() || !s.secrets.types.empty() || !s.secrets.stores.empty())
        m.skip(m.name, "secret providers are unavailable in Iceblood SQL");
    if (!s.indexes.types.empty())
        m.skip(m.name, "custom index types are unavailable in Iceblood SQL");
    if (!s.logs.sinks.empty() || !s.logs.types.empty())
        m.skip(m.name, "extension logging is disabled");
}

uint64_t private_query_attempts() {
    return blocked_queries.load(std::memory_order_relaxed);
}

std::vector<Shared> connection_hooks(Module &m) {
    auto registry = std::atomic_load(&callbacks(m).registry);
    const auto &hooks = at<std::vector<Shared>>(registry.get(), 232);
    // The adapter's guard is installed before any package code can append
    // callbacks. Never call the guard on one of our own worker connections.
    if (hooks.empty()) throw std::runtime_error("missing extension connection guard");
    for (const auto &hook : hooks)
        if (!hook) throw std::runtime_error("null extension callback");
    return {hooks.begin() + 1, hooks.end()};
}

void run_load_hooks(Module &m, const std::function<void()> &load) {
    auto *manager = at<Extensions *>(m.db, m.version == "v2.0.0" ? 1704 : 1760);
    auto info = manager->current(m);
    const auto &name = info->orig_ext_name;
    using Event = void (*)(void *, void *, const String &);
    auto notify = [&](size_t slot) {
        for (auto &hook : connection_hooks(m))
            at<Event>(at<void *>(hook.get()), slot * sizeof(void *))(hook.get(), m.db, name);
    };
    try {
        notify(4);
        load();
        notify(5); // Includes callbacks registered by this entry point.
    } catch (...) {
        // Finish publishes metadata before calling loaded observers. A
        // rejecting observer must leave only earlier dependencies loaded.
        info->is_loaded = false;
        info->install_info.reset();
        info->load_info.reset();
        if (m.version != "v2.0.0") info->file_path.clear();
        // Preserve the primary exception even if the error observer fails.
        const char *message = "unknown C++ extension exception";
        try { throw; } catch (const std::exception &e) { message = e.what(); } catch (...) {}
        HookError error(message);
        using Failed = void (*)(void *, void *, const String &, const HookError &);
        for (auto &hook : connection_hooks(m)) {
            try {
                at<Failed>(at<void *>(hook.get()), 6 * sizeof(void *))(hook.get(), m.db, name, error);
            } catch (...) {
                m.skip(m.name, "extension load failure callback threw");
            }
        }
        throw;
    }
}

void add_callback(Module &m, Shared callback) {
    if (!callback) throw std::runtime_error("null extension callback");
    callbacks(m).add(m, [&](auto &hooks) { hooks.callbacks.push_back(std::move(callback)); });
}

void add_parser(Module &m, ParserHook parser) {
    if (!parser.parse && !parser.override_parser) throw std::runtime_error("missing parser callback");
    callbacks(m).add(m, [&](auto &hooks) { hooks.parsers.push_back(std::move(parser)); });
}

void add_setting(Module &m, const String &name, Option option) {
    auto &config = global(m);
    std::lock_guard<std::mutex> lock(config.lock);
    const auto base = m.version == "v2.0.0" ? 140 : 144;
    option.index = base + config.parameters.size();
    if (config.parameters.emplace(name, std::move(option)).second) ++config.version;
}

std::vector<std::pair<String, Option>> registered_settings(Module &m) {
    std::vector<std::pair<String, Option>> result;
    {
        auto &config = global(m);
        std::lock_guard<std::mutex> lock(config.lock);
        result.assign(config.parameters.begin(), config.parameters.end());
    }
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) {
        return fold(a.first) < fold(b.first);
    });
    return result;
}

bool read_option(Module &m, const String &name, Option &option) {
    auto &config = global(m);
    std::lock_guard<std::mutex> lock(config.lock);
    auto match = config.parameters.find(name);
    if (match == config.parameters.end()) return false;
    option = match->second;
    return true;
}

void set_option(Module &m, void *client, const Option &option, uint8_t scope, const Value *value,
                const std::function<void(uint8_t, const Value *)> &prepare) {
    constexpr uint8_t SESSION = 2, GLOBAL = 3;
    auto resolved = scope ? scope : option.scope;
    if (!resolved) resolved = SESSION;
    if (!option.index || !client || at<Shared>(client, 16).get() != m.db ||
        (resolved != SESSION && resolved != GLOBAL))
        throw std::runtime_error("invalid extension setting scope");
    if (resolved == SESSION && !option.session)
        throw std::runtime_error("extension setting can only be set globally");
    if (resolved == GLOBAL && !option.global)
        throw std::runtime_error("extension setting can only be set per session");
    auto &config = global(m);
    const auto base = m.version == "v2.0.0" ? 140u : 144u;
    {
        std::lock_guard<std::mutex> lock(config.lock);
        if (*option.index < base || *option.index - base >= config.parameters.size())
            throw std::runtime_error("unregistered extension setting index");
    }
    auto target = value ? *value : option.value;
    if (value && !(target.type == option.type))
        throw std::runtime_error("extension setting requires its declared type");
    // Both callbacks can inspect other options, rewrite the value or reject
    // it. Do not hold the settings lock or publish anything until they return.
    if (option.set) {
        using Set = void (*)(void *, uint8_t, Value &);
        reinterpret_cast<Set>(option.set)(client, value ? scope : resolved, target);
    }
    if (option.info) {
        using Set = void (*)(void *, void *, uint8_t, Value &, bool);
        at<Set>(at<void *>(option.info.get()), 2 * sizeof(void *))(option.info.get(), client, resolved, target, !value);
    }
    if (value && !target.is_null && !(target.type == option.type))
        throw std::runtime_error("extension setting callback changed the declared type");
    // In 2.0.0 a session reset writes the adjusted default even when
    // NULL, and a global reset stores only non-NULL defaults. In 2.0.1
    // both clear the slot, so a session inherits subsequent global SETs.
    const bool store = value || (m.version == "v2.0.0" && (resolved == SESSION || !target.is_null));
    // A callback may enlarge the result beyond the wire limit. Finish
    // preparing its reply before publishing a changed global value.
    if (prepare) prepare(resolved, store ? &target : nullptr);
    auto update = [&](auto &slots) {
        auto index = *option.index;
        if (index >= slots.size()) {
            if (!store) return;
            slots.resize(index + 1);
        }
        slots[index] = {store, store ? std::move(target) : Value{}};
    };
    if (resolved == GLOBAL) {
        std::lock_guard<std::mutex> lock(config.lock);
        update(config.settings);
        ++config.version;
    } else {
        update(at<decltype(config.settings)>(client, m.version == "v2.0.0" ? 344 : 368));
    }
}

void *http_provider(Module &m) {
    if (!m.db) throw std::runtime_error("HTTP requires a database");
    auto *manager = at<Transport *>(m.db, m.version == "v2.0.0" ? 1616 : 1672);
    if (!manager) throw std::runtime_error("HTTP transport manager is unavailable");
    std::lock_guard<std::mutex> lock(manager->lock);
    if (manager->closed) throw std::runtime_error("HTTP transport manager is closed");
    return manager->providers.at(manager->current)->provider.get();
}

void *database_logger(Module &m) {
    if (!m.db) return nullptr;
    auto *logs = at<Logs *>(m.db, m.version == "v2.0.0" ? 1824 : 1880);
    return logs ? logs->logger.get() : nullptr;
}

uint8_t lookup_setting(Module &m, const String &name, Value &out, void *client) {
    constexpr uint8_t GLOBAL = 0, LOCAL = 1, INVALID = 3;
    if (!m.db) return INVALID;
    const bool legacy = m.version == "v2.0.0";
    auto &config = global(m);
    std::lock_guard<std::mutex> lock(config.lock);
    auto key = fold(name);
    auto lookup = [&](size_t index) -> uint8_t {
        if (client) {
            const auto &local = at<decltype(config.settings)>(client, legacy ? 344 : 368);
            if (index < local.size() && local[index].first) {
                out = local[index].second;
                return LOCAL;
            }
        }
        if (index < config.settings.size() && config.settings[index].first) {
            out = config.settings[index].second;
            return GLOBAL;
        }
        return INVALID;
    };
    if (auto option = config.parameters.find(name); option != config.parameters.end()) {
        const auto &def = option->second;
        if (def.index) {
            auto scope = lookup(*def.index);
            if (scope != INVALID) return scope;
        }
        if (def.value.is_null) return INVALID;
        out = def.value;
        return GLOBAL;
    }
    // FileOpener uses a subset of the built-in settings. Later indices
    // moved by two slots in 2.0.1. Unknown names must remain unset.
    if (key == "autoinstall_known_extensions") return lookup(16);
    if (key == "autoload_known_extensions") return lookup(17);
    const size_t shift = legacy ? 0 : 2;
    size_t index;
    if (key == "enable_external_access") index = 62 + shift;
    else if (key == "extension_directory") index = 75 + shift;
    else if (key == "file_search_path") index = 83 + shift;
    else if (key == "home_directory") index = 88 + shift;
    else if (key == "http_proxy_password" || key == "http_proxy_username") {
        client = nullptr; // proxy credentials are global-only
        index = (key == "http_proxy_password" ? 89 : 90) + shift;
    } else if (!legacy && key == "http_retry_quota_throttled") index = 93;
    else if (!legacy && key == "http_retry_throttled_wait_ms") index = 94;
    else return INVALID;
    auto scope = lookup(index);
    if (scope != INVALID) return scope;
    out = Value{};
    if (key == "enable_external_access" || key == "http_retry_quota_throttled") {
        out.type = make_type(m, IB_BOOL);
        out.is_null = false;
        out.data.lo = 1;
    } else if (key == "http_retry_throttled_wait_ms") {
        out.type = make_type(m, IB_UBIGINT);
        out.is_null = false;
        out.data.lo = 0;
    } else {
        out.type = make_type(m, IB_VARCHAR);
        out.set_bytes({});
    }
    return GLOBAL;
}
}

// The exported entry points share the stores used by statically linked
// packages. The layout of nontrivial arguments determines how the AArch64
// caller passes ownership, including the shared pointer inside a parser.
namespace duckdb {
#define EXPORT __attribute__((visibility("default")))
struct ClientContext;
struct DatabaseInstance;
struct Identifier;
struct LogicalType : ibcpp::LogicalType {};
struct Value;
struct ExtensionOption : ibcpp::Option {};
enum class SetScope : uint8_t;
using Setter = void (*)(ClientContext &, SetScope, Value &);
struct ExtensionCallbackManager;

struct DBConfig {
    EXPORT static DBConfig &GetConfig(DatabaseInstance &);
    EXPORT static DBConfig &GetConfig(ClientContext &);
    EXPORT static const DBConfig &GetConfig(const DatabaseInstance &);
    EXPORT static const DBConfig &GetConfig(const ClientContext &);
    EXPORT ExtensionCallbackManager &GetCallbackManager();
    EXPORT const ExtensionCallbackManager &GetCallbackManager() const;
    EXPORT void AddExtensionOption(const Identifier &, ExtensionOption);
    EXPORT void AddExtensionOption(const Identifier &, std::string, LogicalType, const Value &,
                                   Setter, SetScope, bool, bool);
    EXPORT bool HasExtensionOption(const Identifier &) const;
    EXPORT bool TryGetExtensionOption(const Identifier &, ExtensionOption &) const;
    EXPORT uint8_t TryGetCurrentSetting(const Identifier &, Value &) const;

    ibcpp::Module &module() const {
        return ibcpp::connection_module(reinterpret_cast<unsigned char *>(const_cast<DBConfig *>(this)) - 16);
    }
};

DBConfig &DBConfig::GetConfig(DatabaseInstance &db) { return ibcpp::at<DBConfig>(&db, 16); }
DBConfig &DBConfig::GetConfig(ClientContext &client) {
    return GetConfig(*ibcpp::at<std::shared_ptr<DatabaseInstance>>(&client, 16));
}
const DBConfig &DBConfig::GetConfig(const DatabaseInstance &db) { return GetConfig(const_cast<DatabaseInstance &>(db)); }
const DBConfig &DBConfig::GetConfig(const ClientContext &client) { return GetConfig(const_cast<ClientContext &>(client)); }

void DBConfig::AddExtensionOption(const Identifier &key, ExtensionOption option) {
    ibcpp::add_setting(module(), ibcpp::at<std::string>(&key), std::move(option));
}
void DBConfig::AddExtensionOption(const Identifier &key, std::string description, LogicalType type,
                                  const Value &value, Setter set, SetScope scope, bool debug, bool deprecated) {
    ExtensionOption option;
    option.description = std::move(description);
    option.type = type;
    option.value = ibcpp::at<ibcpp::Value>(&value);
    option.set = reinterpret_cast<void (*)()>(set);
    option.scope = uint8_t(scope);
    option.debug = debug;
    option.deprecated = deprecated;
    AddExtensionOption(key, std::move(option));
}
bool DBConfig::TryGetExtensionOption(const Identifier &key, ExtensionOption &option) const {
    return ibcpp::read_option(module(), ibcpp::at<std::string>(&key), option);
}
bool DBConfig::HasExtensionOption(const Identifier &key) const {
    ExtensionOption option;
    return TryGetExtensionOption(key, option);
}
uint8_t DBConfig::TryGetCurrentSetting(const Identifier &key, Value &result) const {
    return ibcpp::lookup_setting(module(), ibcpp::at<std::string>(&key), ibcpp::at<ibcpp::Value>(&result));
}

struct PhysicalSet {
    EXPORT static void SetExtensionVariable(ClientContext &, const Identifier &, ExtensionOption &, SetScope, const Value &);
    EXPORT static void SetExtensionVariable(ClientContext &, ExtensionOption &, SetScope, const Value &);
};
void PhysicalSet::SetExtensionVariable(ClientContext &client, const Identifier &, ExtensionOption &option,
                                       SetScope scope, const Value &value) {
    SetExtensionVariable(client, option, scope, value);
}
void PhysicalSet::SetExtensionVariable(ClientContext &client, ExtensionOption &option, SetScope scope, const Value &value) {
    ibcpp::set_option(DBConfig::GetConfig(client).module(), &client, option, uint8_t(scope), &ibcpp::at<ibcpp::Value>(&value));
}

template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
struct ExtensionCallback {
    EXPORT static void Register(DBConfig &, shared_ptr<ExtensionCallback>);
};
struct ParserExtension : ibcpp::ParserHook {
    EXPORT static void Register(DBConfig &, ParserExtension);
};
template<class T> struct ExtensionCallbackIteratorHelper {
    const std::vector<T> &entries;
    std::shared_ptr<void> owner;
    EXPORT ~ExtensionCallbackIteratorHelper();
};
template<class T> ExtensionCallbackIteratorHelper<T>::~ExtensionCallbackIteratorHelper() = default;
template struct ExtensionCallbackIteratorHelper<ParserExtension>;

struct ExtensionCallbackManager {
    EXPORT bool HasParserExtensions() const;
    EXPORT ExtensionCallbackIteratorHelper<ParserExtension> ParserExtensions() const;
};
ExtensionCallbackManager &DBConfig::GetCallbackManager() {
    return ibcpp::at<ExtensionCallbackManager>(&ibcpp::callbacks(module()));
}
const ExtensionCallbackManager &DBConfig::GetCallbackManager() const {
    return const_cast<DBConfig *>(this)->GetCallbackManager();
}
void ExtensionCallback::Register(DBConfig &config, shared_ptr<ExtensionCallback> callback) {
    ibcpp::add_callback(config.module(), std::move(callback.value));
}
void ParserExtension::Register(DBConfig &config, ParserExtension parser) {
    ibcpp::add_parser(config.module(), std::move(parser));
}
bool ExtensionCallbackManager::HasParserExtensions() const {
    return !ParserExtensions().entries.empty();
}
ExtensionCallbackIteratorHelper<ParserExtension> ExtensionCallbackManager::ParserExtensions() const {
    auto owner = std::atomic_load(&ibcpp::at<ibcpp::Callbacks>(this).registry);
    auto &entries = ibcpp::at<std::vector<ParserExtension>>(owner.get(), 24);
    return {entries, std::move(owner)};
}
#undef EXPORT
}
