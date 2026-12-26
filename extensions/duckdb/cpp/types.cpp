#include "types.hpp"
#include "aliases.hpp"
#include "crs.hpp"
#include "packed.h"
#include <atomic>
#include <type_traits>

namespace ibcpp {
namespace {
struct Leaf {
    uint64_t ib;
    uint8_t id, physical;
};
constexpr Leaf leaves[] = {
    {IB_BOOL,10,1}, {IB_TINYINT,11,3}, {IB_SMALLINT,12,5}, {IB_INTEGER,13,7}, {IB_BIGINT,14,9},
    {IB_DATE,15,7}, {IB_TIME,16,9}, {IB_TIMESTAMP,19,9}, {IB_TIMESTAMP_NS,20,9},
    {IB_FLOAT,22,11}, {IB_DOUBLE,23,12}, {IB_VARCHAR,25,200}, {IB_BLOB,26,200},
    {IB_INTERVAL,27,21}, {IB_UTINYINT,28,2}, {IB_USMALLINT,29,4}, {IB_UINTEGER,30,6},
    {IB_UBIGINT,31,8}, {IB_TIMESTAMPTZ,32,9}, {IB_TIMESTAMPTZ_NS,33,9},
    {IB_UHUGEINT,49,203}, {IB_HUGEINT,50,204}, {IB_UUID,54,204}
};
constexpr uint8_t decimal_id = 21, geometry_id = 60, struct_id = 100, list_id = 101, map_id = 102;
constexpr uint8_t decimal_info = 2, list_info = 4, struct_info = 5, any_info = 10, geo_info = 13;
struct Decimal { uint8_t width, scale; };
using CRS = crs::Definition;
struct AnyParameters {
    LogicalType target;
    uint64_t score;
};
using Fields = std::vector<std::pair<std::string, LogicalType>>;
static_assert(sizeof(Fields::value_type) == 40);

Leaf leaf(uint64_t ib) {
    if ((ib >> 16) == 1) {
        uint8_t width = ib >> 8;
        if (IB_DECIMAL(width, ib & 255))
            return {ib, decimal_id, uint8_t(width <= 4 ? 5 : width <= 9 ? 7 : width <= 18 ? 9 : 204)};
    }
    for (auto type : leaves)
        if (type.ib == ib) return type;
    throw std::runtime_error("invalid Iceblood leaf type");
}
}

uint8_t physical_type(uint64_t ib) { return ib == IB_JSON ? 200 : leaf(ib).physical; }

// The ABI puts an intrusive counter after the four tag bytes. The
// destructor for the last reference belongs to the allocating module.
struct TypeInfo {
    uint8_t kind, id, physical;
    bool immortal;
    std::atomic<uint32_t> refs{1};
    std::string alias;
    void *extension = nullptr;

    TypeInfo(uint8_t kind, uint8_t id, uint8_t physical, bool immortal = false)
        : kind(kind), id(id), physical(physical), immortal(immortal) {}
    virtual ~TypeInfo() = default;
    virtual void serialize(void *) const { throw std::runtime_error("C++ type serialization unsupported"); }
    virtual std::unique_ptr<TypeInfo> clone() const {
        auto copy = std::make_unique<TypeInfo>(kind, id, physical);
        copy->alias = alias;
        copy->refs = 0; // unadopted
        return copy;
    }
    virtual bool equal(const TypeInfo *other) const;
};
static_assert(sizeof(TypeInfo) == 56);

namespace {
template<class T> struct Parameterized : TypeInfo {
    T param;
    Parameterized(uint8_t kind, uint8_t id, uint8_t physical, T param)
        : TypeInfo(kind, id, physical), param(std::move(param)) {}
    std::unique_ptr<TypeInfo> clone() const override {
        auto copy = std::make_unique<Parameterized>(kind, id, physical, param);
        copy->alias = alias;
        copy->refs = 0;
        return copy;
    }
};

template<class T> const T &param(const TypeInfo *info) { return at<T>(info, sizeof(TypeInfo)); }

bool same_name(const std::string &a, const std::string &b) {
    auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (fold(a[i]) != fold(b[i])) return false;
    return true;
}
}

bool TypeInfo::equal(const TypeInfo *other) const {
    if (this == other) return true;
    if (id != other->id || alias != other->alias || extension != other->extension) return false;
    if (kind != other->kind) return false;
    if (kind == any_info) {
        const auto &a = param<AnyParameters>(this), &b = param<AnyParameters>(other);
        return a.score == b.score && a.target == b.target;
    }
    if (kind == geo_info) {
        const auto &a = param<CRS>(this), &b = param<CRS>(other);
        return a.kind == b.kind && a.definition == b.definition;
    }
    if (kind == decimal_info) {
        auto a = param<Decimal>(this), b = param<Decimal>(other);
        return a.width == b.width && a.scale == b.scale;
    }
    if (kind == list_info)
        return param<LogicalType>(this) == param<LogicalType>(other);
    if (kind == struct_info) {
        auto &a = param<Fields>(this), &b = param<Fields>(other);
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (!same_name(a[i].first, b[i].first) || !(a[i].second == b[i].second)) return false;
    }
    return true;
}

bool LogicalType::operator==(const LogicalType &other) const {
    return info->TypeInfo::equal(other.info);
}

LogicalType::LogicalType() {
    static TypeInfo invalid(0, 0, 255, true);
    info = &invalid;
}
LogicalType::LogicalType(const LogicalType &other) : info(other.info) {
    if (!info->immortal) info->refs.fetch_add(1, std::memory_order_relaxed);
}
LogicalType &LogicalType::operator=(LogicalType other) {
    std::swap(info, other.info);
    return *this;
}
LogicalType::~LogicalType() {
    if (!info->immortal && info->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete info;
}
uint8_t LogicalType::id() const { return info->id; }
uint8_t LogicalType::physical() const { return info->physical; }
const std::string &LogicalType::alias() const { return info->alias; }
bool LogicalType::has_extension() const { return info->extension != nullptr; }
void LogicalType::set_alias(std::string name) {
    if (name == info->alias) return;
    // Shared type information, including builtin types, is immutable.
    auto copy = info->kind ? info->clone() : std::make_unique<TypeInfo>(1, id(), physical());
    copy->alias = std::move(name);
    copy->id = id();
    copy->physical = physical();
    copy->refs = 1;
    *this = LogicalType(copy.release());
}
const std::string &LogicalType::crs() const {
    static const std::string empty;
    if (id() != geometry_id || info->kind <= 1) return empty;
    if (info->kind != geo_info) throw std::runtime_error("invalid C++ geometry type");
    const auto &c = param<CRS>(info);
    if (c.kind > 4 || (c.kind == 0) != c.definition.empty()) throw std::runtime_error("invalid C++ geometry CRS");
    return c.definition;
}
bool is_any(const LogicalType &type) {
    if (type.id() != any_id) return false;
    if (type.physical() == 255 && type.alias().empty() && !type.has_extension()) {
        if (!type.info->kind) return true;
        if (type.info->kind == any_info) {
            const auto &p = param<AnyParameters>(type.info);
            if (p.target.info && p.target.id() == any_id && !p.target.info->kind && p.score == 5) return true;
        }
    }
    throw std::runtime_error("unsupported constrained C++ ANY parameter");
}
LogicalType LogicalType::child() const {
    if (info->kind != list_info) throw std::runtime_error("expected a list or map");
    return param<LogicalType>(info);
}
LogicalType LogicalType::child(size_t index) const {
    if (info->kind != struct_info) throw std::runtime_error("expected a struct");
    return param<Fields>(info).at(index).second;
}

LogicalType pointer_type() { return LogicalType(new TypeInfo(0, 51, 8)); }
LogicalType type_type() { return LogicalType(new TypeInfo(0, 6, 200)); }
LogicalType copy_type(const void *logical) {
    if (!logical || !at<TypeInfo *>(logical)) throw std::runtime_error("missing C++ logical type");
    return at<LogicalType>(logical);
}
uint8_t logical_id(const void *logical) { return copy_type(logical).id(); }

namespace {
LogicalType structure(Fields fields) {
    return LogicalType(new Parameterized<Fields>(struct_info, struct_id, 24, std::move(fields)));
}

uint64_t decode(Module &, const LogicalType &, size_t, size_t &);

uint64_t storage_type(Module &m, const LogicalType &logical, size_t depth, size_t &nodes) {
    auto *t = logical.info;
    if (t->id == geometry_id && t->physical == 200) {
        if (depth >= 32 || ++nodes > 4096) throw std::runtime_error("oversized C++ geometry type");
        return m.shape(IB_GEOMETRY, {{logical.crs(), IB_BLOB}});
    }
    for (auto type : leaves)
        if (t->id == type.id && t->physical == type.physical && t->kind <= 1) return type.ib;
    if (t->id == decimal_id && t->kind == decimal_info) {
        auto d = param<Decimal>(t);
        uint64_t ib = IB_DECIMAL(d.width, d.scale);
        if (ib && physical_type(ib) == t->physical) return ib;
    }
    if (depth >= 32) throw std::runtime_error("C++ type nesting exceeds 32 levels");
    if ((t->id == list_id || t->id == map_id) && t->physical == 23 && t->kind == list_info) {
        const auto &child = param<LogicalType>(t);
        if (t->id == list_id) return m.shape(IB_LIST, {{"", decode(m, child, depth + 1, nodes)}});
        auto *element = child.info;
        // A map has a synthetic struct per entry, absent from Iceblood's shape graph.
        if (!element || element->id != struct_id || element->kind != struct_info ||
            element->physical != 24 || param<Fields>(element).size() != 2)
            throw std::runtime_error("invalid C++ map entry");
        if (!child.alias().empty() || child.has_extension())
            throw std::runtime_error("unsupported C++ map entry metadata");
        auto &fields = param<Fields>(element);
        return m.shape(IB_MAP, {{"", decode(m, fields[0].second, depth + 1, nodes)},
                                {"", decode(m, fields[1].second, depth + 1, nodes)}});
    }
    if (t->id == struct_id && t->physical == 24 && t->kind == struct_info) {
        const auto &fields = param<Fields>(t);
        if (fields.empty() || fields.size() > 4096 - nodes) throw std::runtime_error("invalid C++ struct arity");
        std::vector<std::pair<std::string, uint64_t>> children;
        for (const auto &[name, type] : fields) {
            if (name.empty() || name.size() > 4095 || name.find('\0') != std::string::npos)
                throw std::runtime_error("invalid C++ struct field name");
            children.emplace_back(name, decode(m, type, depth + 1, nodes));
        }
        return m.shape(IB_STRUCT, children);
    }
    throw std::runtime_error("unsupported C++ logical type " + std::to_string(t->id));
}

uint64_t decode(Module &m, const LogicalType &type, size_t depth, size_t &nodes) {
    if (!type.info || ++nodes > 4096) throw std::runtime_error("invalid or oversized C++ type");
    return alias_type(m, type, storage_type(m, type, depth, nodes));
}

LogicalType geometry(const std::string &definition) {
    if (definition.empty()) return LogicalType(new TypeInfo(0, geometry_id, 200));
    auto metadata = crs::Reader(definition).read();
    return LogicalType(new Parameterized<CRS>(geo_info, geometry_id, 200, std::move(metadata)));
}
}

uint64_t read_type(Module &m, const void *logical) {
    size_t nodes = 0;
    return decode(m, copy_type(logical), 0, nodes);
}

LogicalType make_type(const Module &m, uint64_t ib) {
    if (ib == IB_ANY) return LogicalType(new TypeInfo(0, any_id, 255));
    if (ib == IB_JSON) {
        LogicalType json(new TypeInfo(1, 25, 200));
        json.info->alias = "JSON";
        return json;
    }
    if (ib < IB_NESTED(0)) {
        auto t = leaf(ib);
        if (t.id == decimal_id) {
            Decimal d{uint8_t(ib >> 8), uint8_t(ib)};
            return LogicalType(new Parameterized<Decimal>(decimal_info, decimal_id, t.physical, d));
        }
        return LogicalType(new TypeInfo(0, t.id, t.physical));
    }
    const auto &s = m.shapes.at(ib - IB_NESTED(0));
    if (s.kind == IB_GEOMETRY) {
        if (s.count != 1 || !s.fields || !s.fields[0].name || s.fields[0].type != IB_BLOB)
            throw std::runtime_error("invalid C++ geometry descriptor");
        return geometry(s.fields[0].name);
    }
    // GEOGRAPHY packages may use a custom S2 encoding instead of WKB.
    if (s.kind == IB_GEOGRAPHY) throw std::runtime_error("unsupported C++ GEOGRAPHY input");
    if (s.kind == IB_LIST)
        return LogicalType(new Parameterized<LogicalType>(list_info, list_id, 23, make_type(m, s.fields[0].type)));
    Fields fields;
    for (size_t i = 0; i < s.count; ++i) {
        auto name = s.kind == IB_MAP ? (i ? "value" : "key") : s.fields[i].name;
        fields.emplace_back(name, make_type(m, s.fields[i].type));
    }
    auto entry = structure(std::move(fields));
    if (s.kind == IB_STRUCT) return entry;
    return LogicalType(new Parameterized<LogicalType>(list_info, map_id, 23, entry));
}

size_t LogicalType::child_count() const {
    if (info->kind == struct_info) return param<Fields>(info).size();
    return info->kind == list_info ? 1 : 0;
}

namespace {
// The shared_ptr control block is owned by the creator. Both payload
// variants start at byte 16, following the vptr and the payload tag.
template<class T> struct Payload {
    uint8_t tag;
    T value;
    Payload(uint8_t tag, T &&value) : tag(tag), value(std::move(value)) {}
    virtual ~Payload() = default;
    virtual bool equal(const void *other) const {
        if (other == this) return true;
        if constexpr (std::is_same_v<T, std::string>) return value == at<std::string>(other, 16);
        throw std::runtime_error("C++ nested value comparison unsupported");
    }
};
}

const std::string &Value::bytes() const {
    if (is_null || !info || at<uint8_t>(info.get(), 8) != 1) throw std::runtime_error("expected string value");
    return at<std::string>(info.get(), 16);
}
const std::vector<Value> &Value::children() const {
    if (is_null || !info || at<uint8_t>(info.get(), 8) != 2) throw std::runtime_error("expected nested value");
    return at<std::vector<Value>>(info.get(), 16);
}
void Value::set_bytes(std::string bytes) {
    info = std::make_shared<Payload<std::string>>(1, std::move(bytes));
    is_null = false;
}
void Value::set_children(std::vector<Value> children) {
    info = std::make_shared<Payload<std::vector<Value>>>(2, std::move(children));
    is_null = false;
}
Value copy_value(const void *value) {
    if (!value) throw std::runtime_error("missing C++ value");
    return at<Value>(value);
}

namespace {
constexpr uint64_t sign = uint64_t(1) << 63;
constexpr size_t limit = 512u << 20;

void require(bool ok) {
    if (!ok) throw std::runtime_error("invalid C++ extension input value");
}

void bytes(Value &v, ib_string s) {
    require(s.size <= limit && (s.size == 0 || s.data));
    if (v.type.id() == 54) {
        require(s.size == 16);
        const auto *p = reinterpret_cast<const uint8_t *>(s.data);
        for (int i = 0; i < 8; ++i) {
            v.data.hi = (v.data.hi << 8) | p[i];
            v.data.lo = (v.data.lo << 8) | p[i + 8];
        }
        v.data.hi ^= sign;
        v.is_null = false;
    } else {
        v.set_bytes(std::string(s.data ? s.data : "", s.size));
    }
}

// Numeric slots are already sign- or zero-extended, so every narrow
// integer occupies its physical lane at the start of the union.
void fixed(Value &v, ib_wide data, bool packed) {
    if (v.type.physical() == 11) {
        double d;
        std::memcpy(&d, &data.lo, sizeof d);
        float f = static_cast<float>(d);
        std::memcpy(&v.data.lo, &f, sizeof f);
    } else if (v.type.physical() == 21) {
        uint64_t words = data.hi;
        if (packed) {
            words += data.lo >> 63;
            // Packed days were sign-extended into the months word.
            if (int32_t(words) < 0) words += uint64_t(1) << 32;
        }
        v.data = {(words >> 32) | (words << 32), data.lo};
    } else {
        if (packed && v.type.physical() == 203) data.hi ^= sign;
        if (packed && v.type.physical() == 8) require(data.hi == 0);
        v.data = data;
    }
    v.is_null = false;
}

struct Unpack {
    ib_reader r;
    size_t remaining = limit;

    void consume(size_t n) {
        if (n > remaining) throw std::runtime_error("C++ nested value exceeds memory limit");
        remaining -= n;
    }

    Value read(const LogicalType &type, bool tagged) {
        Value v{type};
        if (tagged) {
            uint8_t valid = 0;
            require(ib_read_u8(&r, &valid) && valid <= 1);
            if (!valid) return v;
        }
        uint8_t physical = type.physical();
        if (physical == 23 || physical == 24) {
            bool list = physical == 23;
            uint32_t count = type.child_count();
            if (list) require(ib_read_u32(&r, &count));
            require(count <= r.size - r.at);
            consume(sizeof(Value) * count + sizeof(Payload<std::vector<Value>>));
            std::vector<Value> children;
            children.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                // A map stores no validity tag for its synthetic entry.
                children.push_back(read(list ? type.child() : type.child(i), type.id() != map_id));
                if (type.id() == map_id) require(!children.back().children()[0].is_null);
            }
            v.set_children(std::move(children));
        } else if (physical == 200 || type.id() == 54) {
            uint32_t length = 0;
            require(ib_read_u32(&r, &length) && length <= r.size - r.at);
            consume(sizeof(Payload<std::string>) + length);
            bytes(v, {reinterpret_cast<const char *>(r.data + r.at), length});
            r.at += length;
        } else {
            ib_wide data{};
            require(ib_read_u64(&r, &data.lo));
            if (physical == 8 || physical == 21 || physical == 203 || physical == 204)
                require(ib_read_u64(&r, &data.hi));
            fixed(v, data, true);
        }
        return v;
    }
};
}

Value make_value(const LogicalType &type, const ib_vector &arg, uint64_t row) {
    require(type.id() != any_id && arg.type != IB_ANY);
    Value v{type};
    require(arg.valid && arg.valid[row] <= 1);
    if (!arg.valid[row]) return v;
    require(arg.data);
    auto physical = type.physical();
    if (physical == 23 || physical == 24 || physical == 200 || type.id() == 54) {
        ib_string s = at<ib_string>(arg.data, row * sizeof(ib_string));
        if (physical == 23 || physical == 24) {
            require(s.data && s.size <= limit);
            Unpack parser{{reinterpret_cast<const uint8_t *>(s.data), s.size, 0}};
            v = parser.read(type, false);
            require(parser.r.at == s.size);
        } else {
            bytes(v, s);
        }
    } else {
        size_t width = physical == 21 || physical == 203 || physical == 204 || type.id() == decimal_id ? 16 : 8;
        ib_wide data{};
        std::memcpy(&data, static_cast<const char *>(arg.data) + row * width, width);
        fixed(v, data, false);
    }
    return v;
}

Value make_value(const Module &m, const ib_vector &arg, uint64_t row) {
    return make_value(make_type(m, arg.type), arg, row);
}
}
