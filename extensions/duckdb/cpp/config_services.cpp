#include "config_services.hpp"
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

// GetHTTPUtil always dereferences the current publication, even when the
// database has no transport. No requests or clients can be created here.
struct NoHTTP {
    std::mutex lock;
    Registry<Shared> quotas;

    [[noreturn]] static void unavailable() {
        throw std::runtime_error("HTTP transport is unavailable in Iceblood C++ extensions");
    }
    virtual ~NoHTTP() = default;
    virtual String name() const { return "none"; }
    virtual uint8_t policy() const { return 1; } // EPHEMERAL
    virtual Owned database_params(void *, const String &) { unavailable(); }
    virtual Owned client_params(void *, const String &) { unavailable(); }
    virtual Owned opener_params(void *, void *) { unavailable(); }
    virtual Owned client(void *, const String &) { unavailable(); }
    virtual Owned extended(void *, const String &, void *) { unavailable(); }
    virtual void close(Owned &&) { unavailable(); }
    virtual Owned send(void *, Owned &) { unavailable(); }
    virtual void log(void *, void *) { unavailable(); }
    virtual bool retry(void *, void *) { return false; }
    virtual void prepare(void *, uint64_t, uint64_t) { unavailable(); }
};
struct Publication {
    Shared provider = std::make_shared<NoHTTP>();
    uint8_t policy = 1;
    uint64_t epoch = 0, connection = 0;
    bool poisoned = false;
};
struct Transport {
    std::mutex lock;
    std::vector<std::unique_ptr<Publication>> providers;
    // SetHTTPUtil checks for idle clients after appending a publication.
    // The worker has no capacity and never initializes a client pool.
    uint64_t capacity = 0, reserved = 0;
    std::unordered_multimap<uint64_t, void *> buckets;
    std::vector<void *> idle;
    std::deque<void *> waiters;
    bool closed = false;
    uint64_t current = 0, next = 1;
    bool initialized = false;

    Transport() { providers.push_back(std::make_unique<Publication>()); }
};
static_assert(sizeof(NoHTTP) == 112 && sizeof(Publication) == 48);
static_assert(sizeof(Transport) == 280 && offsetof(Transport, current) == 256);

struct Services {
    Secrets secrets;
    std::map<uint16_t, String> errors;
    Indexes indexes;
    Logs logs;
    Transport http;

    explicit Services(void *db) : secrets(db) { logs.db = db; }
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
    auto services = std::make_shared<Services>(m.db);
    const size_t patch = m.version == "v2.0.0" ? 0 : 56;
    at<void *>(m.db, 96) = &services->secrets;
    at<void *>(m.db, 1128 + patch) = &services->errors;
    at<void *>(m.db, 1592 + patch) = &services->indexes;
    at<void *>(m.db, 1616 + patch) = &services->http;
    at<void *>(m.db, 1824 + patch) = &services->logs;
    return services;
}

void check_config_services(Module &m, void *services) {
    auto &s = *static_cast<Services *>(services);
    {
        // Retain publications for the package's lifetime, but expose only
        // the disabled provider to callbacks and reject new publications.
        std::lock_guard<std::mutex> lock(s.http.lock);
        s.http.current = 0;
        s.http.closed = true;
        if (s.http.providers.size() > 1)
            m.skip(m.name, "HTTP transport providers are unavailable in Iceblood SQL");
    }
    if (!s.secrets.functions.empty() || !s.secrets.types.empty() || !s.secrets.stores.empty())
        m.skip(m.name, "secret providers are unavailable in Iceblood SQL");
    if (!s.indexes.types.empty())
        m.skip(m.name, "custom index types are unavailable in Iceblood SQL");
    if (!s.logs.sinks.empty() || !s.logs.types.empty())
        m.skip(m.name, "extension logging is disabled");
    if (!global(m).parameters.empty())
        m.skip(m.name, "extension settings cannot be changed from Iceblood SQL");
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
    for (const auto &[option, def] : config.parameters) {
        if (fold(option) != key) continue;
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
    else return INVALID;
    auto scope = lookup(index);
    if (scope != INVALID) return scope;
    out = Value{};
    if (key == "enable_external_access") {
        out.type = make_type(m, IB_BOOL);
        out.is_null = false;
        out.data.lo = 1;
    } else {
        out.type = make_type(m, IB_VARCHAR);
        out.set_bytes({});
    }
    return GLOBAL;
}
}
