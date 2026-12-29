#include "types.hpp"
#include "aliases.hpp"
#include "casts.hpp"
#include "constants.hpp"
#include "crs.hpp"
#include "packed.h"
#include "timestamp.h"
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
    {IB_DATE,15,7}, {IB_TIME,16,9}, {IB_TIMESTAMP_S,17,9}, {IB_TIMESTAMP_MS,18,9},
    {IB_TIMESTAMP,19,9}, {IB_TIMESTAMP_NS,20,9},
    {IB_FLOAT,22,11}, {IB_DOUBLE,23,12}, {IB_VARCHAR,25,200}, {IB_BLOB,26,200},
    {IB_INTERVAL,27,21}, {IB_UTINYINT,28,2}, {IB_USMALLINT,29,4}, {IB_UINTEGER,30,6},
    {IB_UBIGINT,31,8}, {IB_TIMESTAMPTZ,32,9}, {IB_TIMESTAMPTZ_NS,33,9},
    {IB_TIME_TZ,timetz_id,9}, {IB_TIME_NS,time_ns_id,9}, {IB_BIT,bit_id,200}, {IB_BIGNUM,bignum_id,200},
    {IB_UHUGEINT,49,203}, {IB_HUGEINT,50,204}, {IB_UUID,54,204}
};
constexpr uint8_t decimal_id = 21, string_literal_id = 37, geometry_id = 60;
constexpr uint8_t struct_id = 100, list_id = 101, map_id = 102;
constexpr uint8_t decimal_info = 2, list_info = 4, struct_info = 5, any_info = 10, geo_info = 13;
constexpr uint8_t enum_info = 6, array_info = 9, template_info = 12;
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
    if (kind == template_info) return param<std::string>(this) == param<std::string>(other);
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

// ANY_PARAMS separates the overload cost from the type used for casting.
// Only the latter determines the vector layout. Never treat a constrained
// argument as an untyped catch-all when checking option schemas.
LogicalType parameter_target(const LogicalType &type) {
    if (type.id() != any_id) return type;
    if (type.physical() == 255 && type.alias().empty() && !type.has_extension()) {
        if (!type.info->kind) return type;
        if (type.info->kind == any_info) {
            const auto &p = param<AnyParameters>(type.info);
            if (p.target.info && p.score <= INT64_MAX &&
                (p.target.id() != any_id || (!p.target.info->kind && p.target.physical() == 255 &&
                    p.target.alias().empty() && !p.target.has_extension()))) return p.target;
        }
    }
    throw std::runtime_error("invalid C++ ANY parameter");
}

namespace {
bool bare(const LogicalType &type) {
    if (!type.alias().empty() || type.has_extension()) return false;
    if ((type.id() == struct_id || type.id() == tuple_id || type.id() == union_id) &&
        type.physical() == 24 && type.info->kind == struct_info)
        return type.child_count() == 0;
    if (type.info->kind) return false;
    switch (type.id()) {
    case list_id: case map_id: return type.physical() == 23;
    case struct_id: case union_id: case tuple_id: return type.physical() == 24;
    case decimal_id: return type.physical() == 255;
    case array_id: return type.physical() == 29;
    default: return false;
    }
}

bool variable_array(const LogicalType &type) {
    return type.id() == array_id && type.physical() == 29 &&
           (bare(type) || (type.info->kind == array_info && !param<ArrayParameters>(type.info).size));
}
}

bool is_any(const LogicalType &type) {
    return type.id() == any_id && parameter_target(type).id() == any_id;
}
// LAMBDA has a UINT8 placeholder in a DuckDB DataChunk, but no SQL
// value. Only the declaration and bound expression paths expose it.
LogicalType lambda_type() { return LogicalType(new TypeInfo(0, 106, 2)); }
bool is_lambda(const LogicalType &type) {
    return type.id() == 106 && type.physical() == 2 && !type.info->kind &&
           type.alias().empty() && !type.has_extension();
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
LogicalType unbound_decimal_type() { return LogicalType(new TypeInfo(0, decimal_id, 255)); }
LogicalType unknown_type() { return LogicalType(new TypeInfo(0, 2, 255)); }
LogicalType sqlnull_type() { return LogicalType(new TypeInfo(0, sqlnull_id, 7)); }
LogicalType type_type() { return LogicalType(new TypeInfo(0, type_id, 200)); }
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
    if (t->id == type_id && t->physical == 200 && t->kind == 0) return IB_VARCHAR;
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
            const bool tag = t->id == union_id && children.empty();
            if ((!tag && name.empty()) || name.size() > 4095 || name.find('\0') != std::string::npos ||
                !names.insert(type_key(name)).second)
                throw std::runtime_error("invalid C++ struct field name");
            children.emplace_back(name, decode(m, type, depth + 1, nodes));
        }
        return m.shape(t->id == union_id ? IB_UNION : IB_STRUCT, children);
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
    // A descriptor slot only. The alias tells the SQL binder that the
    // argument is reserved for a package call. No BLOB becomes a pointer.
    if (type.id() == 51 && type.physical() == 8 && type == pointer_type()) return IB_BLOB;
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
    if (s.kind == IB_UNION)
        return LogicalType(new Parameterized<Fields>(struct_info, union_id, 24, std::move(fields)));
    auto entry = structure(std::move(fields));
    if (s.kind == IB_STRUCT) return entry;
    return LogicalType(new Parameterized<LogicalType>(list_info, map_id, 23, entry));
}

size_t LogicalType::child_count() const {
    if (info->kind == struct_info) return param<Fields>(info).size();
    return info->kind == list_info || info->kind == array_info ? 1 : 0;
}

namespace {
const std::string &template_name(const LogicalType &type) {
    if (type.info->kind != template_info || type.physical() != 255 || type.has_extension() ||
        !type.alias().empty()) throw std::runtime_error("invalid C++ template parameter");
    const auto &name = param<std::string>(type.info);
    if (name.empty() || name.size() > 4095 || name.find('\0') != std::string::npos)
        throw std::runtime_error("invalid C++ template name");
    return name;
}

bool contains_any(const LogicalType &type, size_t depth, size_t &nodes, bool only_templates = false) {
    if (!type.info || depth > 64 || ++nodes > 8192) throw std::runtime_error("invalid C++ parameter type");
    if (type.id() == template_id) {
        template_name(type);
        return true;
    }
    if (type.id() == any_id) {
        auto target = parameter_target(type);
        return !only_templates || (target.id() != any_id && contains_any(target, depth + 1, nodes, true));
    }
    if (!only_templates && (bare(type) || variable_array(type))) return true;
    if (type.info->kind == list_info || type.info->kind == array_info)
        return contains_any(type.child(), depth + 1, nodes, only_templates);
    bool found = false;
    for (size_t i = 0; i < type.child_count(); ++i)
        found |= contains_any(type.child(i), depth + 1, nodes, only_templates);
    return found;
}

// Preserve declared aliases, fixed lengths and concrete siblings. Validate
// the resolved host storage graph before any physical lane can be read.
LogicalType specialize(const LogicalType &pattern, const LogicalType &actual) {
    if (pattern.id() == template_id) {
        template_name(pattern);
        return actual;
    }
    if (pattern.id() == any_id) {
        auto target = parameter_target(pattern);
        return target.id() == any_id ? actual : specialize(target, actual);
    }
    if (bare(pattern)) {
        if (pattern.id() != actual.id()) throw std::runtime_error("C++ parameter kind mismatch");
        return actual;
    }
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
        auto width = variable_array(pattern) ? actual.array_size() : pattern.array_size();
        if (actual.id() == array_id && actual.array_size() != width)
            throw std::runtime_error("C++ array length mismatch");
        ArrayParameters p{specialize(pattern.child(), actual.child()), width};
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

bool has_template(const LogicalType &type) {
    size_t nodes = 0;
    return contains_any(type, 0, nodes, true);
}

// One environment per call, shared across arguments including repeated
// slots. The host has already chosen the concrete lane widths. Reject
// inconsistent instantiations before invoking any package callback.
void bind_templates(TemplateTypes &types, const LogicalType &pattern, const LogicalType &actual) {
    if (!has_template(pattern)) return;
    if (pattern.id() == template_id) {
        const auto &name = template_name(pattern);
        if (has_any(actual)) throw std::runtime_error("unresolved C++ template argument " + name);
        auto [it, added] = types.emplace(name, actual);
        if (!added && !(it->second == actual))
            throw std::runtime_error("conflicting C++ template types for " + name);
        return;
    }
    if (pattern.id() == any_id) return bind_templates(types, parameter_target(pattern), actual);
    if (pattern.id() != actual.id() || pattern.child_count() != actual.child_count())
        throw std::runtime_error("C++ template argument shape mismatch");
    if (pattern.info->kind == list_info || pattern.info->kind == array_info)
        return bind_templates(types, pattern.child(), actual.child());
    for (size_t i = 0; i < pattern.child_count(); ++i)
        bind_templates(types, pattern.child(i), actual.child(i));
}

LogicalType apply_templates(const TemplateTypes &types, const LogicalType &type) {
    if (!has_template(type)) return type;
    if (type.id() == template_id) {
        const auto &name = template_name(type);
        auto it = types.find(name);
        if (it == types.end()) throw std::runtime_error("unbound C++ result template " + name);
        return it->second;
    }
    if (type.id() == any_id) return apply_templates(types, parameter_target(type));
    if (type.has_extension()) throw std::runtime_error("unsupported C++ extension type metadata");
    LogicalType result;
    if (type.info->kind == list_info)
        result = LogicalType(new Parameterized<LogicalType>(list_info, type.id(), 23, apply_templates(types, type.child())));
    else if (type.info->kind == array_info) {
        ArrayParameters p{apply_templates(types, type.child()), type.array_size()};
        result = LogicalType(new Parameterized<ArrayParameters>(array_info, array_id, 29, std::move(p)));
    } else {
        auto fields = param<Fields>(type.info);
        for (auto &field : fields) field.second = apply_templates(types, field.second);
        result = LogicalType(new Parameterized<Fields>(struct_info, type.id(), 24, std::move(fields)));
    }
    result.info->alias = type.alias();
    return result;
}

LogicalType bind_any(const LogicalType &declared, const LogicalType &concrete) {
    auto result = specialize(declared, concrete);
    Module schema;
    auto expected = make_type(schema, read_type(schema, &result));
    auto actual = make_type(schema, read_type(schema, &concrete));
    if (!(expected == actual)) throw std::runtime_error("C++ nested ANY argument type mismatch");
    return result;
}

uint64_t parameter_type(Module &m, const LogicalType &declared, bool table) {
    auto target = parameter_target(declared);
    if (target.id() == any_id && declared.info->kind == any_info) {
        auto score = param<AnyParameters>(declared.info).score;
        if (score > IB_ANY_COST_MAX) throw std::runtime_error("C++ ANY cost exceeds signature range");
        return score == 5 ? IB_ANY : IB_ANY_COST_BASE + score;
    }
    if (target.id() == string_literal_id && target.physical() == 255 && !target.info->kind &&
        target.alias().empty() && !target.has_extension()) return IB_STRING_LITERAL;
    if (variable_array(target) && !bare(target) && !has_any(target.child())) {
        // Retain the element type in overload selection, even when the
        // package takes arrays of any length.
        auto element = target.child();
        return alias_type(m, target, m.shape(IB_LIST, {{"", read_type(m, &element)}}));
    }
    if (has_any(target)) {
        switch (target.id()) {
        case list_id: case array_id: return IB_ANY_LIST;
        case map_id: return IB_ANY_MAP;
        case struct_id: return IB_ANY_STRUCT;
        case union_id: return IB_ANY_UNION;
        case tuple_id: throw std::runtime_error("C++ tuple input requires concrete fields");
        case decimal_id: return IB_ANY_DECIMAL;
        default: return IB_ANY;
        }
    }
    return table ? table_parameter_type(m, target) : read_type(m, &target);
}

LogicalType specialize_parameter(const Module &m, const LogicalType &declared, const ib_call &call, size_t i) {
    auto target = parameter_target(declared);
    if (target.id() == string_literal_id) {
        if (!call.args || i >= call.argc || call.args[i].type != IB_VARCHAR ||
            !(i < 64 ? call.other && ((at<uint64_t>(call.other) >> i) & 1) : argument_flags(call, i) & IB_LITERAL))
            throw std::runtime_error("expected a C++ string literal");
        return make_type(m, IB_VARCHAR);
    }
    if (!call.args || !has_any(target)) return target;
    if (i >= call.argc) throw std::runtime_error("missing C++ parameter");
    auto &arg = call.args[i];
    auto actual = make_type(m, arg.type);
    if (target.id() == any_id) return actual;
    if (variable_array(target)) {
        // The native ABI transports arrays as packed LISTs. The first
        // non-null value establishes the stride. Unpack checks every row
        // against it before the callback sees any contiguous child lanes.
        if (actual.id() != list_id || !arg.valid || !arg.data)
            throw std::runtime_error("expected a non-null LIST for C++ array resolution");
        for (size_t j = 0; j < call.count; ++j) {
            if (!arg.valid[j]) continue;
            auto s = at<ib_string>(arg.data, j * sizeof(ib_string));
            ib_reader reader{reinterpret_cast<const uint8_t *>(s.data), s.size, 0};
            uint32_t width;
            if (!s.data || !ib_read_u32(&reader, &width) || !width || width > 100000 || width > s.size - reader.at)
                throw std::runtime_error("invalid C++ array width");
            auto fixed = LogicalType(new Parameterized<ArrayParameters>(array_info, array_id, 29,
                                                                        {actual.child(), width}));
            return bind_any(target, fixed);
        }
        throw std::runtime_error("cannot determine C++ array size from NULL");
    }
    return bind_any(target, actual);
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

// TYPE values carry a serialized LogicalType, never a pointer. Expose a
// canonical SQL type name to the host, including in nested result schemas.
// Field ids are little-endian uint16. Lengths are unsigned LEB128.
struct TypeReader {
    ib_reader in;
    unsigned nodes = 0;

    uint8_t byte() {
        uint8_t n = 0;
        require(ib_read_u8(&in, &n));
        return n;
    }
    uint16_t field() {
        auto lo = byte();
        return lo | uint16_t(byte()) << 8;
    }
    uint32_t length() {
        uint32_t n = 0;
        for (unsigned i = 0; i <= 28; i += 7) {
            auto b = byte();
            if (i == 28) require(b < 16);
            n |= uint32_t(b & 127) << i;
            if (!(b & 128)) return n;
        }
        throw std::runtime_error("invalid C++ TYPE length");
    }
    std::string text() {
        auto n = length();
        require(n <= 4095 && n <= in.size - in.at);
        std::string result(reinterpret_cast<const char *>(in.data + in.at), n);
        in.at += n;
        require(result.find('\0') == std::string::npos);
        return result;
    }
    LogicalType read(unsigned depth = 0) {
        require(depth <= 64 && ++nodes <= 8192 && field() == 100);
        auto id = byte();
        auto next = field();
        if (next == UINT16_MAX) {
            if (id == sqlnull_id) return sqlnull_type();
            if (id == type_id) return type_type();
            if (id == geometry_id) return geometry("");
            for (auto &leaf : leaves)
                if (leaf.id == id) return make_type(Module{}, leaf.ib);
            throw std::runtime_error("unsupported C++ TYPE leaf");
        }
        require(next == 101 && byte() == 1 && field() == 100);
        auto kind = byte();
        std::string alias;
        next = field();
        if (next == 101) {
            alias = text();
            next = field();
        }
        LogicalType t;
        if (kind == 1) {
            for (auto &leaf : leaves)
                if (leaf.id == id) t = make_type(Module{}, leaf.ib);
            require(t.id() && next == UINT16_MAX);
        } else {
            require(next == 200);
            if (kind == decimal_info && id == decimal_id) {
                auto width = byte();
                next = field();
                auto scale = next == 201 ? byte() : 0;
                if (next == 201) next = field();
                require(next == UINT16_MAX);
                t = make_type(Module{}, IB_DECIMAL(width, scale));
            } else if (kind == list_info && (id == list_id || id == map_id)) {
                auto child = read(depth + 1);
                require(field() == UINT16_MAX && (id != map_id || (child.id() == struct_id && child.child_count() == 2)));
                t = LogicalType(new Parameterized<LogicalType>(kind, id, 23, std::move(child)));
            } else if (kind == array_info && id == array_id) {
                auto child = read(depth + 1);
                require(field() == 201);
                auto width = length();
                require(width && width <= 100000 && field() == UINT16_MAX);
                t = LogicalType(new Parameterized<ArrayParameters>(kind, id, 29, {std::move(child), width}));
            } else if (kind == struct_info && (id == struct_id || id == variant_id || id == union_id)) {
                auto n = length();
                require(n && n <= 4096);
                Fields fields;
                for (uint32_t i = 0; i < n; ++i) {
                    require(field() == 0);
                    auto name = text();
                    require(field() == 1);
                    fields.emplace_back(std::move(name), read(depth + 1));
                    require(field() == UINT16_MAX);
                }
                require(field() == UINT16_MAX);
                t = LogicalType(new Parameterized<Fields>(kind, id, 24, std::move(fields)));
            } else throw std::runtime_error("unsupported C++ TYPE parameters");
        }
        require(field() == UINT16_MAX);
        if (!alias.empty()) t.set_alias(std::move(alias));
        return t;
    }
};

void serialize_type(std::string &out, const LogicalType &t) {
    auto field = [&](uint16_t id) {
        out += char(id);
        out += char(id >> 8);
    };
    field(100);
    out += char(t.id());
    if (t.info->kind) {
        field(101);
        out += char(1);
        field(100);
        out += char(t.info->kind);
        if (t.alias() == "JSON") {
            field(101);
            out += char(4);
            out += "JSON";
        } else if (t.info->kind == list_info) {
            field(200);
            serialize_type(out, t.child());
        } else if (t.info->kind == decimal_info) {
            auto d = param<Decimal>(t.info);
            field(200);
            out += char(d.width);
            if (d.scale) {
                field(201);
                out += char(d.scale);
            }
        } else throw std::runtime_error("unsupported C++ TYPE argument");
        field(UINT16_MAX);
    }
    field(UINT16_MAX);
}
}

std::string bit_text(const char *bytes, size_t size) {
    if (!bytes || size < 2 || size > 12500001) throw std::runtime_error("invalid C++ BIT length");
    const auto *data = reinterpret_cast<const uint8_t *>(bytes);
    const auto pad = data[0];
    if (pad > 7 || (data[1] >> (8 - pad)) != (1 << pad) - 1)
        throw std::runtime_error("invalid C++ BIT padding");
    std::string result((size - 1) * 8 - pad, '0');
    for (size_t j = pad; j < result.size() + pad; ++j)
        if (data[1 + j / 8] & (128 >> (j % 8))) result[j - pad] = '1';
    return result;
}

std::string type_name(const std::string &encoded) {
    TypeReader reader{{reinterpret_cast<const uint8_t *>(encoded.data()), encoded.size(), 0}};
    auto type = reader.read();
    require(reader.in.at == reader.in.size);
    Module schema;
    read_type(schema, &type);
    return render_literal_type(type);
}

namespace {
void bytes(Value &v, ib_string s) {
    require(s.size <= limit && (s.size == 0 || s.data));
    if (v.type.id() == type_id) {
        require(s.size && s.size <= 4095);
        std::string encoded;
        serialize_type(encoded, parse_type(std::string(s.data, s.size), nullptr));
        v.set_bytes(std::move(encoded));
    } else if (v.type.id() == bit_id) {
        require(s.size && s.size <= 100000000);
        const size_t pad = (8 - s.size % 8) % 8;
        std::string bits(1 + (pad + s.size) / 8, 0);
        bits[0] = char(pad);
        bits[1] = char(0xffu << (8 - pad));
        for (size_t i = 0; i < s.size; ++i) {
            require(s.data[i] == '0' || s.data[i] == '1');
            if (s.data[i] == '1') bits[1 + (i + pad) / 8] |= char(128 >> ((i + pad) % 8));
        }
        v.set_bytes(std::move(bits));
    } else if (v.type.id() == bignum_id) {
        require(s.size >= 4);
        const auto *b = reinterpret_cast<const uint8_t *>(s.data);
        const unsigned mask = b[0] < 128 ? 255 : 0;
        const unsigned n = (((b[0] ^ mask) & 127) << 16) | ((b[1] ^ mask) << 8) | (b[2] ^ mask);
        require(n == s.size - 3 && (b[3] != mask || (!mask && n == 1)));
        v.set_bytes(std::string(s.data, s.size));
    } else if (v.type.id() == variant_id) {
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
    // A packed keyword STRUCT must never contain address lanes.
    require(v.type.id() != 51);
    require(v.type.id() != sqlnull_id);
    if (v.type.id() == time_ns_id) require(data.lo <= 86400000000000ULL);
    if (v.type.id() == timetz_id) {
        const auto zone = data.lo % 131072;
        const auto us = int64_t(data.lo / 131072) - 100000000000LL + (57599 - int64_t(zone)) * 1000000;
        require(zone <= 115198 && us >= 0 && us <= 86400000000LL);
        v.data.lo = (uint64_t(us) << 24) | zone;
    } else if (v.type.id() == 17 || v.type.id() == 18) {
        auto tag = v.type.id() == 17 ? IB_TIMESTAMP_S : IB_TIMESTAMP_MS;
        v.data.lo = ib_timestamp_ticks(tag, int64_t(data.lo));
    } else if (v.type.physical() == 11) {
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
    if (type.id() == 51) throw std::runtime_error("POINTER requires an extension-owned table argument");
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
