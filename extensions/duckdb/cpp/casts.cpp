#include "casts.hpp"
#include "custom_cast.hpp"
#include "aliases.hpp"
#include "connection.hpp"
#include "constants.hpp"
#include "vectors.hpp"
#include <charconv>
#include <cmath>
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
    {"time_ns", IB_TIME_NS}, {"timetz", IB_TIME_TZ}, {"time with time zone", IB_TIME_TZ},
    {"bit", IB_BIT}, {"bitstring", IB_BIT}, {"bignum", IB_BIGNUM},
    {"timestamp_s", IB_TIMESTAMP_S}, {"timestamp_ms", IB_TIMESTAMP_MS},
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

namespace {
using namespace cast_abi;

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

// Numeric literals already have the correct scale and precision. Nonfinite
// numbers and signed zero use plain text rather than SQL literal syntax.
std::string numeric_text(const Value &v) {
    if (v.type.id() == 22 || v.type.id() == 23) {
        double n = v.type.id() == 22 ? at<float>(&v.data) : at<double>(&v.data);
        if (std::isnan(n)) return "nan";
        if (std::isinf(n)) return n < 0 ? "-inf" : "inf";
        if (n == 0 && std::signbit(n)) return "-0.0";
    }
    return render_literal(v);
}

bool numeric_to_text(const void *source, void *output, uint64_t count, Parameters &) {
    auto target = copy_type(output);
    for (uint64_t i = 0; i < count; ++i) {
        auto v = vector_value(source, i);
        Value out{target};
        if (!v.is_null) out.set_bytes(numeric_text(v));
        set_vector_value(output, i, out);
    }
    return true;
}

// Package writers can request BIGINT positions from a narrower integer
// vector. Sign-extend at the source width, then check the full value before
// writing the destination lane. This also covers UHUGEINT above INT128_MAX.
using Wide = unsigned __int128;
struct Integer {
    Wide mask, sign;
};
Integer integer(uint8_t id) {
    unsigned bits;
    bool negative;
    if (id >= 11 && id <= 14) {
        bits = 8u << (id - 11);
        negative = true;
    } else if (id >= 28 && id <= 31) {
        bits = 8u << (id - 28);
        negative = false;
    } else if (id == 49 || id == 50) {
        bits = 128;
        negative = id == 50;
    } else return {};
    return {~Wide(0) >> (128 - bits), negative ? Wide(1) << (bits - 1) : 0};
}

bool convert_integer(Integer from, Integer to, ib_wide input, ib_wide &result) {
    Wide n = ((Wide(input.hi) << 64) | input.lo) & from.mask;
    bool negative = (n & from.sign) != 0;
    if (negative) n |= ~from.mask;
    if (negative ? -n > to.sign : n > (to.mask ^ to.sign)) return false;
    result = {uint64_t(n), uint64_t(n >> 64)};
    return true;
}

bool integer_cast(const void *source, void *output, uint64_t count, Parameters &params) {
    auto target = copy_type(output);
    auto from = integer(copy_type(source).id()), to = integer(target.id());
    bool ok = true;
    for (uint64_t row = 0; row < count; ++row) {
        auto input = vector_value(source, row);
        Value result{target};
        if (!input.is_null) {
            if (!convert_integer(from, to, input.data, result.data)) {
                constexpr auto message = "C++ integer cast out of range";
                if (!params.error) throw std::runtime_error(message);
                if (params.error->empty()) *params.error = message;
                ok = false;
            } else result.is_null = false;
        }
        set_vector_value(output, row, result);
    }
    return ok;
}

template<class Result> Result bind(void *, const LogicalType &source, const LogicalType &target) {
    Result result;
    // Declining lets the package select its standard NULL-only fallback.
    if (source.has_extension() || !source.alias().empty() || target.has_extension()) return result;
    if (target.alias().empty() && integer(source.id()).mask && integer(target.id()).mask) {
        result.function = integer_cast;
        return result;
    }
    if (target.id() == 25 && target.alias().empty()) {
        switch (source.id()) {
        case 10: case 11: case 12: case 13: case 14: // BOOLEAN and signed integers
        case 21: case 22: case 23: // DECIMAL, FLOAT, DOUBLE
        case 28: case 29: case 30: case 31: // unsigned integers
        case 49: case 50: // UHUGEINT, HUGEINT
            result.function = numeric_to_text;
            return result;
        }
    }
    if (source.id() != 25) return result;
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

bool cast_integer_value(const Value &input, const LogicalType &target, ib_wide &result) {
    if (input.is_null || input.type.has_extension() || target.has_extension() ||
        !input.type.alias().empty() || !target.alias().empty()) return false;
    auto from = integer(input.type.id()), to = integer(target.id());
    if (!from.mask || !to.mask) return false;
    if (!convert_integer(from, to, input.data, result))
        throw std::runtime_error("C++ integer cast out of range");
    return true;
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
