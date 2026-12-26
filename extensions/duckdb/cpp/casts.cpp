#include "casts.hpp"
#include "aliases.hpp"
#include "connection.hpp"
#include "vectors.hpp"
#include <charconv>
#include <string_view>
#include <type_traits>

namespace ibcpp {
namespace {
struct TypeName {
    const char *name;
    uint64_t tag;
};
// The first spelling of a tag is the one used in Iceblood SQL.
constexpr TypeName types[] = {
    {"boolean", IB_BOOL}, {"tinyint", IB_TINYINT}, {"smallint", IB_SMALLINT}, {"integer", IB_INTEGER},
    {"bigint", IB_BIGINT}, {"hugeint", IB_HUGEINT}, {"utinyint", IB_UTINYINT}, {"usmallint", IB_USMALLINT},
    {"uinteger", IB_UINTEGER}, {"ubigint", IB_UBIGINT}, {"uhugeint", IB_UHUGEINT}, {"float", IB_FLOAT},
    {"double", IB_DOUBLE}, {"varchar", IB_VARCHAR}, {"blob", IB_BLOB}, {"uuid", IB_UUID},
    {"date", IB_DATE}, {"time", IB_TIME}, {"timestamp", IB_TIMESTAMP}, {"timestamp_ns", IB_TIMESTAMP_NS},
    {"timestamptz", IB_TIMESTAMPTZ}, {"timestamptz_ns", IB_TIMESTAMPTZ_NS}, {"interval", IB_INTERVAL},
    {"json", IB_JSON}, {"bool", IB_BOOL}, {"int", IB_INTEGER}, {"signed", IB_INTEGER}, {"int1", IB_TINYINT},
    {"int2", IB_SMALLINT}, {"int4", IB_INTEGER}, {"int8", IB_BIGINT}, {"long", IB_BIGINT},
    {"real", IB_FLOAT}, {"float4", IB_FLOAT}, {"float8", IB_DOUBLE}, {"double precision", IB_DOUBLE},
    {"string", IB_VARCHAR}, {"text", IB_VARCHAR}, {"char", IB_VARCHAR}, {"bytea", IB_BLOB},
    {"datetime", IB_TIMESTAMP}, {"timestamp with time zone", IB_TIMESTAMPTZ},
    {"timestamp without time zone", IB_TIMESTAMP}, {"time without time zone", IB_TIME}
};

std::string_view trim(std::string_view text) {
    constexpr auto spaces = " \t\r\n\f\v";
    auto first = text.find_first_not_of(spaces);
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(spaces) - first + 1);
}

uint64_t number(std::string_view text) {
    text = trim(text);
    if (text.empty()) throw std::runtime_error("missing C++ type modifier");
    unsigned n;
    auto result = std::from_chars(text.data(), text.data() + text.size(), n);
    if (result.ec != std::errc() || result.ptr != text.data() + text.size())
        throw std::runtime_error("invalid C++ type modifier");
    return n;
}

uint64_t parse_tag(Module &m, std::string_view text, size_t depth) {
    if (depth > 32) throw std::runtime_error("C++ type nesting exceeds 32 levels");
    text = trim(text);
    if (text.size() > 2 && text.substr(text.size() - 2) == "[]")
        return m.shape(IB_LIST, {{"", parse_tag(m, text.substr(0, text.size() - 2), depth + 1)}});
    for (auto &type : types)
        if (text == type.name) return type.tag;
    auto open = text.find('(');
    auto name = trim(text.substr(0, open));
    if (name == "decimal" || name == "numeric") {
        if (open == text.npos) return IB_DECIMAL(18, 3);
        if (text.back() == ')') {
            auto args = text.substr(open + 1, text.size() - open - 2);
            auto comma = args.find(',');
            auto width = number(args.substr(0, comma));
            auto scale = comma == args.npos ? 0 : number(args.substr(comma + 1));
            if (auto tag = IB_DECIMAL(width, scale)) return tag;
        }
    }
    throw std::runtime_error("unsupported C++ logical type name");
}

std::string sql_name(const Module &m, uint64_t tag) {
    if (tag >= IB_NESTED(0)) {
        auto &shape = m.shapes.at(tag - IB_NESTED(0));
        if (shape.kind == IB_LIST) return sql_name(m, shape.fields[0].type) + "[]";
    } else if (tag >> 16 == 1) {
        return "decimal(" + std::to_string((tag >> 8) & 255) + "," + std::to_string(tag & 255) + ")";
    } else {
        for (auto &type : types)
            if (tag == type.tag) return type.name;
    }
    throw std::runtime_error("unsupported C++ cast target");
}

struct Parameters {
    void *data;
    bool strict;
    std::string *error;
    void *source, *target, *local;
    uint64_t location;
    bool nullify_parent;
};
static_assert(sizeof(Parameters) == 64 && offsetof(Parameters, error) == 16);

using Cast = bool (*)(const void *, void *, uint64_t, Parameters &);
struct Bound {
    Cast function = nullptr;
    void *init = nullptr;
    std::unique_ptr<void, Destroy> data;
    void *statistics = nullptr;
};
struct Current : Bound {
    uint8_t stability = 0;
};
static_assert(sizeof(Bound) == 32 && sizeof(Current) == 40);

// The package supplies the destination vector. Use its buffer's SetValue
// even for lists, so its child vectors grow with their own allocator.
Value result_value(const Query &q, uint64_t row, const LogicalType &target) {
    auto value = q.value(0, row);
    if (value.is_null) return Value{target};
    if (target.id() == 34) {
        // TIME_TZ has no native column tag. Iceblood exports the local
        // clock and UTC offset separately. The ABI stores the offset in
        // reverse order in the low 24 bits.
        auto zone = q.value(1, row);
        auto seconds = int64_t(zone.data.lo);
        if (value.type.id() != 16 || zone.is_null || zone.type.id() != 14 ||
            value.data.lo > 86400000000ULL || seconds < -57599 || seconds > 57599)
            throw std::runtime_error("invalid C++ TIME_TZ result");
        return Value{target, false, {(value.data.lo << 24) | uint64_t(57599 - seconds), 0}};
    }
    if (!(value.type == target)) throw std::runtime_error("C++ cast result type mismatch");
    return value;
}

bool convert(const void *source, void *output, uint64_t count, Parameters &params) {
    auto target = copy_type(output);
    if (params.strict) throw std::runtime_error("strict C++ casts are unsupported");
    bool list = target.id() == 101, zoned_time = target.id() == 34;
    Module m;
    auto name = zoned_time ? "timetz" : sql_name(m, read_type(m, &target));
    // Use the host parser, including its session time zone and nested
    // value grammar. Only closed-set type names enter the query. Hex
    // encoding preserves arbitrary text, including quotes and NULs.
    std::string prefix = "select try_cast(v as " + name + ")";
    if (list) {
        // TRY_CAST preserves valid siblings when a list element fails.
        // The cast callback also reports whether every element succeeded.
        prefix += ", try(cast(v as " + name + ")) is not null";
    } else if (zoned_time) {
        prefix = "select cast(try_cast(v as timetz) as time), date_part('timezone',try_cast(v as timetz))::bigint";
    }
    prefix += " from (values ";
    constexpr char suffix[] = ") as input(i,v) order by i";
    constexpr char digits[] = "0123456789abcdef";
    constexpr size_t limit = 1 << 20;
    bool ok = true;
    uint64_t row = 0;
    while (row < count) {
        std::string sql = prefix;
        std::vector<uint64_t> rows;
        while (row < count && rows.size() < 2048) {
            auto value = vector_value(source, row);
            if (value.is_null) {
                set_vector_value(output, row++, Value{target});
                continue;
            }
            auto &s = value.bytes();
            if (s.size() > limit / 2 || sql.size() + 64 + sizeof(suffix) + 2 * s.size() > limit) {
                if (rows.empty()) throw std::runtime_error("C++ cast value exceeds host SQL limit");
                break;
            }
            if (!rows.empty()) sql += ',';
            sql += "(" + std::to_string(rows.size()) + ",decode(unhex('";
            for (unsigned char c : s) {
                sql += digits[c >> 4];
                sql += digits[c & 15];
            }
            sql += "')))";
            rows.push_back(row++);
        }
        if (rows.empty()) continue;
        Query q(sql + suffix, true);
        if (q.count() != rows.size() || q.types.size() != (list || zoned_time ? 2 : 1))
            throw std::runtime_error("invalid C++ cast response");
        for (uint64_t j = 0; j < rows.size(); ++j) {
            auto result = result_value(q, j, target);
            if (result.is_null || (list && !q.value(1, j).data.lo)) {
                auto message = "cannot cast VARCHAR to " + name;
                if (!params.error) throw std::runtime_error(message);
                if (params.error->empty()) *params.error = message;
                if (params.nullify_parent) result = Value{target};
                ok = false;
            }
            set_vector_value(output, rows[j], result);
        }
    }
    return ok;
}

template<class Result> Result bind(void *, const LogicalType &source, const LogicalType &target) {
    Result result;
    // Declining lets the package select its standard NULL-only fallback.
    if (source.id() != 25 || source.has_extension() || !source.alias().empty() || target.has_extension()) return result;
    auto child = target;
    for (size_t depth = 0; child.id() == 101; ++depth) {
        if (depth >= 32 || !child.alias().empty() || child.has_extension()) return result;
        child = child.child();
    }
    if (child.has_extension() || !child.alias().empty() || child.child_count()) return result;
    if (child.id() == 34) {
        if (target.id() != 34) return result;
    } else {
        Module m;
        try {
            sql_name(m, read_type(m, &child));
        } catch (const std::runtime_error &) {
            return result;
        }
    }
    result.function = convert;
    if constexpr (std::is_same_v<Result, Current>) {
        if (child.id() == 32 || child.id() == 33 || child.id() == 34) result.stability = 2;
    }
    return result;
}
}

LogicalType parse_type(const std::string &text, void *) {
    if (text.empty() || text.size() > 4095) throw std::runtime_error("invalid C++ type name");
    auto name = type_key(text);
    Module m;
    auto tag = parse_tag(m, name, 0);
    return make_type(m, tag);
}

CastBinder default_cast_binder(bool patch) {
    if (patch) return reinterpret_cast<CastBinder>(bind<Current>);
    return reinterpret_cast<CastBinder>(bind<Bound>);
}
}
