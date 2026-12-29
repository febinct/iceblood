#include "resources.hpp"
#include "catalog.hpp"
#include "types.hpp"
#include <cstdlib>

namespace ibcpp {
namespace {
// Packages run their own nonvirtual Add, List and Lookup methods. Keep the
// callback names and the handle Values, without invoking any resource SQL.
struct ResourceType {
    std::string name, kind, create, status, destroy, resolve, list, origin, search_path;
};
struct Resource {
    std::string name, type;
    Value handle;
    std::string uri, attached_type, deleter;
    Value payload;
};
template<class Entries> struct Registry {
    std::mutex lock;
    Entries entries;
};
static_assert(sizeof(ResourceType) == 288 && offsetof(ResourceType, search_path) == 256);
static_assert(sizeof(Resource) == 256 && offsetof(Resource, payload) == 208);

struct Input {
    uint64_t pos, size;
    bool last;
    std::unique_ptr<char[]> bytes;
    uint64_t capacity;
};
struct Encoding {
    const void *map;
    size_t count;
    std::string name;
    void (*decode)(Input &, char *, uint64_t &, uint64_t, char *, uint64_t &, Encoding *);
    uint64_t output_width, input_width;
};
static_assert(sizeof(Input) == 40 && offsetof(Input, bytes) == 24);
static_assert(sizeof(Encoding) == 72 && offsetof(Encoding, decode) == 48);
static_assert(offsetof(Registry<Names<Encoding>>, entries) == 48);

// The CSV reader bypasses transcoding entirely for UTF-8.
void direct(Input &, char *, uint64_t &, uint64_t, char *, uint64_t &, Encoding *) {
    throw std::runtime_error("UTF-8 requires no CSV decoder");
}

// Leave incomplete input at the cursor for the next read. A split UTF-8
// output character consumes its input and saves only its unwritten suffix.
template<bool utf16, bool pairs = false>
void decode(Input &in, char *out, uint64_t &pos, uint64_t limit, char *tail, uint64_t &pending, Encoding *) {
    while (pos < limit && in.pos < in.size) {
        const auto *p = reinterpret_cast<const unsigned char *>(in.bytes.get()) + in.pos;
        uint32_t cp = p[0];
        if constexpr (utf16) {
            auto available = in.size - in.pos;
            if (available == 1) {
                if (!in.last) return;
                throw std::runtime_error("incomplete UTF-16 code unit");
            }
            cp |= p[1] << 8;
            if (cp >= 0xd800 && cp <= 0xdfff) {
                if (!pairs || cp >= 0xdc00) throw std::runtime_error("invalid UTF-16 surrogate");
                if (available < 4) {
                    if (!in.last) return;
                    throw std::runtime_error("incomplete UTF-16 surrogate pair");
                }
                uint32_t low = p[2] | (p[3] << 8);
                if (low < 0xdc00 || low > 0xdfff) throw std::runtime_error("invalid UTF-16 surrogate pair");
                cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00;
                in.pos += 2;
            }
            in.pos += 2;
        } else {
            if (cp > 0x7f && cp < 0xa0) throw std::runtime_error("invalid Latin-1 byte");
            ++in.pos;
        }
        unsigned n = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        char bytes[4];
        for (unsigned i = n - 1; i; --i) {
            bytes[i] = static_cast<char>(0x80 | (cp & 63));
            cp >>= 6;
        }
        constexpr unsigned lead[] = {0, 0, 0xc0, 0xe0, 0xf0};
        bytes[0] = static_cast<char>(lead[n] | cp);
        unsigned i = 0;
        while (i < n && pos < limit) out[pos++] = bytes[i++];
        pending = n - i;
        if (pending) std::memcpy(tail, bytes + i, pending);
    }
}

struct Services {
    Registry<std::vector<ResourceType>> types;
    Registry<std::vector<Resource>> resources;
    // DBConfig uses the same case-insensitive hash and equality as Identifier.
    Registry<Names<Encoding>> encodings;
    size_t reported_types = 0, reported_encodings = 3;

    explicit Services(bool patch) {
        auto &map = encodings.entries;
        map.emplace("utf-8", Encoding{nullptr, 0, "utf-8", direct, 1, 1});
        map.emplace("latin-1", Encoding{nullptr, 0, "latin-1", decode<false>, 2, 1});
        if (patch) map.emplace("utf-16", Encoding{nullptr, 0, "utf-16", decode<true, true>, 3, 4});
        else map.emplace("utf-16", Encoding{nullptr, 0, "utf-16", decode<true>, 2, 2});
    }
};
}

std::shared_ptr<void> make_resource_services(Module &m) {
    const size_t patch = m.version == "v2.0.0" ? 0 : 56;
    auto services = std::make_shared<Services>(patch != 0);
    at<void *>(m.db, 1560 + patch) = &services->encodings;
    at<void *>(m.db, 1664 + patch) = &services->types;
    at<void *>(m.db, 1672 + patch) = &services->resources;
    return services;
}

void check_resource_services(Module &m, void *services) {
    auto &s = *static_cast<Services *>(services);
    std::scoped_lock guard(s.types.lock, s.encodings.lock);
    if (s.reported_types != s.types.entries.size()) {
        s.reported_types = s.types.entries.size();
        m.skip(m.name, "external resource statements are unavailable in Iceblood SQL");
    }
    if (s.reported_encodings != s.encodings.entries.size()) {
        s.reported_encodings = s.encodings.entries.size();
        m.skip(m.name, "extension encodings are unavailable to the Iceblood CSV reader");
    }
}

namespace {
constexpr uint8_t extension_memory = 11, external_file_cache = 13;

// Even an uncached file in 2.0.1 constructs a metadata reservation against
// the pool. Resize and GetUsedMemory run inside the package and access both
// global and per-CPU counters directly. The last counter is the total.
struct alignas(128) Counters {
    std::atomic<int64_t> bytes[17]{};
};
struct ReadPool {
    uint64_t queue_sizes[3]{};
    std::mutex lock;
    std::atomic<uint64_t> limit, threshold{0};
    bool timestamps = false;
    std::vector<void *> queues;
    void *temporary = nullptr;
    Counters total, local[64];
    void *allocator = nullptr, *cache = nullptr;

    explicit ReadPool(uint64_t max) : limit(max) {}
    virtual ~ReadPool() = default;
    virtual uint64_t operator_limit() const { return limit.load(); }
    virtual void evict() { throw std::runtime_error("C++ file buffer eviction is unsupported"); }
    virtual void evict_internal() { evict(); }
    void charge(uint8_t tag, int64_t bytes) {
        total.bytes[tag] += bytes;
        total.bytes[16] += bytes;
    }
};
static_assert(sizeof(Counters) == 256 && sizeof(ReadPool) == 17024);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(ReadPool, limit) == 80 && offsetof(ReadPool, total) == 256 && offsetof(ReadPool, local) == 512);
#pragma GCC diagnostic pop

// CachingFileHandle reads into FileBuffer::buffer. Uncached reads have no
// block header. Charge whole pages so a series of tiny reads is bounded too.
struct ReadNode {
    void *allocator = nullptr;
    unsigned char *data;
    uint64_t size;
    uint8_t kind = 4; // EXTERNAL_FILE
    unsigned char *internal;
    uint64_t capacity;
    bool owns = true;
    std::atomic<uint64_t> *usage;
    ReadPool *pool;

    ReadNode(uint64_t bytes, BufferBudget &budget, ReadPool *pool)
        : usage(&budget.used), pool(pool) {
        constexpr uint64_t page = 4096;
        if (!bytes || bytes > budget.limit || bytes > UINT64_MAX - (page - 1))
            throw std::runtime_error("invalid C++ file buffer size");
        capacity = size = (bytes + page - 1) & ~(page - 1);
        budget.claim(capacity);
        internal = data = static_cast<unsigned char *>(std::aligned_alloc(page, capacity));
        if (!data) {
            *usage -= capacity;
            throw std::bad_alloc();
        }
        pool->charge(external_file_cache, static_cast<int64_t>(capacity));
    }
    virtual ~ReadNode() {
        std::free(internal);
        pool->charge(external_file_cache, -static_cast<int64_t>(capacity));
        *usage -= capacity;
    }
};

// The package sets destroy_buffer_upon to UNPIN after Allocate, then
// BufferHandle::Destroy finds the manager through BlockHandle::memory.
// No cache, pool reservations or block manager participate in this path.
struct ReadMemory {
    std::weak_ptr<void> self;
    void *manager;
    int64_t id = -1;
    std::mutex lock;
    std::atomic<uint8_t> state{1};
    std::atomic<int32_t> readers{1};
    uint8_t tag = external_file_cache, kind = 4;
    std::unique_ptr<ReadNode> node;
    uint64_t sequence = 0;
    bool queued = false;
    int64_t timestamp = 0;
    std::atomic<uint8_t> destroy{2};
    std::atomic<uint64_t> bytes{0};
    std::byte reservation[32]{};
    uint64_t queue = UINT64_MAX;
};
struct ReadBlock {
    std::weak_ptr<void> self;
    void *block_manager = nullptr;
    uint64_t size = 0, header = 0;
    int64_t id = -1;
    std::shared_ptr<ReadMemory> owner;
    ReadMemory *memory = nullptr;
};
static_assert(sizeof(ReadBlock) == 72 && offsetof(ReadBlock, memory) == 64);
static_assert(sizeof(ReadMemory) == 184 && offsetof(ReadMemory, manager) == 16);
static_assert(offsetof(ReadMemory, node) == 96 && offsetof(ReadMemory, destroy) == 128);
struct DeleteReadBlock {
    void operator()(ReadBlock *p) const { delete p; }
};
}

std::shared_ptr<void> make_file_buffer_pool(uint64_t limit) {
    return std::make_shared<ReadPool>(limit);
}

void BufferBudget::claim(uint64_t bytes) {
    auto current = used.load();
    do {
        if (bytes > limit || current > limit - bytes)
            throw std::runtime_error("C++ buffer memory limit exceeded");
    } while (!used.compare_exchange_weak(current, current + bytes));
}

void BufferBudget::reserve(void *pool, uint64_t bytes) {
    if (!bytes) return;
    auto &reader = *static_cast<ReadPool *>(pool);
    claim(bytes);
    reader.charge(extension_memory, static_cast<int64_t>(bytes));
    reserved += bytes;
}

void BufferBudget::release(void *pool, uint64_t bytes) {
    if (!bytes) return;
    auto balance = reserved.load();
    do {
        if (bytes > balance) throw std::runtime_error("C++ extension released more memory than reserved");
    } while (!reserved.compare_exchange_weak(balance, balance - bytes));
    static_cast<ReadPool *>(pool)->charge(extension_memory, -static_cast<int64_t>(bytes));
    used -= bytes;
}

FileRead allocate_file_buffer(std::shared_ptr<void> manager, uint8_t tag, uint64_t size, bool disposable,
                              BufferBudget &budget, void *pool) {
    if (!manager || !pool || tag != external_file_cache || !disposable)
        throw std::runtime_error("C++ buffer manager only supports disposable file reads");
    // Retain the manager through the last buffer, including error unwinding
    // and a package retaining a handle past the lifetime of its client.
    auto memory = std::shared_ptr<ReadMemory>(new ReadMemory, [manager](ReadMemory *p) { delete p; });
    memory->self = memory;
    memory->manager = manager.get();
    memory->node = std::make_unique<ReadNode>(size, budget, static_cast<ReadPool *>(pool));
    memory->bytes = memory->node->capacity;
    auto block = std::shared_ptr<ReadBlock>(new ReadBlock, DeleteReadBlock{});
    block->self = block;
    block->size = memory->node->capacity;
    block->owner = memory;
    block->memory = memory.get();
    return {std::move(block), memory->node.get()};
}

void unpin_file_buffer(void *manager, std::shared_ptr<void> &handle) noexcept {
    if (!std::get_deleter<DeleteReadBlock>(handle)) return;
    auto &memory = *static_cast<ReadBlock *>(handle.get())->memory;
    if (memory.manager != manager) return;
    std::lock_guard<std::mutex> guard(memory.lock);
    memory.node.reset();
    memory.bytes = 0;
    memory.readers = 0;
    memory.state = 0;
}
}
