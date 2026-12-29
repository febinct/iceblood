#include "engine_services.hpp"
#include "catalog.hpp"
#include "client_services.hpp"
#include "config_services.hpp"
#include "transactions.hpp"
#include <exception>
#include <array>
#include <atomic>
#include <functional>
#include <list>
#include <mutex>
#include <unordered_map>

namespace ibcpp {
namespace {
// The package executes its own ConnectionManager methods on this state.
// Both reference-keyed maps here use throwing hash signatures because
// libstdc++ then stores the hash in the node, as in the package.
struct ClientHash {
    size_t operator()(void *client) const { return std::hash<void *>{}(client); }
};
struct Connections {
    std::mutex lock;
    std::unordered_map<void *, std::weak_ptr<void>, ClientHash> clients;
    std::atomic<uint64_t> count{0}, current_id{0};
};
static_assert(offsetof(Connections, clients) == 48 && offsetof(Connections, count) == 104);
static_assert(offsetof(Connections, current_id) == 112 && sizeof(Connections) == 120);

using Shared = std::shared_ptr<void>;
template<typename F> F method(void *object, size_t slot) {
    return at<F>(at<void *>(object), slot * sizeof(void *));
}

struct Registration {
    std::shared_ptr<Connections> manager;
    void *key;
    std::vector<Shared> hooks;

    using Event = void (*)(void *, void *);
    void close(size_t count) noexcept {
        for (size_t i = 0; i < count; ++i) {
            auto hook = hooks[i].get();
            try {
                method<Event>(hook, 3)(hook, key);
            } catch (...) {
                std::fputs("DuckDB partial: connection close callback threw\n", stderr);
            }
        }
    }

    Registration(Module &m, std::shared_ptr<Connections> owner, const Shared &client, uint64_t &id)
        : manager(std::move(owner)), key(client.get()), hooks(connection_hooks(m)) {
        // Private packages use this same counter and add one after the fetch.
        id = manager->current_id.fetch_add(1, std::memory_order_relaxed) + 1;
        // Callback code can inspect the connection list. Publish a client
        // only when every observer has successfully initialized it.
        size_t opened = 0;
        try {
            for (auto &hook : hooks) {
                method<Event>(hook.get(), 2)(hook.get(), key);
                ++opened;
            }
            std::lock_guard<std::mutex> guard(manager->lock);
            if (!manager->clients.emplace(key, client).second)
                throw std::runtime_error("duplicate extension client registration");
            ++manager->count;
        } catch (...) {
            close(opened);
            throw;
        }
    }
    ~Registration() {
        close(hooks.size());
        std::lock_guard<std::mutex> guard(manager->lock);
        if (manager->clients.erase(key)) --manager->count;
    }
};

// A worker context owns one read-only catalog transaction. A scalar batch
// or a whole table cursor is a single statement at this boundary. An
// imported Connection::Query instead supplies explicit per-call boundaries.
struct QueryScope {
    void *client, *registry;
    void *&transaction;
    Shared owner, owned;
    bool patch, started = false, statement = false, finished = false;
    int depth = std::uncaught_exceptions();
    char failure[IB_ERROR_SIZE]{};

    QueryScope(Module &m, void *client, bool patch)
        : client(client), registry(at<void *>(client, patch ? 80 : 56)),
          transaction(at<void *>(client, patch ? 600 : 576)), owner(at<std::weak_ptr<void>>(client).lock()),
          patch(patch) {
        if (!owner || at<Shared>(client, 16).get() != m.db)
            throw std::runtime_error("invalid extension query client");
        // A connection can issue many queries. Give each one its own
        // snapshot, preserving an enclosing callback's existing transaction.
        if (!transaction) {
            auto *data = at<void *>(client, patch ? 576 : 552);
            owned = make_transaction(m, owner, at<Shared>(data, 16));
            transaction = owned.get();
        }
    }

    // Snapshot each event independently. State installed while evaluating
    // the function must see QueryEnd, and can remove itself during dispatch.
    std::vector<Shared> states() {
        if (!at<std::atomic<bool>>(registry, 120).load(std::memory_order_acquire)) return {};
        std::lock_guard<std::mutex> lock(at<std::mutex>(registry));
        auto &map = at<std::unordered_map<std::string, Shared>>(registry, 48);
        std::vector<Shared> result;
        result.reserve(map.size());
        for (auto &entry : map)
            if (entry.second) result.push_back(entry.second);
        return result;
    }

    using Begin = void (*)(void *, void *);
    using End = void (*)(void *, void *, HookError *);
    using Tx = void (*)(void *, void *, void *);
    using Rollback = void (*)(void *, void *, void *, HookError *);

    void begin(bool query = true) {
        // A nested query borrows the enclosing bind or execution snapshot.
        // Only the owner reports transaction boundaries to client state.
        if (owned)
            for (auto &s : states()) method<Tx>(s.get(), patch ? 9 : 6)(s.get(), owned.get(), client);
        if (!query) return;
        started = true;
        for (auto &s : states()) method<Begin>(s.get(), 2)(s.get(), client);
        if (patch) {
            statement = true;
            for (auto &s : states()) method<Begin>(s.get(), 6)(s.get(), client);
        }
    }

    void end(const char *message) {
        if (finished) return;
        finished = true;
        std::optional<HookError> error;
        if (message) error.emplace(message);
        std::exception_ptr failure;
        auto dispatch = [&](auto callback) {
            for (auto &s : states()) {
                try {
                    callback(s.get(), error ? &*error : nullptr);
                } catch (...) {
                    if (!failure) failure = std::current_exception();
                    if (!error) error.emplace("client state callback failed");
                }
            }
        };
        if (statement)
            dispatch([&](void *s, HookError *e) { method<End>(s, 8)(s, client, e); });
        // A connection's commit and rollback callbacks receive the prior
        // transaction after it has been removed from the client.
        if (owned) {
            transaction = nullptr;
            dispatch([&](void *s, HookError *e) {
                if (e) method<Rollback>(s, patch ? 12 : 9)(s, owned.get(), client, e);
                else method<Tx>(s, patch ? 10 : 7)(s, owned.get(), client);
            });
        }
        if (started)
            dispatch([&](void *s, HookError *e) { method<End>(s, 5)(s, client, e); });
        if (failure) std::rethrow_exception(failure);
    }

    ~QueryScope() {
        try {
            const char *error = std::uncaught_exceptions() > depth ? "C++ extension callback failed" : nullptr;
            end(*failure ? failure : error);
        } catch (...) {
            std::fputs("DuckDB partial: client state cleanup callback threw\n", stderr);
        }
        if (owned && transaction == owned.get()) transaction = nullptr;
    }
};

struct ObjectCache;
constexpr uint64_t cache_capacity = uint64_t{8} << 30;

// ObjectCache reserves evictable entries against these BufferPool counters.
// The package updates a per-core cache and flushes to global counters. This
// pool belongs only to the object cache and never manages database blocks.
struct alignas(128) Counters {
    std::array<std::atomic<int64_t>, 17> bytes{}; // 16 memory tags and total
};
struct CachePool {
    std::byte reserved[80]{};
    std::atomic<uint64_t> limit{cache_capacity};
    std::byte storage[168]{};
    Counters global, local[64];
    void *block_allocator = nullptr;
    ObjectCache *cache = nullptr;
};
static_assert(offsetof(CachePool, global) == 256 && offsetof(CachePool, local) == 512);
static_assert(offsetof(CachePool, cache) == 16904 && sizeof(CachePool) == 17024);

using Key = std::reference_wrapper<const std::string>;
struct KeyHash {
    size_t operator()(Key key) const { return std::hash<std::string>{}(key.get()); }
};
struct KeyEqual {
    bool operator()(Key a, Key b) const { return a.get() == b.get(); }
};
struct Payload {
    // The package's TempBufferPoolReservation destructor returns its charge.
    std::unique_ptr<void, Destroy> reservation;
};
struct CachedObject {
    std::shared_ptr<void> value;
    uint64_t memory;
    std::list<std::string>::iterator position;
    std::unique_ptr<Payload> payload;
    uint64_t weight;
};
static_assert(offsetof(CachedObject, payload) == 32 && sizeof(CachedObject) == 48);

struct ObjectCache {
    std::mutex lock;
    uint64_t capacity = cache_capacity, used = 0;
    std::unordered_map<Key, CachedObject, KeyHash, KeyEqual> entries;
    std::list<std::string> recency;
    std::unordered_map<std::string, std::shared_ptr<void>> pinned;
    CachePool *pool;

    explicit ObjectCache(CachePool &p) : pool(&p) { p.cache = this; }
    ~ObjectCache() {
        // Keys reference list nodes. Release entries while the list and the
        // pool are still alive and the module can run its own destructors.
        entries.clear();
    }
};
static_assert(sizeof(ObjectCache::entries) == 56 && sizeof(ObjectCache::recency) == 24);
static_assert(sizeof(ObjectCache) == 208);

struct Services {
    Connections connections;
    CachePool pool;
    ObjectCache cache{pool};
};

size_t cache_offset(const Module &m) {
    return m.version == "v2.0.0" ? 1688 : 1744;
}
}

std::shared_ptr<void> make_engine_services(Module &m) {
    auto owner = std::make_shared<Services>();
    auto offset = cache_offset(m);
    at<void *>(m.db, offset) = &owner->cache;
    at<void *>(m.db, offset + sizeof(void *)) = &owner->connections;
    return owner;
}

std::shared_ptr<void> begin_callback_query(Module &m, void *client) {
    auto scope = std::make_shared<QueryScope>(m, client, m.version == "v2.0.1");
    scope->begin();
    return scope;
}

// RunFunctionInTransaction is also used for catalog registration. It must
// notify transaction observers without reporting a SQL query or statement.
// A nested call shares the active snapshot. Never reuse an invalidated one,
// even when the package requests relaxed validation.
void run_catalog_callback(Module &m, void *client, const std::function<void()> &callback) {
    QueryScope scope(m, client, m.version == "v2.0.1");
    if (!valid_catalog_transaction(scope.transaction))
        throw std::runtime_error("invalid C++ catalog transaction");
    scope.begin(false);
    try {
        callback();
    } catch (const std::exception &e) {
        // Preserve the original error if an observer throws on rollback.
        std::snprintf(scope.failure, sizeof(scope.failure), "%s", e.what());
        throw;
    }
    scope.end(nullptr);
}

void fail_callback_query(const std::shared_ptr<void> &scope, const char *message) noexcept {
    auto &failure = static_cast<QueryScope *>(scope.get())->failure;
    if (!*failure) std::snprintf(failure, sizeof(failure), "%s", *message ? message : "C++ extension callback failed");
}

void end_callback_query(const std::shared_ptr<void> &scope, const char *error) {
    static_cast<QueryScope *>(scope.get())->end(error);
}

std::shared_ptr<void> track_client(Module &m, const std::shared_ptr<void> &client, uint64_t &id) {
    auto manager = at<Connections *>(m.db, cache_offset(m) + sizeof(void *));
    if (!manager || !client) throw std::runtime_error("missing extension connection state");
    return std::make_shared<Registration>(m, std::shared_ptr<Connections>(m.catalog, manager), client, id);
}
}

namespace duckdb {
ConnectionManager &DatabaseInstance::GetConnectionManager() {
    auto &m = ibcpp::connection_module(this);
    return *ibcpp::at<ConnectionManager *>(this, ibcpp::cache_offset(m) + sizeof(void *));
}

ConnectionManager &ConnectionManager::Get(DatabaseInstance &db) {
    return db.GetConnectionManager();
}
ConnectionManager &ConnectionManager::Get(ClientContext &client) {
    return Get(DatabaseInstance::GetDatabase(client));
}

uint64_t ConnectionManager::GetConnectionCount() const {
    return ibcpp::at<ibcpp::Connections>(this).count.load();
}

std::vector<std::shared_ptr<void>> ConnectionManager::GetConnectionList() {
    auto &manager = ibcpp::at<ibcpp::Connections>(this);
    std::vector<std::shared_ptr<void>> live;
    std::lock_guard<std::mutex> guard(manager.lock);
    live.reserve(manager.clients.size());
    for (auto it = manager.clients.begin(); it != manager.clients.end();) {
        if (auto client = it->second.lock()) {
            live.push_back(std::move(client));
            ++it;
        } else {
            it = manager.clients.erase(it);
        }
    }
    manager.count = live.size();
    return live;
}
}
