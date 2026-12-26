#include "scalar.hpp"
#include "aliases.hpp"
#include "constants.hpp"
#include "vectors.hpp"
#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <unordered_map>

namespace duckdb {
class DataChunk;
struct ExpressionState;
class Vector;
struct Identifier;
class Expression;

// The extension can import the accessors or supply its own implementations.
// The vector and optional return values use the C++11 libstdc++ ABI.
#define EXPORT __attribute__((visibility("default")))
using ibcpp::at;
using ibcpp::LogicalType;
using Names = std::vector<std::string>;
struct BindFunctionInput {
    void *client;
    ibcpp::BoundSimple *simple;
    std::vector<void *> *children;
    const Names *names;

    uint64_t index(const Identifier &name) const {
        if (!names) throw std::runtime_error("unavailable C++ argument names");
        const auto key = ibcpp::type_key(at<std::string>(&name));
        for (size_t i = 0; i < names->size(); ++i)
            if (ibcpp::type_key((*names)[i]) == key) return i;
        return UINT64_MAX;
    }
    EXPORT ibcpp::Value GetConstant(uint64_t, bool) const;
    EXPORT ibcpp::Value GetConstant(const Identifier &, bool) const;
    EXPORT std::optional<ibcpp::Value> TryGetConstant(uint64_t) const;
    EXPORT std::optional<ibcpp::Value> TryGetConstant(const Identifier &) const;
};
std::optional<ibcpp::Value> BindFunctionInput::TryGetConstant(uint64_t i) const {
    if (i < children->size())
        if (auto *v = ibcpp::constant_value((*children)[i])) return *v;
    return {};
}
std::optional<ibcpp::Value> BindFunctionInput::TryGetConstant(const Identifier &name) const {
    return TryGetConstant(index(name));
}
ibcpp::Value BindFunctionInput::GetConstant(uint64_t i, bool accept_null) const {
    if (i >= children->size()) throw std::runtime_error("unknown C++ function argument");
    auto v = TryGetConstant(i);
    if (!v) throw std::runtime_error("C++ argument must be a constant expression");
    if (!accept_null && v->is_null) throw std::runtime_error("C++ argument must not be NULL");
    return std::move(*v);
}
ibcpp::Value BindFunctionInput::GetConstant(const Identifier &name, bool accept_null) const {
    return GetConstant(index(name), accept_null);
}

struct ResolveScalarFunctionTypesInput : BindFunctionInput {
    void *bound;
    const std::vector<void *> *arguments;
    EXPORT const Expression &GetArgument(uint64_t i) const;
    EXPORT const LogicalType &GetArgumentType(uint64_t i) const;
    EXPORT std::vector<LogicalType> GetArgumentTypes() const;
};
const Expression &ResolveScalarFunctionTypesInput::GetArgument(uint64_t i) const {
    return at<Expression>(arguments->at(i));
}
const LogicalType &ResolveScalarFunctionTypesInput::GetArgumentType(uint64_t i) const {
    return ibcpp::expression_type(arguments->at(i));
}
std::vector<LogicalType> ResolveScalarFunctionTypesInput::GetArgumentTypes() const {
    std::vector<LogicalType> types;
    for (auto *arg : *arguments) types.push_back(ibcpp::expression_type(arg));
    return types;
}
#undef EXPORT
}

namespace ibcpp {
namespace {
// Use the extension's std::function manager for both inline and heap captures.
// Registration retains the definition. Each bound expression owns a copy.
using Execute = std::function<void(duckdb::DataChunk &, duckdb::ExpressionState &, duckdb::Vector &)>;
using Owned = std::unique_ptr<void, Destroy>;
using ResolveInput = duckdb::ResolveScalarFunctionTypesInput;
struct BindInput : duckdb::BindFunctionInput {
    void *bound, *binder;
};
struct RewriteInput {
    void *client, *bound, *bind_data;
    std::vector<void *> *children;
};
// The callback may decide at bind time whether the function modifies
// another database. Keep the package's catalog identities alive through
// the callback. Iceblood cannot enroll a foreign write in this transaction.
struct CatalogIdentity {
    uint64_t oid;
    std::optional<uint64_t> version;
};
struct Modification {
    CatalogIdentity catalog;
    uint64_t flags;
};
struct StatementProperties {
    std::unordered_map<std::string, CatalogIdentity> reads;
    std::unordered_map<std::string, Modification> writes;
    bool transaction = true, parameters_bound = true;
    uint8_t return_type = 0;
    uint64_t parameters = 0;
    bool rebind = false;
};
struct ModifiedInput {
    void *bind_data;
    StatementProperties &properties;
};
static_assert(sizeof(StatementProperties) == 136 && sizeof(Modification) == 32 && sizeof(ModifiedInput) == 16);
static_assert(sizeof(Execute) == 32 && sizeof(Owned) == 8 && sizeof(BindInput) == 48);
static_assert(sizeof(ResolveInput) == 48 && sizeof(RewriteInput) == 32);

struct Scalar {
    uint8_t stability, nulls, errors, collation, capture_aliases, expression_names, ordered;
    Execute execute;
    void *select;
    void (*resolve)(ResolveInput &);
    Owned (*bind)(BindInput &);
    Owned (*init)(void *, const void *, void *);
    void *statistics, *lambda;
    Owned (*bind_expression)(RewriteInput &);
    void (*modified_databases)(void *, ModifiedInput &);
    void *other_callbacks[7];
    std::shared_ptr<void> info;
    std::vector<uint8_t> argument_properties;

    void check() const {
        if (capture_aliases || expression_names || ordered)
            throw std::runtime_error("scalar requires expression names or ordered execution");
        if (lambda) throw std::runtime_error("scalar requires lambda binding");
    }
};
struct BoundScalar {
    Scalar scalar;
    BoundSignature signature;
};
static_assert(sizeof(Scalar) == 200 && sizeof(BoundScalar) == 400);

template<class T> void put_number(Value &out, __int128 n) {
    if (n < std::numeric_limits<T>::lowest() || n > std::numeric_limits<T>::max())
        throw std::runtime_error("C++ scalar argument cast out of range");
    const auto x = static_cast<T>(n);
    std::memcpy(&out.data, &x, sizeof(x));
    out.is_null = false;
}

// A resolver can specialize an ANY slot. Never reinterpret a host vector
// using the new width or change the values seen by existing expressions.
Value cast_argument(const Value &v, const LogicalType &target) {
    Value out{target};
    if (v.is_null) return out;
    __int128 n;
    switch (v.type.id()) {
    case 10: case 28: n = at<uint8_t>(&v.data); break;
    case 11: n = at<int8_t>(&v.data); break;
    case 12: n = at<int16_t>(&v.data); break;
    case 13: n = at<int32_t>(&v.data); break;
    case 14: n = at<int64_t>(&v.data); break;
    case 29: n = at<uint16_t>(&v.data); break;
    case 30: n = at<uint32_t>(&v.data); break;
    case 31: n = at<uint64_t>(&v.data); break;
    default: throw std::runtime_error("unsupported C++ scalar argument cast");
    }
    switch (target.id()) {
    case 11: put_number<int8_t>(out, n); break;
    case 12: put_number<int16_t>(out, n); break;
    case 13: put_number<int32_t>(out, n); break;
    case 14: put_number<int64_t>(out, n); break;
    case 22: put_number<float>(out, n); break;
    case 23: put_number<double>(out, n); break;
    case 25: out.set_bytes(render_literal(v)); break;
    case 28: put_number<uint8_t>(out, n); break;
    case 29: put_number<uint16_t>(out, n); break;
    case 30: put_number<uint32_t>(out, n); break;
    case 31: put_number<uint64_t>(out, n); break;
    default: throw std::runtime_error("unsupported C++ scalar argument cast");
    }
    return out;
}

struct ResultSchema {
    Module types;
    ib_field field;
    explicit ResultSchema(const LogicalType &result) : field{"result", read_type(types, &result)} {}
};

void verify_result(const Module &module, const ib_call &call, const LogicalType &result) {
    Module view;
    view.shapes = module.shapes;
    const auto &frame = reinterpret_cast<const ib_call_with_types &>(call);
    if (frame.type_count) {
        if (!frame.types || frame.type_count > 1024 - view.shapes.size())
            throw std::runtime_error("invalid C++ scalar output shape table");
        view.shapes.insert(view.shapes.end(), frame.types, frame.types + frame.type_count);
    }
    // Compare schema-local storage types. The worker may have registered
    // the same shape under another index, or erased an opaque alias.
    auto expected = make_type(view, call.out->type);
    ResultSchema actual(result);
    if (read_type(actual.types, &expected) != actual.field.type)
        throw std::runtime_error("C++ scalar result changed after planning");
}

void invoke(ib_call &call, bool describe) {
    auto &overload = *static_cast<Function *>(call.user);
    auto &fn = overload.data ? *static_cast<Function *>(overload.data.get()) : overload;
    auto &module = *fn.module;
    const auto &source = at<Scalar>(fn.definition.get(), layout::properties);
    const bool dynamic = fn.desc.flags & IB_RESOLVE_SCALAR;
    Expression expr(module, fn, call);
    auto destroy = [](BoundScalar *p) { p->~BoundScalar(); };
    std::unique_ptr<BoundScalar, decltype(destroy)> bound(
        new (expr.bound_function()) BoundScalar{source, BoundSignature(fn, call)}, destroy);
    auto &scalar = bound->scalar;
    auto &signature = bound->signature;
    auto &simple = signature.simple;
    const auto declared = simple.result;
    // A callback can replace the entire bound function. Preserve an
    // independent record of the host vector types across specialization.
    auto incoming = signature.logical_args;
    std::vector<Value> defaults;
    for (size_t i = call.argc; i < incoming.size(); ++i) {
        auto *literal = constant_value(expr.children().at(i));
        if (!literal) throw std::runtime_error("missing C++ scalar default");
        defaults.push_back(*literal);
    }
    duckdb::Names names;
    if (scalar.resolve || scalar.bind) {
        for (auto *type : fn.declared) {
            auto *param = static_cast<const char *>(type) - layout::parameter_type;
            if (at<uint8_t>(param, layout::parameter_kind) == layout::varargs) names.emplace_back();
            else names.push_back(at<std::string>(param));
        }
    }
    duckdb::BindFunctionInput args{expr.client(), &simple, &expr.children(), &names};
    auto valid = [&] {
        scalar.check();
        return simple.positional == incoming.size() && simple.named.empty() && simple.args.size() == incoming.size() &&
               signature.logical_args == incoming && (dynamic || simple.result == declared) && scalar.nulls == source.nulls &&
               scalar.stability == source.stability;
    };
    std::vector<size_t> casts;
    if (scalar.resolve) {
        ResolveInput input{args, bound.get(), &expr.children()};
        scalar.resolve(input);
        if (!valid() || !expr.arguments_unchanged())
            throw std::runtime_error("scalar resolve changed its arguments, result type or properties");
        for (size_t i = 0; i < incoming.size(); ++i) {
            auto &target = simple.args[i];
            if (is_any(target)) target = incoming[i];
            if (target == incoming[i]) continue;
            Module schema;
            read_type(schema, &target);
            if (has_alias(target) || has_alias(incoming[i]) || !target.alias().empty())
                throw std::runtime_error("unsupported C++ scalar alias cast");
            expr.cast_argument(i, target, cast_argument);
            casts.push_back(i);
        }
    }

    Owned bind_data;
    if (scalar.bind) {
        const auto resolved = simple.args;
        BindInput input{args, bound.get(), nullptr};
        bind_data = scalar.bind(input);
        if (!valid() || simple.args != resolved || !expr.arguments_unchanged())
            throw std::runtime_error("scalar bind changed its arguments, result type or properties");
        expr.set_bind_info(bind_data.get());
    }
    if (scalar.modified_databases) {
        StatementProperties properties;
        ModifiedInput input{bind_data.get(), properties};
        scalar.modified_databases(expr.client(), input);
        if (!properties.writes.empty())
            throw std::runtime_error("scalar requires database modification tracking");
        if (!properties.transaction || !properties.parameters_bound || properties.return_type || properties.parameters ||
            properties.rebind)
            throw std::runtime_error("scalar changed statement properties");
    }
    signature.logical_result = simple.result;
    at<LogicalType>(expr.expr(), 56) = simple.result;
    const auto &result = signature.logical_result;
    Owned replacement;
    const Value *constant = nullptr;
    uint64_t reference = UINT64_MAX;
    if (scalar.bind_expression) {
        RewriteInput input{expr.client(), bound.get(), bind_data.get(), &expr.children()};
        const auto resolved = simple.args;
        replacement = scalar.bind_expression(input);
        if (!valid() || simple.args != resolved || !(result == simple.result) ||
            (!replacement && !expr.arguments_unchanged()))
            throw std::runtime_error("scalar bind changed its arguments, result type or properties");
        if (replacement) {
            if (!(expression_type(replacement.get()) == result))
                throw std::runtime_error("scalar replacement type mismatch");
            constant = constant_value(replacement.get());
            if (constant) {
                if (!(constant->type == result)) throw std::runtime_error("scalar replacement type mismatch");
            } else {
                reference = reference_index(replacement.get());
                if (reference >= resolved.size() || !(resolved[reference] == result))
                    throw std::runtime_error("invalid scalar replacement reference");
            }
        }
    }
    if (!replacement && !scalar.execute) throw std::runtime_error("missing scalar execution callback");
    if (describe) {
        auto owner = std::make_unique<ResultSchema>(result);
        const auto &shapes = owner->types.shapes;
        *reinterpret_cast<ib_table_schema *>(call.out) = {1, &owner->field, shapes.size(), shapes.data()};
        call.owner = owner.release();
        call.release = [](void *p) { delete static_cast<ResultSchema *>(p); };
        return;
    }
    if (dynamic) verify_result(module, call, result);
    Owned local;
    if (!replacement && scalar.init) {
        local = scalar.init(expr.state(), expr.expr(), bind_data.get());
        expr.set_local_state(local.get());
    }

    // Only the supplied prefix has host vectors. A strict function also
    // propagates a NULL default, unless bind replaced the expression.
    incoming.resize(call.argc);
    if (!replacement && !source.nulls &&
        std::any_of(defaults.begin(), defaults.end(), [](const Value &v) { return v.is_null; })) {
        std::fill_n(call.out->valid, call.count, 0);
        return;
    }
    const uint64_t constants = call.other ? at<uint64_t>(call.other) : 0;
    const std::vector<uint64_t> results{call.out->type};
    const std::vector<LogicalType> logical_results{result};
    // A replacement can discard nullable children. If the callback leaves
    // the original strict function in place, skip NULL rows before dispatch.
    const bool strict = !replacement && !source.nulls && (fn.desc.flags & IB_CALLED_ON_NULL);
    auto valid_row = [&](uint64_t row) {
        for (size_t i = 0; i < call.argc; ++i)
            if (!call.args[i].valid[row]) return false;
        return true;
    };
    for (uint64_t offset = 0; offset < call.count;) {
        auto count = std::min<uint64_t>(call.count - offset, 2048);
        if (strict) {
            if (!valid_row(offset)) {
                call.out->valid[offset++] = 0;
                continue;
            }
            uint64_t n = 1;
            while (n < count && valid_row(offset + n)) ++n;
            count = n;
        }
        if (constant) {
            Chunk(std::vector<Value>{*constant}, &results, count).copy(call, count, offset);
        } else {
            Chunk input(module, call.args, call.argc, count, offset, constants, &incoming);
            for (auto &value : defaults) input.append_constant(value);
            for (auto i : casts)
                if (!replacement || i == reference) input.cast(i, simple.args[i], cast_argument);
            if (replacement) {
                input.project(call, reference, offset, result);
            } else {
                Chunk output(module, results, count, &logical_results);
                scalar.execute(at<duckdb::DataChunk>(input.chunk()), at<duckdb::ExpressionState>(expr.state()),
                               at<duckdb::Vector>(output.vector()));
                output.copy(call, count, offset);
            }
        }
        offset += count;
    }
}
}

void register_scalar(Module &module, Function &fn, const void *raw) {
    const auto &scalar = at<Scalar>(raw, layout::properties);
    scalar.check();
    if (!scalar.execute && !scalar.bind && !scalar.resolve && !scalar.bind_expression)
        throw std::runtime_error("missing scalar execution callback");
    const auto declared = result_type(module, fn);
    if ((scalar.resolve || scalar.bind) && (declared.id() < any_id || is_any(declared) ||
                                           (declared.id() == 101 && is_any(declared.child())))) {
        fn.desc.result = IB_ANY;
        fn.desc.flags |= IB_RESOLVE_SCALAR;
        fn.desc.init = [](ib_call *call) { return guarded(call, [&] { invoke(*call, true); }); };
    } else {
        fn.desc.result = read_type(module, &declared);
    }
    fn.desc.flags |= IB_CONSTANT_ARGUMENTS;
    if (scalar.bind_expression) fn.desc.flags |= IB_CALLED_ON_NULL;
    fn.desc.scalar = [](ib_call *call) { return guarded(call, [&] { invoke(*call, false); }); };
}
}
