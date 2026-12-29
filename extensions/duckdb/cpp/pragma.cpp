#include "pragma.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "options.hpp"
#include "registration.hpp"
#include "settings.hpp"
#include "table_callbacks.hpp"
#include <charconv>
#include <map>
#include <string_view>

namespace ibcpp {
namespace {
using Definition = std::shared_ptr<const void>;
using Definitions = std::vector<Definition>;
using Registry = std::map<std::string, Definitions>;

struct Parameter {
    std::string name;
    LogicalType type;
    std::shared_ptr<const Value> fallback;
    uint8_t kind;
};
struct OptionType {
    std::string name;
    std::vector<std::string> aliases;
    LogicalType type;
};
struct Arguments {
    std::vector<Value> values;
    tables::Named named;
    const void *function;
};
struct Behavior {
    uint8_t type;
    std::string (*query)(void *, const Arguments &);
    void (*execute)(void *, const Arguments &);
};
static_assert(sizeof(Parameter) == layout::parameter_size && offsetof(Parameter, kind) == layout::parameter_kind);
static_assert(sizeof(OptionType) == layout::option_size && offsetof(OptionType, type) == layout::option_type);
static_assert(sizeof(Arguments) == 112 && offsetof(Arguments, function) == 104);
static_assert(offsetof(Behavior, query) == 8 && offsetof(Behavior, execute) == 16);

const auto &parameters(const void *raw) {
    return at<std::vector<Parameter>>(raw, layout::signature);
}
const auto *options(const void *raw) {
    return at<const std::vector<OptionType> *>(raw, layout::signature + layout::typed_kwargs);
}
const auto &callbacks(const void *raw) {
    return at<Behavior>(raw, layout::properties);
}

bool supported(const LogicalType &t) {
    return t.info && (is_any(t) || supported_option(t));
}

void validate(const void *raw) {
    if (!raw) throw std::runtime_error("missing PRAGMA definition");
    auto &cb = callbacks(raw);
    auto &params = parameters(raw);
    if (cb.type > 1 || bool(cb.query) == bool(cb.execute) || (!cb.type && !params.empty()))
        throw std::runtime_error("invalid PRAGMA callbacks");
    if (params.size() > 4096) throw std::runtime_error("too many PRAGMA parameters");
    for (auto &p : params) {
        if (p.kind > layout::kwargs || !supported(p.type))
            throw std::runtime_error("unsupported PRAGMA parameter " + p.name);
        if (p.fallback && !p.fallback->is_null && !is_any(p.type) && !(p.type == p.fallback->type))
            throw std::runtime_error("PRAGMA default requires a cast");
    }
    if (auto *opts = options(raw)) {
        for (auto &opt : *opts)
            if (!supported(opt.type)) throw std::runtime_error("unsupported PRAGMA option " + opt.name);
    }
}

struct Literal {
    std::string name;
    char tag;
    std::string text;
};

// Length framing preserves punctuation, newlines and the distinction between
// a literal NULL and the string 'NULL'. The empty name denotes a position.
std::vector<Literal> decode(std::string_view payload) {
    auto field = [&]() {
        size_t count;
        auto end = payload.data() + payload.size();
        auto n = std::from_chars(payload.data(), end, count);
        if (n.ec != std::errc() || n.ptr == end || *n.ptr != ':' || count > size_t(end - n.ptr - 1))
            throw std::runtime_error("invalid PRAGMA argument length");
        std::string text(n.ptr + 1, count);
        payload.remove_prefix(n.ptr + 1 + count - payload.data());
        return text;
    };
    std::vector<Literal> out;
    while (!payload.empty()) {
        if (out.size() >= 4096) throw std::runtime_error("too many PRAGMA arguments");
        auto name = field();
        if (payload.empty() || std::string_view("sidbnlm").find(payload.front()) == payload.npos)
            throw std::runtime_error("invalid PRAGMA argument");
        auto tag = payload.front();
        payload.remove_prefix(1);
        out.push_back({std::move(name), tag, field()});
    }
    return out;
}

struct Slot {
    const LogicalType *type;
    const Literal *arg;
    const Value *fallback;
    std::string name;
};
struct Binding {
    const void *raw;
    std::vector<Slot> slots;
    size_t cost = 0;
};

template<class T> bool fits(const std::string &text) {
    T number;
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, number);
    return result.ec == std::errc() && result.ptr == end;
}

bool fits_integer(uint8_t id, const std::string &text) {
    switch (id) {
    case 11: return fits<int8_t>(text);
    case 12: return fits<int16_t>(text);
    case 13: return fits<int32_t>(text);
    case 14: return fits<int64_t>(text);
    case 28: return fits<uint8_t>(text);
    case 29: return fits<uint16_t>(text);
    case 30: return fits<uint32_t>(text);
    case 31: return fits<uint64_t>(text);
    // The host cast performs the 128-bit range check.
    case 49: return !text.empty() && text.front() != '-';
    case 50: return true;
    default: return id == 22 || id == 23;
    }
}

bool place(Binding &b, const LogicalType &type, const Literal &arg, std::string name = {}) {
    auto id = type.id();
    if (arg.tag == 'l' || arg.tag == 'm') {
        if (id != (arg.tag == 'l' ? 101 : 102)) return false;
    } else if (is_any(type)) b.cost += 5;
    else if (arg.tag == 's') b.cost += id == 25 ? 0 : 3;
    else if (arg.tag == 'b' && id != 10) return false;
    else if (arg.tag == 'd') {
        if (id != 22 && id != 23) return false;
        b.cost += id == 23 ? 0 : 1;
    } else if (arg.tag == 'i') {
        if (!fits_integer(id, arg.text)) return false;
        b.cost += id == 13 ? 0 : id == 14 ? 1 : id == 49 || id == 50 ? 3 : id == 22 || id == 23 ? 4 : 2;
    }
    b.slots.push_back({&type, &arg, nullptr, std::move(name)});
    return true;
}

// As for table calls, STANDARD arguments passed by name occupy a positional
// slot. Only KEYWORD_ONLY and **kwargs go into the insertion-ordered map.
bool bind_call(Binding &b, const std::vector<Literal> &args) {
    size_t pos = 0;
    auto positional = [&]() { return pos < args.size() && args[pos].name.empty(); };
    std::map<std::string, const Literal *> named;
    for (auto &a : args)
        if (!a.name.empty() && !named.emplace(type_key(a.name), &a).second) return false;
    for (auto &p : parameters(b.raw)) {
        if (p.kind == layout::varargs) {
            while (positional()) if (!place(b, p.type, args[pos++])) return false;
            ++b.cost;
            continue;
        }
        if (p.kind == layout::kwargs) {
            auto *schema = options(b.raw);
            for (auto &a : args) {
                if (a.name.empty() || !named.erase(type_key(a.name))) continue;
                if (!schema) {
                    if (!place(b, p.type, a, a.name)) return false;
                    continue;
                }
                auto matches = [&](const auto &name) { return tables::Equal{}(name, a.name); };
                auto found = std::find_if(schema->begin(), schema->end(), [&](const auto &opt) {
                    return matches(opt.name) || std::any_of(opt.aliases.begin(), opt.aliases.end(), matches);
                });
                if (found == schema->end() || !place(b, found->type, a, found->name)) return false;
            }
            continue;
        }
        std::string name = p.kind == layout::keyword ? p.name : "";
        auto found = p.kind == layout::positional ? named.end() : named.find(type_key(p.name));
        if (p.kind != layout::keyword && positional()) {
            if (found != named.end() || !place(b, p.type, args[pos++])) return false;
        } else if (found != named.end()) {
            if (!place(b, p.type, *found->second, name)) return false;
            named.erase(found);
        } else if (p.fallback) {
            b.slots.push_back({&p.type, nullptr, p.fallback.get(), name});
        } else return false;
    }
    return !positional() && named.empty();
}

Value materialize(Module &m, const Slot &slot) {
    auto &type = *slot.type;
    if (slot.fallback) {
        if (slot.fallback->is_null && !is_any(type)) return Value{type};
        return *slot.fallback;
    }
    auto &arg = *slot.arg;
    if (arg.tag == 'n') return Value{is_any(type) ? sqlnull_type() : type};
    if (!is_any(type)) return literal_value(type, arg.text);
    auto id = arg.tag == 'b' ? IB_BOOL : arg.tag == 'd' ? IB_DOUBLE : IB_VARCHAR;
    if (arg.tag == 'i') id = fits<int32_t>(arg.text) ? IB_INTEGER : IB_BIGINT;
    return literal_value(make_type(m, id), arg.text);
}

std::string invoke(Module &m, const std::string &name, const Definitions &defs, const std::vector<Literal> &args) {
    std::optional<Binding> best;
    bool tied = false;
    for (auto &def : defs) {
        Binding trial{def.get(), {}};
        if (!bind_call(trial, args)) continue;
        if (!best || trial.cost < best->cost) {
            best = std::move(trial);
            tied = false;
        } else if (trial.cost == best->cost) tied = true;
    }
    if (!best) throw std::runtime_error("no matching PRAGMA overload: " + name);
    if (tied) throw std::runtime_error("ambiguous PRAGMA overload: " + name);
    Arguments call{{}, {}, best->raw};
    for (auto &slot : best->slots) {
        auto value = materialize(m, slot);
        if (slot.name.empty()) call.values.push_back(std::move(value));
        else {
            if (!call.named.index.emplace(slot.name, call.named.values.size()).second)
                throw std::runtime_error("duplicate PRAGMA option: " + slot.name);
            call.named.values.emplace_back(slot.name, std::move(value));
        }
    }
    Context context(m);
    auto &cb = callbacks(call.function);
    if (cb.query) return "Q" + cb.query(context.client(), call);
    cb.execute(context.client(), call);
    return "E";
}
} // namespace

bool capture_pragma(Module &m, uint8_t kind, const std::string &name, void *info) {
    if (kind != 28) return false;
    if (!m.pragma_state) m.pragma_state = std::make_shared<Registry>();
    auto &registry = *static_cast<Registry *>(m.pragma_state.get());
    auto key = type_key(name);
    auto conflict = at<uint8_t>(info, 10);
    if (registry.count(key)) {
        if (!conflict) throw std::runtime_error("PRAGMA already exists: " + name);
        if (conflict == 1) return true;
        if (conflict == 2) registry.erase(key);
    }
    const auto &defs = at<Definitions>(info, layout::function_set + layout::overloads);
    if (conflict > 3 || name.empty() || defs.empty() || defs.size() > 65535)
        throw std::runtime_error("invalid PRAGMA registration");
    for (auto &def : defs) {
        try {
            validate(def.get());
            registry[key].push_back(def);
        } catch (const std::runtime_error &e) {
            m.skip(name, e.what());
        }
    }
    return true;
}

// A grammar may expand a zero-argument query PRAGMA. Never run an
// execute callback while parsing, even when a package overloads the name.
std::string pragma_query(Module &m, const std::string &name) {
    auto state = std::static_pointer_cast<Registry>(m.pragma_state);
    if (!state || !state->count(name)) throw std::runtime_error("missing query PRAGMA: " + name);
    Definitions queries;
    for (auto &def : state->at(name))
        if (callbacks(def.get()).query) queries.push_back(def);
    return invoke(m, name, queries, {}).substr(1);
}

void publish_pragmas(Module &m) {
    auto state = std::static_pointer_cast<Registry>(m.pragma_state);
    if (!state || state->empty()) return;
    add_hook(m, "pragma", [&m, state](const std::string &action, const std::string &key,
                                     const std::string &payload) -> std::optional<std::string> {
        auto found = state->find(type_key(key));
        if (action != "execute" || found == state->end()) return {};
        return invoke(m, key, found->second, decode(payload));
    });
}
}
