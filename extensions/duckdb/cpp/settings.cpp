#include "settings.hpp"
#include "aliases.hpp"
#include "config_services.hpp"
#include "constants.hpp"
#include "connection.hpp"
#include "context.hpp"
#include "options.hpp"
#include "wire.hpp"
#include <algorithm>
#include <charconv>
#include <string_view>

namespace ibcpp {
// Each worker serves a single session. Query and bind contexts are short
// lived. A package's own Connection gets a separate set of local overrides.
struct SessionSettings {
    using Slots = std::vector<std::pair<bool, Value>>;
    Slots slots;
};

namespace {
SessionSettings::Slots &local_slots(Module &m, void *client) {
    return at<SessionSettings::Slots>(client, m.version == "v2.0.0" ? 344 : 368);
}

void check_size(uint64_t size) {
    if (size > (8u << 20)) throw std::runtime_error("extension setting exceeds 8 MiB");
}

// The host decodes the reply as UTF-8. Check callback-produced bytes
// before publishing the setting, including text nested in lists and maps.
void check_text(std::string_view text) {
    check_size(text.size());
    auto p = reinterpret_cast<const unsigned char *>(text.data());
    auto end = p + text.size();
    while (p != end) {
        auto first = *p++;
        if (first < 0x80) continue;
        int extra = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (first < 0xc2 || first > 0xf4 || end - p < extra ||
            (first == 0xe0 && *p < 0xa0) || (first == 0xed && *p >= 0xa0) ||
            (first == 0xf0 && *p < 0x90) || (first == 0xf4 && *p >= 0x90))
            throw std::runtime_error("invalid extension setting UTF-8");
        while (extra--)
            if ((*p++ & 0xc0) != 0x80) throw std::runtime_error("invalid extension setting UTF-8");
    }
}

[[noreturn]] void invalid_value() {
    throw std::runtime_error("invalid value for extension setting");
}

// Use the host's cast grammar. Only a fixed type name and hex
// digits enter the query, including when text contains quotes or NULs.
Value host_cast(const LogicalType &type, std::string_view text, const char *target) {
    constexpr char digits[] = "0123456789abcdef";
    if (text.size() > (1 << 19) - 64) throw std::runtime_error("extension setting exceeds host SQL limit");
    std::string sql = "select cast(decode(unhex('";
    for (unsigned char c : text) {
        sql += digits[c >> 4];
        sql += digits[c & 15];
    }
    sql += "')) as ";
    sql += target;
    sql += ')';
    Query query(sql, true);
    if (query.count() != 1 || query.types.size() != 1 || !(query.types.front() == type))
        throw std::runtime_error("invalid extension setting cast result");
    return query.value(0, 0);
}

template<class T> void number(Value &value, std::string_view text, const char *target) {
    constexpr auto whitespace = " \t\n\r\f\v";
    auto start = text.find_first_not_of(whitespace);
    if (start == text.npos) invalid_value();
    text = text.substr(start, text.find_last_not_of(whitespace) - start + 1);
    if (text.front() == '+') {
        text.remove_prefix(1);
        if (text.empty() || text.front() == '-') invalid_value();
    }
    T n;
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, n);
    if (result.ec != std::errc() || result.ptr != end) {
        // The SQL cast also accepts decimal fractions, exponent notation
        // and digit separators for integers. Never narrow out-of-range input.
        if (!ipc::has_query_host()) invalid_value();
        value = host_cast(value.type, text, target);
        return;
    }
    std::memcpy(&value.data, &n, sizeof(n));
}

Value convert(const LogicalType &type, const ib_vector &arg) {
    Value value{type};
    if (!*arg.valid) return value;
    auto &input = at<ib_string>(arg.data);
    check_size(input.size);
    if (input.size && !input.data) invalid_value();
    std::string_view text(input.data ? input.data : "", input.size);
    value.is_null = false;
    switch (type.id()) {
    case 10: {
        auto token = type_key(std::string(text));
        if (token == "true" || token == "t" || token == "yes" || token == "y" || token == "1") value.data.lo = 1;
        else if (token != "false" && token != "f" && token != "no" && token != "n" && token != "0") invalid_value();
        break;
    }
    case 11: number<int8_t>(value, text, "tinyint"); break;
    case 12: number<int16_t>(value, text, "smallint"); break;
    case 13: number<int32_t>(value, text, "integer"); break;
    case 14: number<int64_t>(value, text, "bigint"); break;
    case 22: number<float>(value, text, "float"); break;
    case 23: number<double>(value, text, "double"); break;
    case 25: value.set_bytes(std::string(text)); break;
    case enum_id:
        // The wire carries the label. Decode through the package dictionary
        // before its setter sees the value, including the dictionary width.
        return make_value(type, arg);
    case 28: number<uint8_t>(value, text, "utinyint"); break;
    case 29: number<uint16_t>(value, text, "usmallint"); break;
    case 30: number<uint32_t>(value, text, "uinteger"); break;
    case 31: number<uint64_t>(value, text, "ubigint"); break;
    default:
        // Only built-in leaf names and LIST/MAP delimiters can enter the
        // generated cast. Never interpolate an extension-supplied alias.
        if (!supported_option(type)) invalid_value();
        return host_cast(type, text, render_literal_type(type).c_str());
    }
    return value;
}

uint64_t setting_type(Module &m, const LogicalType &type) {
    if (type.info && (type.id() == enum_id || supported_option(type))) return read_type(m, &type);
    throw std::runtime_error("unsupported extension setting type");
}

template<class T> std::string floating(T n) {
    char buf[64];
    auto result = std::to_chars(buf, std::end(buf), n);
    if (result.ec != std::errc()) invalid_value();
    return {buf, result.ptr};
}

std::string format(const Value &value);

void append_text(std::string &out, const Value &v) {
    if (v.is_null) {
        out += "NULL";
        return;
    }
    if (v.type.id() != 25) {
        if (!option_leaf(v.type, false)) invalid_value();
        out += format(v);
        return;
    }
    const auto &text = v.bytes();
    check_size(out.size() + text.size());
    constexpr auto blanks = " \t\n\r\f\v";
    if (!text.empty() && text.find_first_of("[]{}()=,:\"'\\") == text.npos &&
        text.find_first_not_of(blanks) == 0 && text.find_last_not_of(blanks) == text.size() - 1 &&
        (text.size() != 4 || type_key(text) != "null")) {
        out += text;
        return;
    }
    out += '\'';
    for (char c : text) {
        check_size(out.size() + 1);
        if (c == '\'' || c == '\\') out += '\\';
        out += c;
    }
    out += '\'';
}

std::string nested_text(const Value &v) {
    bool map = v.type.id() == 102;
    std::string text = map ? "{" : "[";
    for (const auto &entry : v.children()) {
        check_size(text.size());
        if (text.size() > 1) text += ", ";
        if (map) {
            const auto &pair = entry.children();
            append_text(text, pair.at(0));
            text += '=';
            append_text(text, pair.at(1));
        } else append_text(text, entry);
    }
    return text + (map ? "}" : "]");
}

std::string format(const Value &value) {
    if (value.is_null) return {};
    switch (value.type.id()) {
    case 22: return floating(at<float>(&value.data));
    case 23: return floating(at<double>(&value.data));
    case 25: check_size(value.bytes().size()); return value.bytes();
    case 101: case 102: return nested_text(value);
    default: return render_scalar(value);
    }
}

using Reply = std::unique_ptr<std::string>;

Reply encode(Function &fn, const Option &option, const Value &value, bool defined, bool local) {
    // An option can register a default of a different type from the
    // input type, e.g. INTEGER 1 for a BOOLEAN option. Preserve both.
    auto tag = defined ? fn.desc.flags >> 16 : 0;
    if (!value.is_null && !(value.type == option.type)) tag = setting_type(*fn.module, value.type);
    if (tag >= IB_NESTED(0)) tag = IB_LIST;
    auto text = format(value);
    check_text(text);
    auto result = std::make_unique<std::string>(std::initializer_list<char>{
        char(tag), char(!value.is_null), char(local)});
    result->append(text);
    return result;
}

void reply(ib_call *call, Reply result) {
    *call->out->valid = 1;
    at<ib_string>(call->out->data) = {result->data(), result->size()};
    call->owner = result.release();
    call->release = [](void *p) { delete static_cast<std::string *>(p); };
}

int32_t invoke(ib_call *call) {
    return guarded(call, [&] {
        auto &fn = at<Function>(call->user);
        auto &m = *fn.module;
        auto &option = at<Option>(fn.definition.get());
        if (call->count != 1 || call->argc != 2 || !call->args || !call->out ||
            call->args[0].type != IB_BIGINT || call->args[1].type != IB_VARCHAR ||
            !*call->args[0].valid || call->out->type != IB_VARCHAR)
            throw std::runtime_error("invalid extension setting call");
        auto op = at<uint64_t>(call->args[0].data);
        if (op == 12 && !*call->args[1].valid) {
            // The default duckdb_settings() view excludes both categories.
            // They are still accessible by name for SET and current_setting.
            if (option.debug || option.deprecated) {
                *call->out->valid = 0;
                return;
            }
            check_text(option.description);
            return reply(call, std::make_unique<std::string>(option.description));
        }
        auto action = op & ~uint64_t(3);
        auto scope = op & 3;
        if ((op && ((action != 4 && action != 8) || scope == 3)) || (action != 4 && *call->args[1].valid))
            throw std::runtime_error("invalid extension setting operation");
        auto &slots = m.session_settings->slots;
        auto index = *option.index;
        const bool local = index < slots.size() && slots[index].first;
        auto global = [&] {
            // A NULL default is unbound even when its Value has a type.
            // An explicit SET NULL has a slot and a concrete type.
            Value current;
            bool defined = lookup_setting(m, fn.name, current) != 3;
            return encode(fn, option, current, defined, false);
        };
        if (!action) return reply(call, local ? encode(fn, option, slots[index].second, true, true) : global());

        auto value = convert(option.type, call->args[1]);
        auto before = private_query_attempts();
        Context context(m);
        auto &client = local_slots(m, context.client());
        Reply result;
        // Callbacks can expand text or reject a change. Encode both the new
        // slot and the effective value (if shadowed) before committing.
        auto prepare = [&](uint8_t resolved, const Value *target) {
            if (private_query_attempts() != before)
                throw std::runtime_error("private DuckDB query execution is unsupported");
            const bool session = resolved == 2;
            if (target) result = encode(fn, option, *target, true, session);
            else if (session) result = global();
            else result = encode(fn, option, option.value, !option.value.is_null, false);
            if (!session && local) result = encode(fn, option, slots[index].second, true, true);
            slots.reserve(std::max(client.size(), index + 1));
        };
        // Preserve AUTOMATIC for the callback. DuckDB's explicit SESSION
        // and GLOBAL scope values are 2 and 3 respectively.
        set_option(m, context.client(), option, scope ? scope + 1 : 0, action == 4 ? &value : nullptr, prepare);
        slots = client;
        reply(call, std::move(result));
    });
}
}

Value literal_value(const LogicalType &type, const std::string &text) {
    ib_string input{text.data(), text.size()};
    uint8_t valid = 1;
    return convert(type, {IB_VARCHAR, &input, &valid});
}

void apply_session_settings(Module &m, void *client) {
    if (m.session_settings) local_slots(m, client) = m.session_settings->slots;
}

void publish_settings(Module &m) {
    auto options = registered_settings(m);
    if (options.empty()) return;
    m.session_settings = std::make_shared<SessionSettings>();
    for (auto &[name, option] : options) {
        auto owner = m.setting_owners.find(name);
        RegistrationOwner registration(m, owner == m.setting_owners.end() ? m.name : owner->second);
        if (name.empty() || name.size() > 4095 || name.find('\0') != name.npos || !option.index ||
            (option.scope && option.scope != 2 && option.scope != 3)) {
            m.skip(name, "invalid extension setting");
            continue;
        }
        uint64_t tag;
        try {
            tag = setting_type(m, option.type);
            if (!option.value.is_null && !(option.value.type == option.type) &&
                (tag >= IB_NESTED(0) || option.value.type.child_count()))
                throw std::runtime_error("incompatible extension setting default");
            if (!option.value.is_null && !(option.value.type == option.type))
                setting_type(m, option.value.type);
        } catch (const std::runtime_error &e) {
            m.skip(name, e.what());
            continue;
        }
        auto fn = std::make_unique<Function>();
        fn->module = &m;
        fn->name = name;
        fn->args = {IB_BIGINT, IB_VARCHAR};
        fn->desc.kind = IB_SETTING;
        fn->desc.flags = (tag << 16) | (option.scope == 3 ? IB_SETTING_GLOBAL : 0);
        fn->desc.result = IB_VARCHAR;
        fn->desc.scalar = invoke;
        fn->definition = std::make_shared<Option>(std::move(option));
        m.add(std::move(fn));
    }
}
}
