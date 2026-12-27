#include "constants.hpp"
#include "context.hpp"
#include "timestamp.h"
#include "variant.hpp"
#include <charconv>
#include <cmath>
#include <ctime>
#include <iterator>
#include <string_view>

namespace ibcpp {
Literals::Literals(const Module &module, const Function &fn, const ib_call &call) {
    auto n = fn.args.size();
    if (n > IB_MAX_WIDE_ARGS) throw std::runtime_error("too many C++ arguments");
    if (fn.desc.flags & IB_PARAMETERS) {
        // The call has already been reordered, and any catch-all STRUCT
        // split into named fields. Only constants have a retained value.
        values.resize(n);
        literal.resize(n);
        for (size_t i = 0; i < n; ++i) {
            if (!fn.defaults.at(i)) continue;
            literal[i] = true;
            values[i] = copy_value(fn.defaults[i]);
        }
        return;
    }
    const auto mask = call.other ? at<uint64_t>(call.other) : 0;
    if (!mask) return;
    if (!call.count || !call.args || call.argc != n || (n < 64 && (mask >> n)))
        throw std::runtime_error("invalid C++ scalar literal mask");
    if (n > 64) throw std::runtime_error("missing C++ parameter descriptor");
    values.resize(n);
    literal.resize(n);
    for (size_t i = 0; i < n; ++i) {
        literal[i] = (mask >> i) & 1;
        if (!literal[i]) continue;
        values[i] = make_value(argument_type(module, fn, i, call), call.args[i]);
    }
}

namespace {
template<class T> bool equal_number(T a, T b) {
    return a == b || (std::isnan(a) && std::isnan(b));
}

// Bind must preserve the argument, including the exact floating point bits.
// Shared payloads are immutable. A copy made by the extension can use a new
// payload, so also compare the contents when the pointers differ.
bool compare(const Value &a, const Value &b, bool exact) {
    if (!(a.type == b.type) || a.is_null != b.is_null) return false;
    if (a.is_null) return true;
    if (a.type.physical() == 200) return a.info == b.info || a.bytes() == b.bytes();
    if (a.type.physical() == 23 || a.type.physical() == 24 || a.type.physical() == 29) {
        if (a.info == b.info) return true;
        const auto &left = a.children(), &right = b.children();
        if (left.size() != right.size()) return false;
        for (size_t i = 0; i < left.size(); ++i)
            if (!compare(left[i], right[i], exact)) return false;
        return true;
    }
    // Only the active lane belongs to the value. A package can copy a
    // 32-bit integer without initializing the other 12 bytes of the union.
    auto physical = a.type.physical();
    if (!exact && physical == 11) return equal_number(at<float>(&a.data), at<float>(&b.data));
    if (!exact && physical == 12) return equal_number(at<double>(&a.data), at<double>(&b.data));
    size_t width;
    switch (physical) {
    case 1: case 2: case 3: width = 1; break;
    case 4: case 5: width = 2; break;
    case 6: case 7: case 11: width = 4; break;
    case 8: case 9: case 12: width = 8; break;
    case 21: case 203: case 204: width = 16; break;
    default: return false;
    }
    return std::memcmp(&a.data, &b.data, width) == 0;
}

std::string quote(const std::string &text, char delim = '\'') {
    std::string out(1, delim);
    for (char c : text) {
        if (c == delim) out += delim;
        out += c;
    }
    return out + delim;
}

}

bool parser_keyword(const std::string &lower) {
    // Both versions quote every keyword in a STRUCT type, including the
    // unreserved ones. Distinct spellings from the duckdb_keywords() oracle.
    constexpr std::string_view keywords =
        " abort absolute access action add admin after aggregate all also alter always analyse analyze and "
        "anti any approx array as asc asof assertion assignment asymmetric at attach attribute authorization "
        "backward before begin between bigint binary bit boolean both by cache call called cascade cascaded "
        "case cast catalog centuries century chain char character characteristics check checkpoint class close "
        "cluster coalesce collate collation column columns comment comments commit committed compression "
        "concurrently configuration conflict connect connection constraint constraints content continue "
        "conversion copy cost create cross csv cube current cursor cycle data database day days deallocate dec "
        "decade decades decimal declare default defaults deferrable deferred definer delete delimiter "
        "delimiters depends desc describe destroy detach dictionary disable discard disconnect distance "
        "distinct do document domain double drop each else enable encoding encrypted end enum error escape "
        "event exact except exclude excluding exclusive execute exists explain export export_state extension "
        "extensions external extract false family fetch filter first float following for force foreign forward "
        "freeze from full function functions generated glob global grant granted group grouping grouping_id "
        "groups handler having header hold hour hours identity if ignore ilike immediate immutable implicit "
        "import in include including increment index indexes inherit inherits initially inline inner inout "
        "input insensitive insert install instead int integer intersect interval into invoker is isnull "
        "isolation join json key label lambda language large last lateral leading leakproof left level like "
        "limit listen load local location lock locked logged macro map mapping match matched materialized "
        "maxvalue merge method microsecond microseconds millennia millennium millisecond milliseconds minute "
        "minutes minvalue mode month months move name names national natural nchar nearest new next no none "
        "not nothing notify notnull nowait null nullif nulls numeric object of off offset oids old on only "
        "operator option options or order ordinality others out outer over overlaps overlay overriding owned "
        "owner parallel parser partial partition partitioned passing password percent persistent pivot "
        "pivot_longer pivot_wider placing plans policy position positional pragma preceding precision prepare "
        "prepared preserve primary prior privileges procedural procedure program publication qualify quarter "
        "quarters quote range read real reassign recheck recursive ref references referencing refresh register "
        "reindex relative release rename repeatable replace replica reset resource resources respect restart "
        "restrict returning returns revoke right role rollback rollup row rows rule sample savepoint schema "
        "schemas scope scroll search second seconds secret secure security select semi sequence sequences "
        "serializable server session set setof sets share show similar similarity simple skip smallint "
        "snapshot some sorted source sql stable standalone start statement statistics stdin stdout storage "
        "stored strict strip struct subscription substring summarize symmetric sysid system table tables "
        "tablesample tablespace target temp template temporary text then ties time timestamp to trailing "
        "transaction transform treat trigger trim true truncate trusted try_cast tuple type types unbounded "
        "uncommitted unencrypted union unique unknown unlisten unlogged unpack unpivot until update use user "
        "using vacuum valid validate validator value values varchar variable variadic varying verbose version "
        "view views virtual volatile week weeks when where whitespace window with within without work wrapper "
        "write xml xmlattributes xmlconcat xmlelement xmlexists xmlforest xmlnamespaces xmlparse xmlpi xmlroot "
        "xmlserialize xmltable year years yes zone ";
    return keywords.find(" " + lower + " ") != std::string_view::npos;
}

namespace {
std::string identifier(const std::string &name) {
    std::string lower;
    for (char c : name) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != '_' && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9' && !lower.empty()))
            return quote(name, '"');
        lower += c;
    }
    return parser_keyword(lower) ? quote(name, '"') : name;
}

using Fields = std::vector<std::pair<std::string, LogicalType>>;
const Fields &fields(const LogicalType &type) { return at<Fields>(type.info, 56); }

std::string sql_type(const LogicalType &t) {
    if (!t.alias().empty()) return t.alias();
    switch (t.id()) {
    case type_id: return "TYPE";
    case sqlnull_id: return "\"NULL\"";
    case array_id: return sql_type(t.child()) + "[" + std::to_string(t.array_size()) + "]";
    case variant_id: return "VARIANT";
    case 10: return "BOOLEAN";
    case 11: return "TINYINT";
    case 12: return "SMALLINT";
    case 13: return "INTEGER";
    case 14: return "BIGINT";
    case 15: return "DATE";
    case 16: return "TIME";
    case 17: return "TIMESTAMP_S";
    case 18: return "TIMESTAMP_MS";
    case 19: return "TIMESTAMP";
    case 20: return "TIMESTAMP_NS";
    case 21: return "DECIMAL(" + std::to_string(at<uint8_t>(t.info, 56)) + "," +
                    std::to_string(at<uint8_t>(t.info, 57)) + ")";
    case 22: return "FLOAT";
    case 23: return "DOUBLE";
    case 25: return "VARCHAR";
    case 26: return "BLOB";
    case 27: return "INTERVAL";
    case 28: return "UTINYINT";
    case 29: return "USMALLINT";
    case 30: return "UINTEGER";
    case 31: return "UBIGINT";
    case 32: return "TIMESTAMP WITH TIME ZONE";
    case 33: return "TIMESTAMPTZ_NS";
    case timetz_id: return "TIME WITH TIME ZONE";
    case time_ns_id: return "TIME_NS";
    case bit_id: return "BIT";
    case bignum_id: return "BIGNUM";
    case 49: return "UHUGEINT";
    case 50: return "HUGEINT";
    case 54: return "UUID";
    case 60: return t.crs().empty() ? "GEOMETRY" : "GEOMETRY(" + quote(t.crs()) + ")";
    case 100: case union_id: {
        const size_t first = t.id() == union_id ? 1 : 0;
        std::string out = first ? "UNION(" : "STRUCT(";
        for (size_t i = first; i < fields(t).size(); ++i) {
            const auto &[name, child] = fields(t)[i];
            if (i != first) out += ", ";
            out += identifier(name) + " " + sql_type(child);
        }
        return out + ")";
    }
    case 101: return sql_type(t.child()) + "[]";
    case 102: return "MAP(" + sql_type(t.child().child(0)) + ", " + sql_type(t.child().child(1)) + ")";
    default: throw std::runtime_error("unsupported C++ literal type");
    }
}

std::string wide_number(const Value &v) {
    using Wide = unsigned __int128;
    Wide n = 0;
    unsigned scale = 0;
    if (v.type.id() == 21) {
        scale = at<uint8_t>(v.type.info, 57);
        if (v.type.physical() == 5) n = Wide(at<int16_t>(&v.data));
        if (v.type.physical() == 7) n = Wide(at<int32_t>(&v.data));
        if (v.type.physical() == 9) n = Wide(at<int64_t>(&v.data));
    }
    if (v.type.physical() == 203 || v.type.physical() == 204) n = (Wide(v.data.hi) << 64) | v.data.lo;
    bool negative = v.type.id() != 49 && (n >> 127);
    if (negative) n = -n;
    char buf[42];
    char *p = std::end(buf);
    unsigned digits = 0;
    do {
        if (scale && digits == scale) *--p = '.';
        *--p = char('0' + n % 10);
        n /= 10;
        ++digits;
    } while (n || digits <= scale);
    if (negative) *--p = '-';
    return {p, std::end(buf)};
}

template<class T> std::string floating(T n, bool literal) {
    constexpr bool single = sizeof(T) == sizeof(float);
    if (!literal) {
        if (std::isnan(n)) return "nan";
        if (std::isinf(n)) return n < 0 ? "-inf" : "inf";
        if (n == 0 && std::signbit(n)) return "-0.0";
    }
    if (std::isnan(n)) return single ? "'nan'::FLOAT" : "'nan'::DOUBLE";
    if (std::isinf(n)) {
        if (single) return n < 0 ? "'-inf'::FLOAT" : "'inf'::FLOAT";
        return n < 0 ? "-1e1000" : "1e1000";
    }
    if (n == 0 && std::signbit(n)) return single ? "'-0.0'::FLOAT" : "'-0.0'::DOUBLE";
    // Choose fixed notation for decimal exponents -4 through 15, without
    // rounding a FLOAT through a DOUBLE or depending on the process locale.
    char buf[40];
    auto result = std::to_chars(buf, std::end(buf), std::abs(n), std::chars_format::scientific);
    if (result.ec != std::errc{}) throw std::runtime_error("C++ floating literal conversion failed");
    std::string mantissa(buf, result.ptr), sign = n < 0 ? "-" : "";
    auto e = mantissa.find('e');
    int exponent = std::stoi(mantissa.substr(e + 1));
    if (exponent < -4 || exponent >= 16) return sign + mantissa;
    mantissa.resize(e);
    if (mantissa.size() > 1) mantissa.erase(1, 1);
    if (exponent < 0) return sign + "0." + std::string(-1 - exponent, '0') + mantissa;
    size_t point = exponent + 1;
    if (point < mantissa.size()) return sign + mantissa.insert(point, ".");
    return sign + mantissa.append(point - mantissa.size(), '0') + ".0";
}

std::string pad(uint64_t n, size_t width = 2) {
    auto text = std::to_string(n);
    if (text.size() < width) text.insert(0, width - text.size(), '0');
    return text;
}

std::string date(int64_t days) {
    std::time_t seconds = days * 86400;
    std::tm tm{};
    if (!gmtime_r(&seconds, &tm)) throw std::runtime_error("invalid C++ date literal");
    int year = tm.tm_year + 1900;
    return pad(year > 0 ? year : 1 - year, 4) + "-" + pad(tm.tm_mon + 1) + "-" + pad(tm.tm_mday) +
           (year > 0 ? "" : " (BC)");
}

std::string clock_text(uint64_t ticks, bool nanos = false) {
    uint64_t unit = nanos ? 1000000000 : 1000000;
    uint64_t seconds = ticks / unit;
    std::string text = pad(seconds / 3600) + ":" + pad(seconds / 60 % 60) + ":" + pad(seconds % 60);
    if (ticks % unit) {
        text += "." + pad(ticks % unit, nanos ? 9 : 6);
        while (text.back() == '0') text.pop_back();
    }
    return text;
}

std::string temporal(const Value &v) {
    auto id = v.type.id();
    if (id == 16 || id == time_ns_id) return clock_text(v.data.lo, id == time_ns_id);
    if (id == timetz_id) {
        const int zone = 57599 - int(v.data.lo & 0xffffff);
        if (std::abs(zone) > 57599 || (v.data.lo >> 24) > 86400000000ULL)
            throw std::runtime_error("invalid C++ TIME WITH TIME ZONE literal");
        const int distance = std::abs(zone);
        auto text = clock_text(v.data.lo >> 24) + (zone < 0 ? "-" : "+") + pad(distance / 3600);
        if (distance % 3600) text += ":" + pad(distance / 60 % 60);
        if (distance % 60) text += ":" + pad(distance % 60);
        return text;
    }
    int64_t ticks = id == 15 ? at<int32_t>(&v.data) : int64_t(v.data.lo);
    int64_t infinity = id == 15 ? INT32_MAX : INT64_MAX;
    if (ticks == infinity) return "infinity";
    if (ticks == -infinity) return "-infinity";
    if (id == 15) return date(ticks);
    if ((id == 17 || id == 18) && !ib_timestamp_micros(id == 17 ? IB_TIMESTAMP_S : IB_TIMESTAMP_MS, ticks, &ticks))
        throw std::runtime_error("C++ timestamp out of range");
    bool nanos = id == 20 || id == 33;
    int64_t unit = nanos ? 86400000000000LL : 86400000000LL;
    auto days = ticks / unit, time = ticks % unit;
    if (time < 0) { --days; time += unit; }
    return date(days) + " " + clock_text(time, nanos) + (id == 32 || id == 33 ? "+00" : "");
}

std::string interval(const Value &v) {
    std::string out;
    auto part = [&](int32_t n, const char *label) {
        if (!n) return;
        if (!out.empty()) out += " ";
        out += std::to_string(n) + " " + label;
        if (n != 1 && n != -1) out += "s";
    };
    int32_t months = int32_t(v.data.lo);
    part(months / 12, "year");
    part(months % 12, "month");
    part(int32_t(v.data.lo >> 32), "day");
    if (v.data.hi || out.empty()) {
        if (!out.empty()) out += " ";
        out += int64_t(v.data.hi) < 0 ? "-" + clock_text(-v.data.hi) : clock_text(v.data.hi);
    }
    return out;
}

std::string uuid(ib_wide data) {
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    data.hi ^= uint64_t{1} << 63;
    for (int i = 0; i < 32; ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) out += '-';
        auto word = i < 16 ? data.hi : data.lo;
        out += hex[(word >> (4 * (15 - i % 16))) & 15];
    }
    return out;
}

std::string blob(const std::string &bytes) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : bytes) {
        if (c >= 32 && c <= 126 && c != '"' && c != '\'' && c != '\\') out += c;
        else {
            out += "\\x";
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}
}

bool equal_literal(const Value &a, const Value &b) { return compare(a, b, false); }
bool same_literal(const Value &a, const Value &b) { return compare(a, b, true); }

std::string render_literal_type(const LogicalType &type) { return sql_type(type); }

std::string render_scalar(const Value &v) {
    if (v.is_null) return "NULL";
    switch (v.type.id()) {
    case 10: return at<uint8_t>(&v.data) ? "true" : "false";
    case 11: return std::to_string(at<int8_t>(&v.data));
    case 12: return std::to_string(at<int16_t>(&v.data));
    case 13: return std::to_string(at<int32_t>(&v.data));
    case 14: return std::to_string(at<int64_t>(&v.data));
    case 28: return std::to_string(at<uint8_t>(&v.data));
    case 29: return std::to_string(at<uint16_t>(&v.data));
    case 30: return std::to_string(at<uint32_t>(&v.data));
    case 31: return std::to_string(v.data.lo);
    case 21: case 49: case 50: return wide_number(v);
    case 22: return floating(at<float>(&v.data), false);
    case 23: return floating(at<double>(&v.data), false);
    case type_id: return type_name(v.bytes());
    case 25: return v.bytes();
    case 26: return blob(v.bytes());
    case 54: return uuid(v.data);
    case bit_id: return bit_text(v.bytes().data(), v.bytes().size());
    case timetz_id: case time_ns_id:
    case 15: case 16: case 17: case 18: case 19: case 20: case 32: case 33: return temporal(v);
    case 27: return interval(v);
    case union_id: {
        const auto &children = v.children();
        validate_union(children);
        return render_scalar(children.at(1 + at<uint8_t>(&children.front().data)));
    }
    case enum_id: {
        auto p = v.type.physical();
        auto index = p == 2 ? at<uint8_t>(&v.data) : p == 4 ? at<uint16_t>(&v.data) : at<uint32_t>(&v.data);
        return v.type.enum_label(index);
    }
    default: throw std::runtime_error("unsupported C++ scalar formatting");
    }
}

std::string render_literal(const Value &v, bool exact_decimals) {
    if (v.is_null) return v.type.id() == sqlnull_id ? "NULL" : "NULL::" + sql_type(v.type);
    switch (v.type.id()) {
    // A leading zero in DECIMAL(38,38) otherwise promotes the literal to DOUBLE.
    case 21: return exact_decimals ? quote(wide_number(v)) + "::" + sql_type(v.type) : render_scalar(v);
    case 22: return floating(at<float>(&v.data), true);
    case 23: return floating(at<double>(&v.data), true);
    case type_id: return quote(type_name(v.bytes())) + "::TYPE";
    case 25: return quote(v.bytes());
    case bignum_id: return quote(blob(v.bytes())) + "::BLOB::BIGNUM";
    case bit_id: case timetz_id: case time_ns_id:
    case 26: case 54: case 15: case 16: case 17: case 18: case 19: case 20: case 32: case 33: case 27:
        return quote(render_scalar(v)) + "::" + sql_type(v.type);
    // Both supported versions store normalized little-endian WKB. The
    // BLOB cast preserves every ordinate without a WKT formatting pass.
    case 60: return quote(blob(v.bytes())) + "::BLOB::" + sql_type(v.type);
    case enum_id: return quote(render_scalar(v));
    case variant_id: return quote(encode_variant(v)) + "::JSON::VARIANT";
    case union_id: {
        const auto &children = v.children();
        validate_union(children);
        size_t i = 1 + at<uint8_t>(&children.front().data);
        return "union_value(" + identifier(fields(v.type).at(i).first) + " := " +
               render_literal(children.at(i), exact_decimals) + ")::" + sql_type(v.type);
    }
    case 100: case 101: case 102: case array_id: {
        bool object = v.type.id() == 100, map = v.type.id() == 102;
        std::string text = object ? "{" : map ? "MAP {" : "[";
        const auto &children = v.children();
        for (size_t i = 0; i < children.size(); ++i) {
            if (i) text += ", ";
            const auto &child = children[i];
            if (object) text += quote(fields(v.type).at(i).first) + ": ";
            if (map) {
                const auto &pair = child.children();
                text += render_literal(pair.at(0), exact_decimals) + ": " + render_literal(pair.at(1), exact_decimals);
            } else text += render_literal(child, exact_decimals);
        }
        if (map) return text + "}::" + sql_type(v.type);
        if (v.type.id() == array_id) return text + "]::" + sql_type(v.type);
        return text + (object ? "}" : "]");
    }
    default: return render_scalar(v);
    }
}
}
