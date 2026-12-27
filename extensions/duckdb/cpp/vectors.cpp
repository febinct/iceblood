#include "vectors.hpp"
#include "context.hpp"
#include "types.hpp"
#include "timestamp.h"
#include "variant.hpp"
#include "wire.hpp"
#include "casts.hpp"
#include <algorithm>
#include <deque>
#include <optional>

namespace ibcpp {
namespace {
constexpr uint64_t batch = 2048;
constexpr uint64_t cell_limit = 512ULL << 20;
constexpr uint64_t batch_limit = 1ULL << 30;
constexpr uint64_t sign_bit = 1ULL << 63;
enum Encoding : uint8_t { flat = 0, constant = 2, dictionary = 3 };
enum Kind : uint8_t { standard, strings, structure, list, array_buffer, dictionary_buffer };

void require(bool condition, const char *error) {
    if (!condition) throw std::runtime_error(error);
}

struct Budget {
    uint64_t bytes = 0;
    void add(uint64_t n) {
        require(n <= batch_limit - bytes, "C++ extension vector batch exceeds 1 GiB");
        bytes += n;
    }
};

struct Validity {
    uint64_t *bits = nullptr;
    std::shared_ptr<void> owner;
    uint64_t capacity = 0;

    bool valid(uint64_t i) const {
        if (!bits) return true;
        require(i < capacity, "C++ extension validity index out of range");
        return (bits[i / 64] >> (i % 64)) & 1;
    }
    void resize(uint64_t n, bool allocate = false) {
        if (allocate || (bits && n > capacity)) {
            auto count = (n + 63) / 64;
            auto words = std::make_shared<std::unique_ptr<uint64_t[]>>(new uint64_t[count]);
            std::fill_n(words->get(), count, UINT64_MAX);
            if (bits) std::copy_n(bits, (capacity + 63) / 64, words->get());
            bits = words->get();
            owner = std::move(words);
        }
        capacity = n;
    }
    void set(uint64_t i, bool valid) {
        if (!bits && valid) return;
        require(i < capacity, "C++ extension validity write out of range");
        if (!bits) resize(capacity, true);
        uint64_t mask = 1ULL << (i % 64);
        if (valid) bits[i / 64] |= mask;
        else bits[i / 64] &= ~mask;
    }
};

struct Selection {
    const uint32_t *indices;
    std::shared_ptr<void> owner;
    uint64_t capacity;
    uint64_t index(uint64_t i) const {
        if (!indices) return i;
        require(i < capacity, "C++ extension selection index out of range");
        return indices[i];
    }
};
struct Unified {
    const Selection *selection;
    const void *data;
    Validity validity;
    Selection owned;
    uint8_t physical;
};
struct Entry { uint64_t offset, length; };
struct Interval { int32_t months, days; int64_t micros; };
struct Text {
    uint32_t size;
    char payload[12];

    const char *bytes() const {
        if (size <= sizeof(payload)) return payload;
        const char *ptr;
        std::memcpy(&ptr, payload + 4, sizeof(ptr));
        require(ptr && size <= cell_limit, "invalid C++ extension string");
        return ptr;
    }
    void assign(const char *s, uint64_t n) {
        require((s || !n) && n <= cell_limit, "invalid C++ extension string");
        size = static_cast<uint32_t>(n);
        if (n <= sizeof(payload)) {
            std::memset(payload, 0, sizeof(payload));
            if (n) std::memcpy(payload, s, n);
        } else {
            std::memcpy(payload, s, 4);
            std::memcpy(payload + 4, &s, sizeof(s));
        }
    }
};

struct Buffer;
using Ref = std::shared_ptr<Buffer>;
struct Vector {
    LogicalType type;
    Ref buffer;
};
// DataChunk::Move may transfer the package's entire vector cache.
struct CacheEntry {
    LogicalType type;
    std::vector<std::unique_ptr<CacheEntry>> children;
    Ref buffer;
    uint64_t capacity;
};
static_assert(sizeof(CacheEntry) == 56);
struct DataChunk {
    std::vector<Vector> columns;
    std::optional<uint64_t> count;
    std::vector<std::unique_ptr<CacheEntry>> caches;
};
static_assert(sizeof(Validity) == 32 && sizeof(Selection) == 32 && sizeof(Unified) == 88);
static_assert(sizeof(Text) == 16 && sizeof(Vector) == 24 && sizeof(DataChunk) == 64);

uint64_t lane_width(uint8_t physical) {
    switch (physical) {
    case 1: case 2: case 3: return 1;
    case 4: case 5: return 2;
    case 6: case 7: case 11: return 4;
    case 8: case 9: case 12: return 8;
    case 21: case 23: case 200: case 203: case 204: return 16;
    case 24: case 29: return 0;
    default: throw std::runtime_error("unsupported C++ extension storage type");
    }
}

// The package calls these through VectorBuffer's vtable. It can replace a
// buffer with its own implementation, e.g. by referencing a constant.
struct Buffer : std::enable_shared_from_this<Buffer> {
    Encoding encoding = flat;
    Kind kind;
    std::shared_ptr<void> auxiliary;
    uint64_t count = 0;

    explicit Buffer(Kind kind) : kind(kind) {}
    virtual ~Buffer() = default;
    virtual void *data() = 0;
    virtual uint64_t capacity() const = 0;
    virtual void reset_capacity(uint64_t) = 0;
    virtual Validity &validity() = 0;
    virtual const Validity &validity() const = 0;
    virtual void set_size(uint64_t n);
    virtual void clear_auxiliary() { auxiliary.reset(); }
    virtual Allocator *get_allocator() const { return allocator(); }
    virtual void set_type(Encoding);
    virtual Ref flatten(const LogicalType &) const;
    virtual uint64_t data_size(const LogicalType &, uint64_t) const;
    virtual uint64_t allocation_size() const = 0;
    virtual Value get(const LogicalType &, uint64_t) const;
    virtual void set(const LogicalType &, uint64_t, const Value &);
    virtual std::string to_string(const LogicalType &, uint64_t) const {
        throw std::runtime_error("C++ extension vector formatting unsupported");
    }
    virtual std::string to_string(const LogicalType &type) const { return to_string(type, count); }
    virtual Ref slice_cached(void *, const LogicalType &t, const Selection &s, uint64_t n) {
        return slice(t, s, n);
    }
    virtual void unify(Unified &) const;
    virtual bool try_serialize(void *, const LogicalType &, bool) const { return false; }
    virtual Ref constant_slice(const LogicalType &, uint64_t);
    virtual Ref slice(const LogicalType &t, const Selection &s, uint64_t n) { return flatten_slice(t, s, n); }
    virtual Ref slice(const LogicalType &, uint64_t, uint64_t);
    virtual void copy(const Vector &, const Selection &, uint64_t, uint64_t, uint64_t, uint64_t);
    virtual Ref flatten_slice(const LogicalType &, const Selection &, uint64_t) const;
    virtual void verify(const LogicalType &, const Selection &, uint64_t) const;
    virtual void reserve(uint64_t) = 0;
    virtual Ref create_buffer(void *, uint64_t) const {
        throw std::runtime_error("C++ extension buffer replacement unsupported");
    }
    virtual const std::shared_ptr<Budget> &budget() const = 0;

    void *raw() const { return const_cast<Buffer *>(this)->data(); }
    uint64_t row(uint64_t index) const {
        require(encoding == flat || encoding == constant, "unsupported C++ extension vector encoding");
        if (encoding == constant) index = 0;
        require(index < capacity(), "C++ extension vector index out of range");
        return index;
    }
    Vector &child() const {
        if (kind == array_buffer) {
            auto *c = at<Vector *>(this, 88);
            require(c && c->buffer, "invalid C++ extension array buffer");
            return *c;
        }
        require(kind == list && at<Vector *>(this, 136), "invalid C++ extension list buffer");
        return *at<Vector *>(this, 136);
    }
    const std::vector<Vector> &fields() const {
        require(kind == structure, "invalid C++ extension struct buffer");
        return at<std::vector<Vector>>(this, 88);
    }
    Entry entry(uint64_t i) const {
        if (kind == array_buffer) {
            auto stride = at<uint64_t>(this, 96);
            require(stride && stride <= 100000 && i < child().buffer->capacity() / stride,
                    "invalid C++ extension array bounds");
            return {i * stride, stride};
        }
        auto e = static_cast<Entry *>(raw())[i];
        const auto &v = child();
        require(v.buffer && e.offset <= v.buffer->count && e.length <= v.buffer->count - e.offset &&
                e.length <= UINT32_MAX, "invalid C++ extension list bounds");
        return e;
    }
};
static_assert(sizeof(Buffer) == 56);

struct Masked : Buffer {
    Validity mask;
    explicit Masked(Kind kind) : Buffer(kind) {}
    Validity &validity() override { return mask; }
    const Validity &validity() const override { return mask; }
};
static_assert(sizeof(Masked) == 88);

struct Standard : Masked {
    uint8_t *ptr = nullptr;
    uint64_t width, limit = 0;
    struct {
        Allocator *alloc = allocator();
        uint8_t *ptr = nullptr;
        uint64_t size = 0;
    } owned;

    Standard(Kind kind, uint64_t width) : Masked(kind), width(width) {}
    ~Standard() override {
        if (owned.ptr) owned.alloc->free(owned.alloc->private_data, owned.ptr, owned.size);
    }
    void *data() override { return ptr; }
    uint64_t capacity() const override { return limit; }
    uint64_t allocation_size() const override { return owned.size; }
    void reset_capacity(uint64_t n) override {
        if (n > limit) reserve(n);
        limit = n;
        mask = {nullptr, {}, n};
    }
    void reserve(uint64_t n) override {
        if (n <= limit) return;
        require(n <= batch_limit / width, "C++ extension vector capacity too large");
        uint64_t bytes = n * width;
        if (bytes > owned.size) {
            budget()->add(bytes - owned.size);
            auto a = owned.alloc;
            auto p = owned.ptr ? a->reallocate(a->private_data, owned.ptr, owned.size, bytes)
                               : a->allocate(a->private_data, bytes);
            if (!p) throw std::bad_alloc();
            std::memset(p + owned.size, 0, bytes - owned.size);
            owned.ptr = ptr = p;
            owned.size = bytes;
        }
        mask.resize(n);
        limit = n;
    }
};
static_assert(sizeof(Standard) == 136);

// AddHeapReference retains just the auxiliary set, independently of the
// source vector's data lanes. Modules may append their own holders too.
struct Holder {
    virtual ~Holder() = default;
    virtual uint64_t size() const = 0;
};
struct Auxiliary { std::vector<std::unique_ptr<Holder>> holders; };
struct TextHeap : Holder {
    std::shared_ptr<Budget> memory;
    std::vector<std::unique_ptr<char[]>> chunks;
    uint64_t used = 0;
    explicit TextHeap(std::shared_ptr<Budget> memory) : memory(std::move(memory)) {}
    ~TextHeap() override { memory->bytes -= used; }
    uint64_t size() const override { return used; }
    const char *add(const char *p, size_t n) {
        memory->add(n);
        used += n;
        chunks.emplace_back(std::make_unique<char[]>(n));
        std::memcpy(chunks.back().get(), p, n);
        return chunks.back().get();
    }
};

struct Lanes : Standard {
    // StringHeap is installed lazily by the package and owned by auxiliary.
    // For lists the same slot owns the child Vector.
    void *extra = nullptr;
    std::shared_ptr<Budget> memory;
    TextHeap *text_heap = nullptr;
    std::weak_ptr<void> text_owner;
    Lanes(Kind kind, uint64_t width, std::shared_ptr<Budget> memory)
        : Standard(kind, width), memory(std::move(memory)) {}
    ~Lanes() override {
        if (kind == list) delete static_cast<Vector *>(extra);
        memory->bytes -= owned.size;
    }
    const std::shared_ptr<Budget> &budget() const override { return memory; }
    void clear_auxiliary() override {
        if (kind == strings) extra = nullptr;
        auxiliary.reset();
    }
    void put_text(uint64_t row, const char *src, size_t n) {
        require((src || !n) && n <= cell_limit, "invalid C++ extension string");
        if (n > 12) {
            if (!auxiliary) auxiliary = std::make_shared<Auxiliary>();
            if (text_owner.lock() != auxiliary) {
                auto &set = *static_cast<Auxiliary *>(auxiliary.get());
                auto heap = std::make_unique<TextHeap>(memory);
                text_heap = heap.get();
                set.holders.push_back(std::move(heap));
                text_owner = auxiliary;
            }
            src = text_heap->add(src, n);
        }
        static_cast<Text *>(data())[row].assign(src, n);
    }
};

struct Fields : Masked {
    std::vector<Vector> columns;
    uint64_t limit = 0;
    std::shared_ptr<Budget> memory;
    explicit Fields(std::shared_ptr<Budget> memory) : Masked(structure), memory(std::move(memory)) {}
    const std::shared_ptr<Budget> &budget() const override { return memory; }
    void *data() override { return nullptr; }
    uint64_t capacity() const override { return limit; }
    uint64_t allocation_size() const override {
        uint64_t bytes = 0;
        for (const auto &c : columns) bytes += c.buffer->allocation_size();
        return bytes;
    }
    void reset_capacity(uint64_t n) override {
        for (auto &c : columns) c.buffer->reset_capacity(n);
        mask = {nullptr, {}, n};
        limit = n;
    }
    void reserve(uint64_t n) override {
        if (n <= limit) return;
        for (auto &c : columns) c.buffer->reserve(n);
        mask.resize(n);
        limit = n;
    }
};

// ARRAY has one flat child at offset 88. Unlike LIST there are no offset
// lanes. A constant references exactly one stride, not a constant child.
struct Array : Masked {
    std::unique_ptr<Vector> elements;
    uint64_t stride, limit = 0;
    std::shared_ptr<Budget> memory;
    Array(uint64_t stride, std::shared_ptr<Budget> memory)
        : Masked(array_buffer), stride(stride), memory(std::move(memory)) {}
    const std::shared_ptr<Budget> &budget() const override { return memory; }
    void *data() override { return nullptr; }
    uint64_t capacity() const override { return limit; }
    uint64_t allocation_size() const override { return elements->buffer->allocation_size(); }
    void reset_capacity(uint64_t n) override {
        reserve(n);
        limit = n;
        mask = {nullptr, {}, n};
        elements->buffer->reset_capacity(n * stride);
    }
    void reserve(uint64_t n) override {
        if (n <= limit) return;
        require(n <= batch_limit / stride, "C++ extension array capacity too large");
        elements->buffer->reserve(n * stride);
        mask.resize(n);
        limit = n;
    }
    void set_size(uint64_t n) override {
        Buffer::set_size(n);
        elements->buffer->set_size(encoding == constant ? stride : n * stride);
    }
    void set_type(Encoding next) override {
        Buffer::set_type(next);
        set_size(count);
    }
};

Vector make_vector(const LogicalType &type, const std::shared_ptr<Budget> &budget, uint64_t capacity) {
    auto physical = type.physical();
    if (physical == 29) {
        auto b = std::make_shared<Array>(type.array_size(), budget);
        require(capacity <= batch_limit / b->stride, "C++ extension array capacity too large");
        b->elements = std::make_unique<Vector>(make_vector(type.child(), budget, capacity * b->stride));
        b->reserve(capacity);
        return {type, std::move(b)};
    }
    if (physical == 24) {
        auto b = std::make_shared<Fields>(budget);
        for (size_t i = 0; i < type.child_count(); ++i)
            b->columns.push_back(make_vector(type.child(i), budget, capacity));
        b->reserve(capacity);
        return {type, std::move(b)};
    }
    Kind kind = physical == 23 ? list : physical == 200 ? strings : standard;
    auto b = std::make_shared<Lanes>(kind, lane_width(physical), budget);
    b->reserve(capacity);
    if (kind == list) b->extra = new Vector(make_vector(type.child(), budget, batch));
    return {type, std::move(b)};
}

void Buffer::set_type(Encoding next) {
    require(next == flat || next == constant, "unsupported C++ extension vector encoding");
    encoding = next;
    if (kind == structure)
        for (auto &v : fields()) v.buffer->set_type(next);
}

void Buffer::set_size(uint64_t n) {
    require(n <= capacity() || encoding == constant, "C++ extension vector capacity exceeded");
    count = n;
    if (kind == structure)
        for (auto &v : fields()) v.buffer->set_size(n);
}

void Buffer::unify(Unified &u) const {
    static const Selection identity{nullptr, {}, 0};
    static const uint32_t zeros[batch]{};
    static const Selection repeated{zeros, {}, batch};
    u.data = raw();
    u.validity = validity();
    u.selection = &identity;
    if (encoding == constant) {
        if (count <= batch) u.selection = &repeated;
        else {
            require(count <= batch_limit / sizeof(uint32_t), "C++ extension selection too large");
            auto p = std::shared_ptr<uint32_t[]>(new uint32_t[count]());
            u.owned = {p.get(), std::shared_ptr<void>(p, p.get()), count};
            u.selection = &u.owned;
        }
    }
}

Value Buffer::get(const LogicalType &type, uint64_t index) const {
    uint64_t i = row(index);
    Value v{type};
    if (!validity().valid(i)) return v;
    if (kind == strings) {
        auto &text = static_cast<Text *>(raw())[i];
        v.set_bytes(std::string(text.bytes(), text.size));
    } else if (kind == list || kind == array_buffer || kind == structure) {
        std::vector<Value> values;
        if (kind != structure) {
            auto e = entry(i);
            auto &c = child();
            require(e.length <= cell_limit / sizeof(Value), "C++ extension list value too large");
            values.reserve(e.length);
            for (uint64_t j = 0; j < e.length; ++j)
                values.push_back(c.buffer->get(c.type, e.offset + j));
        } else {
            for (auto &c : fields()) values.push_back(c.buffer->get(c.type, i));
        }
        v.set_children(std::move(values));
    } else {
        uint64_t width = lane_width(type.physical());
        require(width == at<uint64_t>(this, 96), "invalid C++ extension value width");
        std::memcpy(&v.data, static_cast<char *>(raw()) + i * width, width);
        v.is_null = false;
    }
    return v;
}

void Buffer::set(const LogicalType &type, uint64_t index, const Value &v) {
    uint64_t i = row(index);
    if (v.is_null) {
        validity().set(i, false);
        if (kind == structure)
            for (auto &f : fields()) f.buffer->set(f.type, i, v);
        if (kind == array_buffer) {
            auto e = entry(i);
            auto &c = child();
            for (uint64_t j = 0; j < e.length; ++j) c.buffer->set(c.type, e.offset + j, v);
        }
        return;
    }
    require(type.id() != sqlnull_id, "non-NULL value in C++ SQLNULL vector");
    if (!type.accepts_storage(v.type)) {
        // Vector::Append can pass an INTEGER Value to a BIGINT output.
        // Use the same checked conversion as the vector cast provider.
        ib_wide converted{};
        if (kind == standard && cast_integer_value(v, type, converted))
            return set(type, index, Value{type, false, converted});
        // Value(bool) is explicit. Passing a bool directly to SetValue can
        // therefore select Value(int32_t), even for a BOOLEAN column.
        if (kind == standard && type.id() == 10 && v.type.id() == 13 &&
            type.alias().empty() && v.type.alias().empty() && !type.has_extension() && !v.type.has_extension()) {
            require(at<uint64_t>(this, 96) == 1, "invalid C++ extension boolean width");
            int32_t value;
            std::memcpy(&value, &v.data, sizeof(value));
            static_cast<uint8_t *>(data())[i] = value != 0;
            validity().set(i, true);
            return;
        }
        // GEOMETRY needs the WKT parser even though its physical lane
        // has the same representation as VARCHAR.
        bool text = kind == strings && v.type.id() == 25 && v.type.alias().empty() &&
                    !v.type.has_extension() && !type.has_extension();
        if (text && type.id() == 60 && type.alias().empty()) {
            auto wkb = ipc::geometry(v.bytes());
            static_cast<Lanes *>(this)->put_text(i, wkb.data(), wkb.size());
            validity().set(i, true);
            return;
        }
        throw std::runtime_error("C++ extension vector value needs a cast");
    }
    if (kind == strings) {
        auto &s = v.bytes();
        static_cast<Lanes *>(this)->put_text(i, s.data(), s.size());
    } else if (kind == structure) {
        auto &values = v.children();
        auto &children = fields();
        require(values.size() == children.size(), "invalid C++ extension struct value");
        for (size_t j = 0; j < children.size(); ++j)
            children[j].buffer->set(children[j].type, i, values[j]);
    } else if (kind == array_buffer) {
        auto e = entry(i);
        auto &c = child();
        auto &values = v.children();
        require(values.size() == e.length, "incorrect C++ extension array length");
        for (size_t j = 0; j < values.size(); ++j) c.buffer->set(c.type, e.offset + j, values[j]);
    } else if (kind == list) {
        auto &c = child();
        auto &values = v.children();
        uint64_t start = c.buffer->count;
        require(values.size() <= UINT64_MAX - start, "C++ extension list size overflow");
        uint64_t end = start + values.size();
        if (end > c.buffer->capacity()) c.buffer->reserve(std::max(end, 2 * c.buffer->capacity()));
        c.buffer->set_size(end);
        static_cast<Entry *>(data())[i] = {start, values.size()};
        for (size_t j = 0; j < values.size(); ++j)
            c.buffer->set(c.type, start + j, values[j]);
    } else {
        uint64_t width = lane_width(type.physical());
        require(width == at<uint64_t>(this, 96), "invalid C++ extension value width");
        std::memcpy(static_cast<char *>(data()) + i * width, &v.data, width);
    }
    validity().set(i, true);
}

Ref Buffer::flatten(const LogicalType &t) const {
    if (encoding == flat) return {};
    return flatten_slice(t, Selection{}, count);
}

Ref Buffer::flatten_slice(const LogicalType &t, const Selection &s, uint64_t n) const {
    auto b = make_vector(t, budget(), std::max(batch, n)).buffer;
    b->set_size(n);
    for (uint64_t i = 0; i < n; ++i) b->set(t, i, get(t, s.index(i)));
    return b;
}

Ref Buffer::constant_slice(const LogicalType &t, uint64_t n) {
    auto b = make_vector(t, budget(), 1).buffer;
    b->set_type(constant);
    b->set_size(n);
    b->set(t, 0, get(t, 0));
    return b;
}

Ref Buffer::slice(const LogicalType &t, uint64_t start, uint64_t end) {
    require(start <= end && end <= count, "invalid C++ extension vector slice");
    auto b = make_vector(t, budget(), std::max(batch, end - start)).buffer;
    b->set_size(end - start);
    for (uint64_t i = start; i < end; ++i) b->set(t, i - start, get(t, i));
    return b;
}

void Buffer::copy(const Vector &src, const Selection &s, uint64_t n, uint64_t from, uint64_t to, uint64_t length) {
    require(from <= n && length <= n - from && to <= capacity() && length <= capacity() - to,
            "invalid C++ extension vector copy");
    for (uint64_t i = 0; i < length; ++i)
        set(src.type, to + i, src.buffer->get(src.type, s.index(from + i)));
}

uint64_t Buffer::data_size(const LogicalType &type, uint64_t n) const {
    auto bytes = n * lane_width(type.physical());
    if (kind == strings) {
        for (uint64_t j = 0; j < n; ++j) {
            auto i = row(j);
            if (validity().valid(i)) bytes += static_cast<Text *>(raw())[i].size;
        }
    } else if (kind == list || kind == array_buffer) {
        auto &c = child();
        bytes += c.buffer->data_size(c.type, c.buffer->count);
    } else if (kind == structure) {
        for (auto &f : fields()) bytes += f.buffer->data_size(f.type, n);
    }
    return bytes;
}

void Buffer::verify(const LogicalType &type, const Selection &s, uint64_t n) const {
    for (uint64_t i = 0; i < n; ++i) get(type, s.index(i));
}

struct Result {
    Budget budget;
    std::deque<std::string> strings;
    static void release(void *p) { delete static_cast<Result *>(p); }

    static Result &owner(ib_call &call) {
        if (!call.release) {
            call.owner = new Result;
            call.release = release;
        }
        require(call.release == release && call.owner, "unexpected C++ extension result owner");
        return *static_cast<Result *>(call.owner);
    }
};

// Packed integers are little-endian, with a second word for UBIGINT,
// 128-bit integers, large decimals and intervals.
ib_wide widen(const Vector &v, uint64_t i) {
    auto data = v.buffer->raw();
    auto physical = v.type.physical();
    ib_wide x{};
    switch (physical) {
    case 3: x.lo = static_cast<int8_t *>(data)[i]; break;
    case 5: x.lo = static_cast<int16_t *>(data)[i]; break;
    case 7: x.lo = static_cast<int32_t *>(data)[i]; break;
    case 11: {
        double d = static_cast<float *>(data)[i];
        std::memcpy(&x.lo, &d, 8);
        break;
    }
    default: {
        auto width = lane_width(physical);
        std::memcpy(&x, static_cast<uint8_t *>(data) + i * width, width);
    }
    }
    if (v.type.id() == timetz_id) {
        const auto zone = x.lo & 0xffffff;
        const auto us = x.lo >> 24;
        require(zone <= 115198 && us <= 86400000000ULL, "invalid C++ TIME WITH TIME ZONE");
        x.lo = (us + 100000000000ULL - (57599 - int64_t(zone)) * 1000000) * 131072 + zone;
    } else if (v.type.id() == 17 || v.type.id() == 18) {
        int64_t micros;
        auto tag = v.type.id() == 17 ? IB_TIMESTAMP_S : IB_TIMESTAMP_MS;
        require(ib_timestamp_micros(tag, int64_t(x.lo), &micros), "C++ timestamp out of range");
        x.lo = micros;
    }
    if ((physical == 5 || physical == 7 || physical == 9) && (x.lo & sign_bit)) x.hi = UINT64_MAX;
    return x;
}

void append(std::string &out, const void *src, size_t n) {
    require(n <= cell_limit - out.size(), "C++ extension value exceeds 512 MiB");
    out.append(static_cast<const char *>(src), n);
}
template<class T> void emit(std::string &out, T v) {
    append(out, &v, sizeof(v));
}

const Vector &resolve(const Vector &v, uint64_t &i) {
    auto p = &v;
    for (unsigned depth = 0; depth < 32; ++depth) {
        require(bool(p->buffer), "missing C++ extension vector buffer");
        auto &b = *p->buffer;
        if (b.encoding != dictionary) {
            i = b.row(i);
            return *p;
        }
        require(i < b.count && b.kind == dictionary_buffer, "invalid C++ extension dictionary");
        i = at<Selection>(&b, 56).index(i);
        p = at<Vector *>(&b, 88);
        require(p, "missing C++ extension dictionary");
    }
    throw std::runtime_error("C++ extension dictionary depth exceeded");
}

void check_output(const LogicalType &expected, const Vector &v, unsigned depth = 0) {
    require(depth < 96 && v.buffer && expected == v.type, "C++ extension output type mismatch");
    require(expected.id() != 51, "C++ state pointers cannot be returned as values");
    auto &b = *v.buffer;
    if (b.encoding == dictionary && b.kind == dictionary_buffer) {
        auto child = at<Vector *>(&b, 88);
        require(child, "missing C++ extension dictionary");
        check_output(expected, *child, depth + 1);
        return;
    }
    auto physical = expected.physical();
    if (physical == 24) {
        auto &fields = b.fields();
        require(fields.size() == expected.child_count(), "C++ extension struct arity changed");
        for (size_t j = 0; j < fields.size(); ++j) check_output(expected.child(j), fields[j], depth + 1);
    } else if (physical == 29) {
        require(b.kind == array_buffer && at<uint64_t>(&b, 96) == expected.array_size(),
                "C++ extension array stride changed");
        check_output(expected.child(), b.child(), depth + 1);
    } else {
        Kind kind = physical == 23 ? list : physical == 200 ? strings : standard;
        require(b.kind == kind && at<uint64_t>(&b, 96) == lane_width(physical),
                "C++ extension output buffer mismatch");
        if (kind == list) check_output(expected.child(), b.child(), depth + 1);
    }
}

void pack(const Vector &src, uint64_t i, std::string &out, bool tagged, bool nested) {
    auto &v = resolve(src, i);
    auto &b = *v.buffer;
    bool valid = b.validity().valid(i);
    if (tagged) emit(out, uint8_t(valid));
    else require(valid, "unexpected NULL C++ extension map entry");
    if (!valid) return;
    require(v.type.id() != sqlnull_id, "non-NULL C++ SQLNULL result");
    if (v.type.id() == enum_id || v.type.id() == variant_id) {
        auto text = v.type.id() == enum_id ? v.type.enum_label(uint32_t(widen(v, i).lo))
                                           : encode_variant(b.get(v.type, i));
        if (nested) emit(out, uint32_t(text.size()));
        append(out, text.data(), text.size());
    } else if (v.type.id() == type_id) {
        auto text = type_name(b.get(v.type, i).bytes());
        if (nested) emit(out, uint32_t(text.size()));
        append(out, text.data(), text.size());
    } else if (b.kind == structure) {
        if (v.type.id() == union_id) validate_union(b.get(v.type, i).children());
        for (auto &f : b.fields()) pack(f, i, out, true, true);
    } else if (b.kind == list || b.kind == array_buffer) {
        auto e = b.entry(i);
        emit(out, uint32_t(e.length));
        for (uint64_t j = 0; j < e.length; ++j)
            pack(b.child(), e.offset + j, out, v.type.id() != 102, true);
    } else if (v.type.id() == bit_id) {
        auto &s = static_cast<Text *>(b.data())[i];
        auto text = bit_text(s.bytes(), s.size);
        if (nested) emit(out, uint32_t(text.size()));
        append(out, text.data(), text.size());
    } else if (b.kind == strings) {
        auto &s = static_cast<Text *>(b.data())[i];
        if (nested) emit(out, s.size);
        append(out, s.bytes(), s.size);
    } else if (v.type.id() == 54) {
        auto x = widen(v, i);
        if (nested) emit(out, uint32_t(16));
        emit(out, __builtin_bswap64(x.hi ^ sign_bit));
        emit(out, __builtin_bswap64(x.lo));
    } else {
        uint8_t physical = v.type.physical();
        auto x = widen(v, i);
        if (physical == 21) {
            auto t = static_cast<Interval *>(b.data())[i];
            x = {uint64_t(t.micros), (uint64_t(t.months) << 32) + uint64_t(t.days) - (t.micros < 0)};
        }
        if (physical == 203) x.hi ^= sign_bit;
        emit(out, x.lo);
        if (physical == 8 || physical == 21 || physical == 203 || physical == 204) emit(out, x.hi);
    }
}

void store(ib_call &call, ib_vector &out, uint64_t j, const Vector &src, uint64_t i) {
    auto &v = resolve(src, i);
    auto &b = *v.buffer;
    out.valid[j] = b.validity().valid(i);
    if (!out.valid[j]) return;
    require(v.type.id() != sqlnull_id, "non-NULL C++ SQLNULL result");
    if (out.type == IB_VARCHAR || out.type == IB_JSON || out.type == IB_BLOB || out.type == IB_UUID ||
        out.type == IB_BIT || out.type == IB_BIGNUM || out.type >= IB_NESTED(0)) {
        auto &r = Result::owner(call);
        auto &s = r.strings.emplace_back();
        pack(v, i, s, false, false);
        r.budget.add(s.size());
        static_cast<ib_string *>(out.data)[j] = {s.data(), s.size()};
    } else if (out.type == IB_INTERVAL) {
        auto t = static_cast<Interval *>(b.data())[i];
        static_cast<ib_interval *>(out.data)[j] = {t.micros, t.days, t.months};
    } else {
        auto x = widen(v, i);
        if (out.type == IB_HUGEINT || out.type == IB_UHUGEINT || out.type >= 0x10000)
            static_cast<ib_wide *>(out.data)[j] = x;
        else std::memcpy(static_cast<char *>(out.data) + j * 8, &x.lo, 8);
    }
}
} // namespace

struct Chunk::Impl {
    DataChunk data;
    std::shared_ptr<Budget> budget = std::make_shared<Budget>();
    std::vector<uint64_t> tags;
    std::vector<LogicalType> schema;
    explicit Impl(uint64_t count) {
        require(count <= batch, "C++ extension chunk too large");
        if (count) data.count = count;
    }
    Vector &add(const LogicalType &type, uint64_t tag) {
        tags.push_back(tag);
        schema.push_back(type);
        auto &v = data.columns.emplace_back(make_vector(type, budget, batch));
        v.buffer->set_size(data.count.value_or(0));
        return v;
    }
};

Chunk::Chunk(const std::vector<Value> &values, const std::vector<uint64_t> *tags, uint64_t count)
    : impl(std::make_unique<Impl>(count)) {
    require(!tags || tags->size() == values.size(), "C++ constant schema mismatch");
    for (size_t i = 0; i < values.size(); ++i) {
        const auto &value = values[i];
        auto &v = impl->add(value.type, tags ? tags->at(i) : 0);
        v.buffer->set_type(constant);
        v.buffer->set(v.type, 0, value);
    }
}

Chunk::Chunk(const Module &m, const ib_vector *inputs, uint64_t argc, uint64_t n, uint64_t offset, uint64_t constants,
             const std::vector<LogicalType> *logical, const std::vector<const Value *> *defaults,
             const std::vector<uint8_t> *extra)
    : impl(std::make_unique<Impl>(n)) {
    require(!logical || logical->size() == argc, "C++ extension input schema mismatch");
    impl->data.count = n;
    for (uint64_t i = 0; i < argc; ++i) {
        if (defaults && defaults->at(i)) {
            append_constant(*defaults->at(i));
            continue;
        }
        auto &a = inputs[i];
        // Preserve the package's aliases and type parameters. ANY is bound
        // to the concrete input type for each callback.
        auto declared = logical ? (*logical)[i] : make_type(m, a.type);
        if (logical && has_any(declared)) declared = bind_any(declared, make_type(m, a.type));
        auto &v = impl->add(declared, a.type);
        // Constant vectors have logical cardinality n and one physical lane.
        const bool literal = i < 64 ? (constants >> i) & 1 : extra && (extra->at(i - 64) & IB_LITERAL);
        if (literal) v.buffer->set_type(constant);
        for (uint64_t j = 0; j < (literal && n ? 1 : n); ++j) {
            if (v.buffer->kind == strings && v.type.id() != type_id && v.type.id() != bit_id &&
                v.type.id() != bignum_id && a.valid[offset + j]) {
                auto s = static_cast<const ib_string *>(a.data)[offset + j];
                static_cast<Lanes &>(*v.buffer).put_text(j, s.data, s.size);
            } else {
                v.buffer->set(v.type, j, make_value(v.type, a, offset + j));
            }
        }
    }
}

Chunk::Chunk(const Module &m, const std::vector<uint64_t> &types, uint64_t n,
             const std::vector<LogicalType> *logical)
    : impl(std::make_unique<Impl>(n)) {
    require(!logical || logical->size() == types.size(), "C++ extension output schema mismatch");
    for (size_t i = 0; i < types.size(); ++i)
        impl->add(logical ? (*logical)[i] : make_type(m, types[i]), types[i]);
}

Chunk::Chunk(const Module &, void *state, uint64_t n) : impl(std::make_unique<Impl>(n)) {
    auto &v = impl->add(pointer_type(), IB_UBIGINT);
    std::fill_n(static_cast<void **>(v.buffer->data()), n, state);
}

Chunk::~Chunk() = default;
void *Chunk::chunk() { return &impl->data; }
void *Chunk::detach() { return new DataChunk(std::move(impl->data)); }
// Replace the vectors of an existing table output, retaining its own cache.
void Chunk::move_to(void *output) {
    auto &target = *static_cast<DataChunk *>(output);
    auto &source = impl->data;
    require(target.columns.size() == source.columns.size(), "C++ table output column count mismatch");
    for (size_t i = 0; i < source.columns.size(); ++i)
        require(target.columns[i].type == source.columns[i].type, "C++ table output type mismatch");
    target.columns = std::move(source.columns);
    target.count = source.count;
}
void destroy_chunk(void *p) { static_cast<DataChunk *>(p)->~DataChunk(); }
FlatColumn flat_column(const void *p) {
    require(p, "missing C++ extension vector");
    const auto &v = at<Vector>(p);
    require(v.buffer && v.buffer->encoding == flat, "expected a flat C++ extension vector");
    check_output(v.type, v);
    const auto &b = *v.buffer;
    require(b.count <= b.capacity(), "invalid flat C++ extension vector size");
    FlatColumn out{b.raw(), b.validity().bits, b.count, lane_width(v.type.physical()), {}};
    if (b.kind == structure) {
        for (auto &child : b.fields()) out.children.push_back(&child);
    } else if (b.kind == list || b.kind == array_buffer) out.children.push_back(&b.child());
    return out;
}
Value vector_value(const void *p, uint64_t row) {
    const auto &v = resolve(*static_cast<const Vector *>(p), row);
    return v.buffer->get(v.type, row);
}
void set_vector_value(void *p, uint64_t row, const Value &value) {
    auto &v = *static_cast<Vector *>(p);
    require(v.buffer && v.buffer->encoding == flat && row < v.buffer->capacity(), "invalid C++ cast output vector");
    v.buffer->set(v.type, row, value);
}
Value chunk_value(const void *p, uint64_t col, uint64_t row) {
    require(p, "missing C++ result chunk");
    const auto &data = *static_cast<const DataChunk *>(p);
    require(col < data.columns.size(), "C++ result column out of range");
    const auto &source = data.columns[col];
    require(source.buffer && row < data.count.value_or(source.buffer->count), "C++ result row out of range");
    return vector_value(&source, row);
}
void *Chunk::vectors() { return impl->data.columns.data(); }
void *Chunk::vector(uint64_t i) { return &impl->data.columns.at(i); }
void *Chunk::data(uint64_t i) { return impl->data.columns.at(i).buffer->data(); }
uint64_t Chunk::size() const {
    auto &d = impl->data;
    if (d.count) return *d.count;
    return d.columns.empty() || !d.columns[0].buffer ? 0 : d.columns[0].buffer->count;
}

void Chunk::append_constant(const Value &value) {
    auto &v = impl->add(value.type, 0);
    v.buffer->set_type(constant);
    v.buffer->set(v.type, 0, value);
}

void Chunk::expand_last_struct() {
    auto &columns = impl->data.columns;
    require(!columns.empty() && columns.back().type.id() == 100, "expected C++ keyword struct");
    auto n = size();
    auto parent = columns.back().buffer;
    auto &fields = parent->fields();
    for (uint64_t i = 0; i < n; ++i)
        require(parent->validity().valid(parent->row(i)), "NULL C++ keyword struct");
    columns.pop_back();
    impl->schema.pop_back();
    impl->tags.pop_back();
    for (auto &field : fields) {
        columns.push_back(field);
        impl->schema.push_back(field.type);
        impl->tags.push_back(0);
    }
}

void Chunk::truncate(size_t columns) {
    require(columns <= impl->data.columns.size(), "invalid C++ bound argument count");
    impl->data.columns.resize(columns);
    impl->schema.resize(columns);
    impl->tags.resize(columns);
}

void Chunk::cast(size_t column, const LogicalType &target, Value (*convert)(const Value &, const LogicalType &)) {
    auto &source = impl->data.columns.at(column);
    auto result = make_vector(target, impl->budget, batch);
    result.buffer->set_size(size());
    bool literal = source.buffer->encoding == constant;
    if (literal) result.buffer->set_type(constant);
    for (uint64_t i = 0; i < (literal ? 1 : size()); ++i) {
        auto value = source.buffer->get(source.type, i);
        result.buffer->set(target, i, convert(value, target));
    }
    source = std::move(result);
    impl->schema[column] = target;
    impl->tags[column] = 0; // the input tag no longer describes this column
}

// A replacement reference can have a different nested type index from the
// output. Compare the full types, then pack with the registered output tag.
void Chunk::project(ib_call &call, size_t column, uint64_t offset, const LogicalType &result) const {
    require(offset <= call.count && size() <= call.count - offset, "invalid C++ scalar projection range");
    const auto &v = impl->data.columns.at(column);
    check_output(result, v);
    for (uint64_t i = 0; i < size(); ++i) store(call, *call.out, offset + i, v, i);
}

void Chunk::copy(ib_call &call, uint64_t n, uint64_t to, uint64_t from, const std::vector<uint64_t> *projection) const {
    require(from <= size() && n <= size() - from && to <= call.count && n <= call.count - to,
            "invalid C++ extension output range");
    auto &cols = impl->data.columns;
    require(cols.size() == impl->tags.size(), "C++ extension changed output column count");
    const auto width = projection ? projection->size() : cols.size();
    for (size_t i = 0; i < width; ++i) {
        size_t k = projection ? (*projection)[i] : i;
        require(k < cols.size(), "C++ extension projection out of range");
        auto out = call.out[i];
        require(impl->tags[k] && out.type == impl->tags[k], "C++ extension output type mismatch");
        check_output(impl->schema[k], cols[k]);
        for (uint64_t j = 0; j < n; ++j) store(call, out, to + j, cols[k], from + j);
    }
}
} // namespace ibcpp
