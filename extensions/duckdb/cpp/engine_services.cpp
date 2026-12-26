#include "engine_services.hpp"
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
    std::atomic<uint64_t> count{0}, next{1};
};
static_assert(offsetof(Connections, clients) == 48 && offsetof(Connections, count) == 104);
static_assert(sizeof(Connections) == 120);

struct Registration {
    std::shared_ptr<Connections> manager;
    void *key;

    Registration(std::shared_ptr<Connections> owner, const std::shared_ptr<void> &client, uint64_t &id)
        : manager(std::move(owner)), key(client.get()) {
        std::lock_guard<std::mutex> guard(manager->lock);
        id = manager->next.fetch_add(1, std::memory_order_relaxed);
        if (!manager->clients.emplace(key, client).second)
            throw std::runtime_error("duplicate extension client registration");
        ++manager->count;
    }
    ~Registration() {
        std::lock_guard<std::mutex> guard(manager->lock);
        if (manager->clients.erase(key)) --manager->count;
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

std::shared_ptr<void> track_client(Module &m, const std::shared_ptr<void> &client, uint64_t &id) {
    auto manager = at<Connections *>(m.db, cache_offset(m) + sizeof(void *));
    if (!manager || !client) throw std::runtime_error("missing extension connection state");
    return std::make_shared<Registration>(std::shared_ptr<Connections>(m.catalog, manager), client, id);
}
}
