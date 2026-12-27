#include "opaque.hpp"
#include "aliases.hpp"
#include "tables.hpp"
#include <charconv>
#include <unistd.h>

namespace ibcpp {
namespace {
struct Argument {
    std::string name;
    void *expression;
};
static_assert(sizeof(Argument) == 40);
using Arguments = std::vector<Argument>;
using Inputs = std::vector<std::optional<Value>>;

bool constant(void *expr) {
    return expr && at<uint8_t>(expr, 8) == 75 && at<uint8_t>(expr, 9) == 7;
}

// Only the package can create a LiteralKind::POINTER, distinct from SQL
// strings and numbers even when their text is identical. Never parse an
// address from a rendered expression, query parameter or ordinary literal.
Value literal(Module &module, void *expr) {
    if (!constant(expr)) throw std::runtime_error("expected constant opaque table arguments");
    const auto &text = at<std::string>(expr, 64);
    if (text.size() > (1u << 20)) throw std::runtime_error("oversized opaque table argument");
    Value value;
    auto end = text.data() + text.size();
    switch (at<uint8_t>(expr, 56)) {
    case 1: return Value{sqlnull_type()};
    case 2:
        if (text != "true" && text != "false") throw std::runtime_error("invalid table boolean");
        value.type = make_type(module, IB_BOOL);
        value.data.lo = text == "true";
        break;
    case 3: {
        int64_t n = 0;
        auto read = std::from_chars(text.data(), end, n);
        if (read.ec != std::errc() || read.ptr != end) throw std::runtime_error("invalid table integer");
        value.type = make_type(module, n >= INT32_MIN && n <= INT32_MAX ? IB_INTEGER : IB_BIGINT);
        value.data.lo = uint64_t(n);
        break;
    }
    case 5:
        value.type = make_type(module, IB_VARCHAR);
        value.set_bytes(text);
        break;
    case 8: {
        if (text.size() < 3 || text.size() > 18 || text.compare(0, 2, "0x"))
            throw std::runtime_error("invalid package POINTER literal");
        auto read = std::from_chars(text.data() + 2, end, value.data.lo, 16);
        if (read.ec != std::errc() || read.ptr != end || !value.data.lo)
            throw std::runtime_error("invalid package POINTER literal");
        value.type = pointer_type();
        break;
    }
    default: throw std::runtime_error("unsupported opaque table literal");
    }
    value.is_null = false;
    return value;
}

// Resolve only lossless literal calls to definitions in this worker. In
// particular a POINTER must match a declared POINTER, never ANY or UBIGINT.
std::optional<size_t> match(const Function &fn, const Arguments &args, const std::vector<Value> &values, Inputs &slots) {
    if (fn.desc.flags & (IB_VARIADIC | IB_TABLE_INPUT_MASK) || fn.declared.size() != fn.args.size() ||
        fn.names.size() != fn.args.size() || fn.defaults.size() != fn.args.size()) return {};
    slots.resize(fn.args.size());
    size_t cost = 0;
    bool named = false;
    for (size_t i = 0; i < args.size(); ++i) {
        auto slot = i;
        if (!args[i].name.empty()) {
            named = true;
            const auto key = type_key(args[i].name);
            slot = 0;
            while (slot < fn.names.size() && (!fn.names[slot] || type_key(fn.names[slot]) != key)) ++slot;
            if (slot == fn.names.size()) return {};
        } else if (named || slot >= fn.table.base.positional) return {};
        if (slots[slot]) return {};
        auto type = parameter_target(copy_type(fn.declared[slot]));
        auto value = values[i];
        if (value.type.id() == 51 || type.id() == 51) {
            if (value.type.id() != 51 || type.id() != 51) return {};
        } else if (is_any(type)) {
            cost += 5;
        } else {
            if (!value.is_null && !(type == value.type)) {
                if (value.type.id() != 13 || type.id() != 14) return {};
                ++cost;
            }
            value.type = type;
        }
        slots[slot] = std::move(value);
    }
    for (size_t i = 0; i < slots.size(); ++i)
        if (!slots[i] && !fn.optional(i)) return {};
    return cost;
}

std::string token() {
    unsigned char bytes[16];
    if (getentropy(bytes, sizeof(bytes))) throw std::runtime_error("cannot allocate opaque table handle");
    std::string result;
    for (auto b : bytes) {
        constexpr char hex[] = "0123456789abcdef";
        result += hex[b >> 4];
        result += hex[b & 15];
    }
    return result;
}
}

Opaque opaque_call(Module &module, const std::shared_ptr<void> &reference) {
    auto *ref = reference.get();
    if (!ref || at<uint8_t>(ref, 8) != 5) return {};
    auto *expr = at<void *>(ref, 104);
    if (!expr || at<uint8_t>(expr, 8) != 140 || at<uint8_t>(expr, 9) != 9)
        throw std::runtime_error("expected a C++ replacement function expression");
    const auto &args = at<Arguments>(expr, 120);
    if (!at<void *>(ref, 64) && !at<void *>(ref, 112) &&
        std::none_of(args.begin(), args.end(), [](const auto &arg) {
            return constant(arg.expression) && at<uint8_t>(arg.expression, 56) == 8;
        })) return {};
    auto *order = at<void *>(expr, 160);
    if (at<void *>(ref, 48) || !at<std::vector<std::string>>(ref, 80).empty() ||
        at<void *>(ref, 128) || at<uint8_t>(ref, 136) || at<uint8_t>(expr, 112) ||
        at<uint8_t>(expr, 144) || at<void *>(expr, 152) || at<uint8_t>(expr, 168) ||
        (order && at<void *>(order, 16) != at<void *>(order, 24)))
        throw std::runtime_error("unsupported opaque table modifier");
    auto &path = at<std::vector<std::string>>(expr, 56);
    if (path.empty() || path.size() > 3 || (path.size() == 3 && type_key(path.front()) != "system") ||
        args.size() > IB_MAX_WIDE_ARGS) throw std::runtime_error("invalid opaque table call");
    auto name = type_key(path.back());
    if (path.size() > 1) {
        auto schema = type_key(path[path.size() - 2]);
        if (!schema.empty() && schema != "main") name = schema + "." + name;
    }
    std::vector<Value> values;
    for (auto &arg : args) values.push_back(literal(module, arg.expression));
    auto call = std::make_shared<OpaqueCall>();
    call->reference = reference;
    size_t best = SIZE_MAX;
    bool tied = false;
    for (auto &fn : module.functions) {
        if (fn->desc.kind != IB_TABLE || !fn->definition || type_key(fn->name) != name || plan_only(*fn)) continue;
        Inputs slots;
        auto cost = match(*fn, args, values, slots);
        if (!cost || *cost > best) continue;
        tied = *cost == best;
        best = *cost;
        call->function = fn.get();
        call->inputs = std::move(slots);
    }
    if (!call->function || tied) throw std::runtime_error("no unique local overload for opaque table call");
    return call;
}

std::string OpaqueScans::issue(Opaque call) {
    auto key = token();
    if (pending.size() >= 1024 || !pending.emplace(key, std::move(call)).second)
        throw std::runtime_error("opaque table handle allocation failed");
    return name + "('" + key + "')";
}

Opaque OpaqueScans::resolve(const ib_call &call, bool open) {
    if (call.argc != 1 || !call.args || call.args->type != IB_VARCHAR || !call.args->valid ||
        !*call.args->valid || !call.args->data) throw std::runtime_error("expected opaque table handle");
    const auto &arg = at<ib_string>(call.args->data);
    if (!arg.data || arg.size != 32) throw std::runtime_error("invalid opaque table handle");
    auto it = pending.find(std::string(arg.data, arg.size));
    if (it == pending.end()) throw std::runtime_error("expired opaque table handle");
    auto scan = it->second;
    if (open) pending.erase(it);
    return scan;
}
}
