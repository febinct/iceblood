#include "types.hpp"
#include "aliases.hpp"
#include "crs.hpp"
#include "packed.h"
#include "variant.hpp"
#include "vectors.hpp"
#include <atomic>
#include <string_view>
#include <type_traits>
#include <unordered_set>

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
constexpr uint8_t enum_info = 6, array_info = 9;
struct ArrayParameters {
    LogicalType child;
    uint32_t size;
};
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

// An ENUM owns the ordered VARCHAR Vector at 56, then a dictionary kind
// and count. The package's hash table is private to its implementation.
uint32_t dict_size(const TypeInfo *t) {
    if (t->id != enum_id || t->kind != enum_info || at<uint8_t>(t, 80) != 1 ||
        logical_id(reinterpret_cast<const char *>(t) + 56) != 25)
        throw std::runtime_error("invalid C++ enum dictionary");
    auto n = at<uint64_t>(t, 88);
    if (!n || n > UINT32_MAX || t->physical != (n <= 255 ? 2 : n <= 65535 ? 4 : 6))
        throw std::runtime_error("invalid C++ enum width");
    return uint32_t(n);
}

std::string label(const TypeInfo *t, uint32_t index) {
    if (index >= dict_size(t)) throw std::runtime_error("C++ enum index out of bounds");
    return vector_value(reinterpret_cast<const char *>(t) + 56, index).bytes();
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
    if (kind == array_info) {
        auto &a = param<ArrayParameters>(this), &b = param<ArrayParameters>(other);
        return a.size == b.size && a.child == b.child;
    }
    if (kind == enum_info) {
        auto count = dict_size(this);
        if (count != dict_size(other)) return false;
        for (uint32_t i = 0; i < count; ++i)
            if (label(this, i) != label(other, i)) return false;
    }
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
// SetValue can construct an alias from its exact storage type. A list
// constructor can omit both the list alias and aliases on its elements.
// Never discard a different alias or reinterpret equal-width logical types.
bool LogicalType::accepts_storage(const LogicalType &source) const {
    if (*this == source) return true;
    if (id() != source.id() || physical() != source.physical() || has_extension() ||
        source.has_extension() || !source.alias().empty()) return false;
    if (id() == list_id) return child().accepts_storage(source.child());
    return !alias().empty() && info->kind <= 1 && source.info->kind <= 1;
}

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
    if (info->kind == array_info) return param<ArrayParameters>(info).child;
    if (info->kind != list_info) throw std::runtime_error("expected a list or map");
    return param<LogicalType>(info);
}
uint32_t LogicalType::array_size() const {
    if (id() != array_id || physical() != 29 || info->kind != array_info)
        throw std::runtime_error("invalid C++ array type");
    auto n = param<ArrayParameters>(info).size;
    if (!n || n > 100000) throw std::runtime_error("invalid or unresolved C++ array size");
    return n;
}
uint32_t LogicalType::enum_size() const { return dict_size(info); }
std::string LogicalType::enum_label(uint32_t index) const { return label(info, index); }
LogicalType LogicalType::child(size_t index) const {
    if (info->kind != struct_info) throw std::runtime_error("expected a struct");
    return param<Fields>(info).at(index).second;
}

LogicalType pointer_type() { return LogicalType(new TypeInfo(0, 51, 8)); }
LogicalType unknown_type() { return LogicalType(new TypeInfo(0, 2, 255)); }
LogicalType sqlnull_type() { return LogicalType(new TypeInfo(0, sqlnull_id, 7)); }
LogicalType type_type() { return LogicalType(new TypeInfo(0, 6, 200)); }
LogicalType copy_type(const void *logical) {
    if (!logical || !at<TypeInfo *>(logical)) throw std::runtime_error("missing C++ logical type");
    return at<LogicalType>(logical);
}
uint8_t logical_id(const void *logical) { return copy_type(logical).id(); }

namespace {
// A table bind can borrow a list of byte spans for the cursor's lifetime.
// Only this complete pair is representable. Neither member comes from an
// integer supplied by SQL, and POINTER itself is never a storage type.
bool buffer_list(const LogicalType &t) {
    if (t.id() != list_id || t.physical() != 23 || t.info->kind != list_info ||
        !t.alias().empty() || t.has_extension()) return false;
    auto entry = t.child();
    if (entry.id() != struct_id || entry.physical() != 24 || entry.info->kind != struct_info ||
        !entry.alias().empty() || entry.has_extension()) return false;
    auto &fields = param<Fields>(entry.info);
    return fields.size() == 2 && fields[0].first == "ptr" && fields[1].first == "size" &&
           fields[0].second == pointer_type() && fields[0].second.physical() == 8 &&
           fields[1].second.id() == 31 && fields[1].second.physical() == 8 &&
           !fields[1].second.info->kind && fields[1].second.alias().empty() && !fields[1].second.has_extension();
}

LogicalType structure(Fields fields) {
    return LogicalType(new Parameterized<Fields>(struct_info, struct_id, 24, std::move(fields)));
}

uint64_t decode(Module &, const LogicalType &, size_t, size_t &);

uint64_t storage_type(Module &m, const LogicalType &logical, size_t depth, size_t &nodes) {
    auto *t = logical.info;
    if (t->id == sqlnull_id && t->physical == 7 && t->kind <= 1) return IB_INTEGER;
    if (t->id == enum_id) {
        logical.enum_size();
        return IB_VARCHAR;
    }
    if (t->id == variant_id) {
        auto canonical = variant_type();
        if (t->physical != 24 || t->kind != struct_info || logical.child_count() != 4)
            throw std::runtime_error("invalid C++ VARIANT layout");
        for (size_t i = 0; i < 4; ++i)
            if (!(logical.child(i) == canonical.child(i))) throw std::runtime_error("invalid C++ VARIANT fields");
        return IB_JSON;
    }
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
    if (t->id == array_id) {
        logical.array_size();
        return m.shape(IB_LIST, {{"", decode(m, logical.child(), depth + 1, nodes)}});
    }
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
    if ((t->id == struct_id || t->id == tuple_id || t->id == union_id) &&
        t->physical == 24 && t->kind == struct_info) {
        const auto &fields = param<Fields>(t);
        if (fields.empty() || fields.size() > 4096 - nodes) throw std::runtime_error("invalid C++ struct arity");
        if (t->id == union_id && (fields.size() < 2 || fields.size() > 256 ||
            !fields.front().first.empty() || fields.front().second.id() != 28))
            throw std::runtime_error("invalid C++ union declaration");
        std::vector<std::pair<std::string, uint64_t>> children;
        std::unordered_set<std::string> names;
        for (const auto &[field, type] : fields) {
            auto name = field;
            if (t->id == tuple_id) {
                if (!field.empty()) throw std::runtime_error("unexpected C++ tuple field name");
                name = std::to_string(children.size() + 1);
            }
            if (t->id == union_id && children.empty()) name = "tag";
            if (name.empty() || name.size() > 4095 || name.find('\0') != std::string::npos ||
                !names.insert(type_key(name)).second)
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

LogicalType variant_type() {
    Module m;
    auto list = [&](uint64_t child) { return make_type(m, m.shape(IB_LIST, {{"", child}})); };
    Fields fields;
    fields.emplace_back("keys", list(IB_VARCHAR));
    fields.emplace_back("children", list(m.shape(IB_STRUCT, {{"keys_index", IB_UINTEGER}, {"values_index", IB_UINTEGER}})));
    fields.emplace_back("values", list(m.shape(IB_STRUCT, {{"type_id", IB_UTINYINT}, {"byte_offset", IB_UINTEGER}})));
    fields.emplace_back("data", make_type(m, IB_BLOB));
    return LogicalType(new Parameterized<Fields>(struct_info, variant_id, 24, std::move(fields)));
}

uint64_t table_parameter_type(Module &m, const LogicalType &type) {
    if (buffer_list(type)) return m.shape(IB_LIST, {{"", IB_BLOB}});
    return read_type(m, &type);
}

uint64_t read_type(Module &m, const void *logical) {
    size_t nodes = 0;
    return decode(m, copy_type(logical), 0, nodes);
}

struct ResultSchema {
    Module types;
    std::string name;
    ib_field field;
    explicit ResultSchema(const LogicalType &result, const char *label = "result")
        : name(label), field(aliased_field(name, read_type(types, &result), result)) {}
};

void describe_result(ib_call &call, const LogicalType &result, const char *field) {
    auto owner = std::make_unique<ResultSchema>(result, field);
    const auto &shapes = owner->types.shapes;
    *reinterpret_cast<ib_table_schema *>(call.out) = {1, &owner->field, shapes.size(), shapes.data()};
    call.owner = owner.release();
    call.release = [](void *p) { delete static_cast<ResultSchema *>(p); };
}

void verify_result(const Module &module, const ib_call &call, const LogicalType &result) {
    Module view;
    view.shapes = module.shapes;
    const auto &frame = reinterpret_cast<const ib_call_with_types &>(call);
    if (frame.type_count) {
        if (!frame.types || frame.type_count > 1024 - view.shapes.size())
            throw std::runtime_error("invalid C++ output shape table");
        view.shapes.insert(view.shapes.end(), frame.types, frame.types + frame.type_count);
    }
    // Compare schema-local storage types. The worker may have registered
    // the same shape under another index, or erased an opaque alias.
    auto expected = make_type(view, call.out->type);
    ResultSchema actual(result);
    if (read_type(actual.types, &expected) != (actual.field.type & ~IB_ALIASED_FIELD))
        throw std::runtime_error("C++ result changed after planning");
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
    return info->kind == list_info || info->kind == array_info ? 1 : 0;
}

namespace {
bool contains_any(const LogicalType &type, size_t depth, size_t &nodes) {
    if (!type.info || depth > 64 || ++nodes > 8192) throw std::runtime_error("invalid C++ parameter type");
    if (is_any(type)) return true;
    if (type.info->kind == list_info || type.info->kind == array_info)
        return contains_any(type.child(), depth + 1, nodes);
    bool found = false;
    for (size_t i = 0; i < type.child_count(); ++i)
        found |= contains_any(type.child(i), depth + 1, nodes);
    return found;
}

// Preserve declared aliases, fixed lengths and concrete siblings. Validate
// the resolved host storage graph before any physical lane can be read.
LogicalType specialize(const LogicalType &pattern, const LogicalType &actual) {
    if (is_any(pattern)) return actual;
    if (!has_any(pattern)) return pattern;
    if (pattern.has_extension()) throw std::runtime_error("unsupported C++ extension type metadata");
    LogicalType result;
    if (pattern.info->kind == list_info) {
        if (actual.id() != pattern.id())
            throw std::runtime_error(pattern.id() == list_id ? "expected a LIST argument" : "expected a MAP argument");
        result = LogicalType(new Parameterized<LogicalType>(list_info, pattern.id(), 23,
                                                            specialize(pattern.child(), actual.child())));
    } else if (pattern.info->kind == array_info) {
        if (actual.id() != list_id && actual.id() != array_id) throw std::runtime_error("expected a LIST argument");
        ArrayParameters p{specialize(pattern.child(), actual.child()), pattern.array_size()};
        result = LogicalType(new Parameterized<ArrayParameters>(array_info, array_id, 29, std::move(p)));
    } else {
        if (actual.info->kind != struct_info || actual.child_count() != pattern.child_count())
            throw std::runtime_error("C++ nested ANY arity mismatch");
        auto fields = param<Fields>(pattern.info);
        for (size_t i = 0; i < fields.size(); ++i)
            fields[i].second = specialize(fields[i].second, actual.child(i));
        result = LogicalType(new Parameterized<Fields>(struct_info, pattern.id(), 24, std::move(fields)));
    }
    result.info->alias = pattern.alias();
    return result;
}
}

bool has_any(const LogicalType &type) {
    size_t nodes = 0;
    return contains_any(type, 0, nodes);
}

LogicalType bind_any(const LogicalType &declared, const LogicalType &concrete) {
    auto result = specialize(declared, concrete);
    Module schema;
    auto expected = make_type(schema, read_type(schema, &result));
    auto actual = make_type(schema, read_type(schema, &concrete));
    if (!(expected == actual)) throw std::runtime_error("C++ nested ANY argument type mismatch");
    return result;
}

void validate_union(const std::vector<Value> &children) {
    if (children.empty() || children.front().is_null || at<uint8_t>(&children.front().data) >= children.size() - 1)
        throw std::runtime_error("invalid C++ union tag");
    for (size_t i = 1; i < children.size(); ++i)
        if (i != size_t(at<uint8_t>(&children.front().data)) + 1 && !children[i].is_null)
            throw std::runtime_error("multiple active C++ union members");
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
    if (v.type.id() == variant_id) {
        require(s.size <= variant_json_limit);
        v = decode_variant(v.type, std::string(s.data ? s.data : "", s.size));
    } else if (v.type.id() == enum_id) {
        auto n = v.type.enum_size();
        std::string_view key(s.data ? s.data : "", s.size);
        for (uint32_t i = 0; i < n; ++i) {
            if (v.type.enum_label(i) != key) continue;
            v.data.lo = i;
            v.is_null = false;
            return;
        }
        throw std::runtime_error("unknown C++ enum label");
    } else if (v.type.id() == 54) {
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
    require(v.type.id() != sqlnull_id);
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
        if (type.id() != variant_id && (physical == 23 || physical == 24 || physical == 29)) {
            bool list = physical != 24;
            uint32_t count = type.child_count();
            if (list) require(ib_read_u32(&r, &count));
            if (physical == 29) require(count == type.array_size());
            require(count <= r.size - r.at);
            consume(sizeof(Value) * count + sizeof(Payload<std::vector<Value>>));
            std::vector<Value> children;
            children.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                // A map stores no validity tag for its synthetic entry.
                children.push_back(read(list ? type.child() : type.child(i), type.id() != map_id));
                if (type.id() == map_id) require(!children.back().children()[0].is_null);
            }
            if (type.id() == union_id) validate_union(children);
            v.set_children(std::move(children));
        } else if (physical == 200 || type.id() == 54 || type.id() == enum_id || type.id() == variant_id) {
            uint32_t length = 0;
            require(ib_read_u32(&r, &length) && length <= r.size - r.at);
            consume(sizeof(Payload<std::string>) + length);
            bytes(v, {reinterpret_cast<const char *>(r.data + r.at), length});
            r.at += length;
        } else {
            ib_wide data{};
            require(ib_read_u64(&r, &data.lo));
            if (type.id() == 28) require(data.lo <= UINT8_MAX); // Includes the hidden UNION tag.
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
    if (physical == 23 || physical == 24 || physical == 29 || physical == 200 || type.id() == 54 || type.id() == enum_id) {
        ib_string s = at<ib_string>(arg.data, row * sizeof(ib_string));
        if (type.id() != variant_id && (physical == 23 || physical == 24 || physical == 29)) {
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

Value make_table_value(const LogicalType &type, const ib_vector &arg, std::deque<std::string> &buffers) {
    if (!buffer_list(type)) return make_value(type, arg);
    require(arg.type >= IB_NESTED(0) && arg.valid && arg.valid[0] == 1 && arg.data);
    const auto &s = at<ib_string>(arg.data);
    require(s.data && s.size <= limit);
    Unpack parser{{reinterpret_cast<const uint8_t *>(s.data), s.size, 0}};
    uint32_t count = 0;
    require(ib_read_u32(&parser.r, &count) && count <= (s.size - parser.r.at) / 5);
    parser.consume(count * (3 * sizeof(Value) + sizeof(Payload<std::vector<Value>>) + sizeof(std::string)));
    auto entry = type.child();
    std::vector<Value> items;
    items.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t valid = 0;
        uint32_t length = 0;
        if (!ib_read_u8(&parser.r, &valid) || valid != 1)
            throw std::runtime_error("expected non-NULL C++ input buffers");
        require(ib_read_u32(&parser.r, &length) && length <= s.size - parser.r.at);
        parser.consume(length);
        auto &bytes = buffers.emplace_back(s.data + parser.r.at, length);
        parser.r.at += length;
        Value address{entry.child(0)}, size{entry.child(1)};
        address.is_null = size.is_null = false;
        address.data.lo = reinterpret_cast<uintptr_t>(bytes.data());
        size.data.lo = bytes.size();
        Value buffer{entry};
        buffer.set_children({address, size});
        items.push_back(std::move(buffer));
    }
    require(parser.r.at == s.size);
    Value out{type};
    out.set_children(std::move(items));
    return out;
}

Value make_value(const Module &m, const ib_vector &arg, uint64_t row) {
    return make_value(make_type(m, arg.type), arg, row);
}
}
