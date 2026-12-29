#include "scalar.hpp"
#include "duckpgq.hpp"
#include "aliases.hpp"
#include "catalog.hpp"
#include "constants.hpp"
#include "connection.hpp"
#include "options.hpp"
#include "settings.hpp"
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
        if (lambda) throw std::runtime_error("scalar requires lambda binding");
    }
};

// DuckDB binds the lambda body before calling these functions and
// executes it with an ExpressionExecutor over the captured columns.
// Lower the matching core_functions declarations to the host list
// operators so the expression and its captures stay in one executor.
uint64_t list_lambda(const Module &module, const Function &fn, const Scalar &scalar) {
    if (module.owner() != "core_functions" || !scalar.lambda || !scalar.execute || !scalar.bind ||
        scalar.init || scalar.resolve || scalar.bind_expression || scalar.modified_databases ||
        fn.desc.flags != (IB_PARAMETERS | IB_CALLED_ON_NULL) || fn.has_optional() ||
        fn.table.base.positional != fn.args.size() || (fn.args.size() != 2 && fn.args.size() != 3) ||
        fn.args[0] != IB_ANY_LIST || fn.args[1] != IB_LAMBDA)
        throw std::runtime_error("unsupported C++ lambda function");
    const auto list = copy_type(fn.declared[0]);
    const auto any = make_type(module, IB_ANY);
    const auto result = result_type(module, fn);
    if (list.id() != 101 || list.physical() != 23 || !list.alias().empty() || list.has_extension() ||
        !list.child_count() || !(list.child() == any))
        throw std::runtime_error("expected LIST(ANY) for C++ lambda function");
    const auto &name = fn.name;
    if (name == "list_reduce" || name == "array_reduce" || name == "reduce") {
        if (!(result == any) || (fn.args.size() == 3 && !(copy_type(fn.declared[2]) == any)))
            throw std::runtime_error("unsupported C++ reduce signature");
        return IB_LAMBDA_REDUCE;
    }
    if (fn.args.size() != 2 || !(result == list))
        throw std::runtime_error("unsupported C++ list lambda signature");
    if (name == "list_filter" || name == "array_filter" || name == "filter") return IB_LAMBDA_FILTER;
    if (name == "list_transform" || name == "array_transform" || name == "list_apply" ||
        name == "array_apply" || name == "apply")
        return IB_LAMBDA_TRANSFORM;
    throw std::runtime_error("unknown core_functions lambda function");
}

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
    if (v.type == target) return v;
    if (v.type.id() == 101 && target.id() == 101) {
        std::vector<Value> children;
        for (auto &child : v.children()) children.push_back(cast_argument(child, target.child()));
        out.set_children(std::move(children));
        return out;
    }
    if (target.id() == 15) {
        if (v.type.id() == 32 || v.type.id() == 33) {
            // Converting an instant to a calendar date needs the host time zone.
            Query q("select cast(? as date)", std::vector<Value>{v}, false);
            if (q.count() != 1 || q.types.size() != 1 || !(q.types[0] == target))
                throw std::runtime_error("invalid DATE cast response");
            return q.value(0, 0);
        }
        int64_t day;
        switch (v.type.id()) {
        case 17: day = 86400; break;
        case 18: day = 86400000; break;
        case 19: day = 86400000000LL; break;
        case 20: day = 86400000000000LL; break;
        default: throw std::runtime_error("unsupported C++ scalar DATE cast");
        }
        auto ticks = int64_t(v.data.lo);
        auto days = ticks == INT64_MAX ? INT32_MAX : ticks == -INT64_MAX ? -INT32_MAX :
                    ticks / day - (ticks % day < 0);
        put_number<int32_t>(out, days);
        return out;
    }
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
    case 10: put_number<uint8_t>(out, n != 0); break;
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

// These two declarations are catalog targets for a package's own
// FunctionBinder. The host binds the final arithmetic expression, including
// constant promotion, overflow checking and division by zero policy.
void resolve_quotient(ResolveInput &input) {
    auto &a = input.GetArgumentType(0), &b = input.GetArgumentType(1);
    auto rank = [](uint8_t id) -> int {
        if (id >= 11 && id <= 14) return id - 11;
        if (id >= 28 && id <= 31) return id - 28;
        if (id == 49 || id == 50) return 4;
        throw std::runtime_error("expected integral division operands");
    };
    auto positive = [](uint8_t id) { return (id >= 28 && id <= 31) || id == 49; };
    auto x = rank(a.id()), y = rank(b.id());
    if (positive(a.id()) == positive(b.id())) input.simple->result = x >= y ? a : b;
    else {
        auto bits = positive(a.id()) ? std::max(x + 1, y) : std::max(y + 1, x);
        constexpr uint64_t types[] = {IB_TINYINT, IB_SMALLINT, IB_INTEGER, IB_BIGINT, IB_HUGEINT};
        if (bits > 4) throw std::runtime_error("unsupported mixed UHUGEINT division");
        input.simple->result = make_type(Module{}, types[bits]);
    }
}

std::shared_ptr<const void> division(bool integral) {
    struct Parameter {
        std::string name;
        LogicalType type;
        std::shared_ptr<void> value;
        uint8_t kind = layout::positional;
    };
    struct Definition {
        virtual ~Definition() = default;
        std::string name, extra;
        std::vector<std::string> path;
        std::string empty;
        std::vector<Parameter> args;
        std::shared_ptr<void> options;
        LogicalType result;
        Scalar scalar{};
    };
    static_assert(sizeof(Parameter) == layout::parameter_size && sizeof(Definition) == 376);
    auto def = std::make_shared<Definition>();
    def->name = integral ? "//" : "/";
    def->path = {"system", "main", def->name};
    auto any = make_type(Module{}, IB_ANY);
    def->args = {{"left", any, {}}, {"right", any, {}}};
    def->result = integral ? any : make_type(Module{}, IB_DOUBLE);
    def->scalar.nulls = 1; // preserve the original operands, even a literal NULL
    if (integral) def->scalar.resolve = resolve_quotient;
    return def;
}

// Check catalog identity as well as the bound node. A package-defined
// operator, reordered arguments or an inserted cast cannot be elided.
const char *division_rewrite(const void *node, const Expression &expr) {
    if (at<uint8_t>(node, 8) != 141 || at<uint8_t>(node, 9) != 33) return nullptr;
    auto &bound = at<BoundScalar>(node, 72);
    auto &definition = bound.signature.definition;
    const bool integral = definition == division_definition(true);
    if (!integral && definition != division_definition(false)) return nullptr;
    auto &children = at<std::vector<void *>>(node, 472);
    if (children.size() != 2 || !expr.arguments_unchanged(children) || at<void *>(node, 496) ||
        !(expression_type(node) == bound.signature.simple.result))
        throw std::runtime_error("unsupported C++ scalar operator rewrite");
    return integral ? "//" : "/";
}

// A temporal predicate can expose its bounding interval for pushdown and
// keep a residual function for holes inside it. The callback owns that
// function's bound data. Verify every operand before executing it, including
// copies the package made for the two comparisons.
struct TemporalPredicate {
    const void *residual = nullptr;
    std::optional<int64_t> low, high;
    const std::vector<LogicalType> &types;
    const Literals &literals;
    const Function &fn;

    bool argument(const void *node, size_t i) const {
        if (!node || !(expression_type(node) == types[i])) return false;
        if (auto expected = literals.get(i)) {
            auto actual = constant_value(node);
            return actual && same_literal(*expected, *actual);
        }
        return at<uint8_t>(node, 8) == 227 && at<uint8_t>(node, 9) == 36 && reference_index(node) == i;
    }

    bool accept(const void *node, unsigned depth = 0) {
        if (!node || depth > 2 || expression_type(node).id() != 10) return false;
        auto kind = at<uint8_t>(node, 9), op = at<uint8_t>(node, 8);
        if (kind == 30 && op == 50) { // AND
            auto &children = at<std::vector<void *>>(node, 72);
            if (children.size() < 2 || children.size() > 3) return false;
            for (auto child : children) if (!accept(child, depth + 1)) return false;
            return true;
        }
        if (kind != 33) return false;
        auto &children = at<std::vector<void *>>(node, 472);
        if (children.size() != 2 || !argument(children[0], 0))
            throw std::runtime_error("temporal predicate changed its first operand");
        if (op == 27 || op == 30) { // < or >=
            auto &limit = op == 27 ? high : low;
            auto *value = constant_value(children[1]);
            if (limit || !value || value->is_null || !(value->type == types[0])) return false;
            limit = at<int64_t>(&value->data);
            return true;
        }
        auto &bound = at<BoundScalar>(node, 72);
        if (op != 141 || residual || !argument(children[1], 1) ||
            bound.signature.definition != fn.definition || bound.signature.simple.args != types ||
            !bound.scalar.execute || bound.scalar.init || bound.scalar.modified_databases)
            throw std::runtime_error("unsupported temporal predicate residual");
        residual = node;
        return true;
    }

    void run(ib_call &call, Expression &expr, Chunk &input, Chunk &output, uint64_t offset, uint64_t count) const {
        // ExpressionState::expr must refer to the residual, whose BindInfo
        // can differ from the original function's. The tree lives through
        // this invocation and the state remains owned by Expression.
        auto &execute = at<BoundScalar>(residual, 72).scalar.execute;
        auto &current = at<const void *>(expr.state(), 8);
        struct Restore {
            const void *&slot;
            const void *original;
            ~Restore() { slot = original; }
        } restore{current, current};
        current = residual;
        execute(at<duckdb::DataChunk>(input.chunk()), at<duckdb::ExpressionState>(expr.state()),
                at<duckdb::Vector>(output.vector()));
        output.copy(call, count, offset);
        auto &arg = call.args[0];
        for (uint64_t i = offset; i < offset + count; ++i) {
            if (!arg.valid[i]) {
                call.out->valid[i] = 0;
                continue;
            }
            auto time = static_cast<const int64_t *>(arg.data)[i];
            if (time < *low || time >= *high) {
                call.out->valid[i] = 1;
                static_cast<uint64_t *>(call.out->data)[i] = 0;
            }
        }
    }
};

void invoke(ib_call &call, bool describe) {
    auto &overload = *static_cast<Function *>(call.user);
    Arguments arguments(overload, call);
    auto &fn = arguments.mapped ? *arguments.mapped : overload;
    const auto &binding = arguments.binding(call);
    auto &module = *fn.module;
    const auto &source = at<Scalar>(fn.definition.get(), layout::properties);
    const bool dynamic = fn.desc.flags & IB_RESOLVE_SCALAR;
    Expression expr(module, fn, binding);
    arguments.label(expr, overload, call);
    auto destroy = [](BoundScalar *p) { p->~BoundScalar(); };
    std::unique_ptr<BoundScalar, decltype(destroy)> bound(
        new (expr.bound_function()) BoundScalar{source, BoundSignature(fn, binding)}, destroy);
    auto &scalar = bound->scalar;
    auto &signature = bound->signature;
    signature.specialize(arguments);
    auto &simple = signature.simple;
    const auto declared = simple.result;
    // A callback can replace the entire bound function. Preserve an
    // independent record of the host vector types across specialization.
    auto incoming = signature.logical_args;
    const auto positional = simple.positional;
    const auto named = simple.named;
    duckdb::BindFunctionInput args{expr.client(), &simple, &expr.children(), &arguments.names};
    size_t bound_count = incoming.size();
    auto valid = [&] {
        scalar.check();
        return simple.positional == positional && simple.named == named && simple.args.size() == bound_count &&
               signature.logical_args == incoming && (dynamic || simple.result == declared) && scalar.nulls == source.nulls &&
               scalar.stability == source.stability && scalar.capture_aliases == source.capture_aliases &&
               scalar.expression_names == source.expression_names && scalar.ordered == source.ordered;
    };
    std::vector<size_t> casts;
    if (scalar.resolve) {
        // A constrained ANY's score is part of the declaration. The
        // resolver sees it alongside the actual input expression type.
        if (arguments.mapped) {
            for (auto &[index, type] : arguments.constraints) simple.args.at(index) = type;
        } else {
            for (size_t i = 0; i < fn.declared.size(); ++i) {
                auto type = copy_type(fn.declared[i]);
                if (type.id() == any_id && at<uint8_t>(type.info, 8)) simple.args.at(i) = type;
            }
        }
        ResolveInput input{args, bound.get(), &expr.children()};
        scalar.resolve(input);
        if (!valid() || !expr.arguments_unchanged())
            throw std::runtime_error("scalar resolve changed its arguments, result type or properties");
        for (size_t i = 0; i < incoming.size(); ++i) {
            auto &target = simple.args[i];
            target = parameter_target(target);
            if (has_any(target)) target = bind_any(target, incoming[i]);
            if (target == incoming[i]) continue;
            Module schema;
            read_type(schema, &target);
            if (has_alias(target) || has_alias(incoming[i]) || !target.alias().empty())
                throw std::runtime_error("unsupported C++ scalar alias cast");
            expr.cast_argument(i, target, cast_argument);
            casts.push_back(i);
        }
    }

    // Traversal binders resolve the CSR and its weight type before execution.
    const bool csr = pgq_csr_function(fn);
    if (csr) attach_pgq_csr(expr, fn, call, !describe);
    Owned bind_data;
    if (scalar.bind) {
        const auto resolved = simple.args;
        BindInput input{args, bound.get(), nullptr};
        bind_data = scalar.bind(input);
        bound_count = simple.args.size();
        if (!valid() || bound_count > resolved.size() ||
            !std::equal(simple.args.begin(), simple.args.end(), resolved.begin()) ||
            !expr.accept_removed_constants(bound_count))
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
    auto &result = signature.logical_result;
    Owned replacement;
    std::optional<Literals> original;
    std::optional<TemporalPredicate> range;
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
            if (dynamic && (result.id() < any_id || has_any(result))) {
                result = expression_type(replacement.get());
                if (auto *op = division_rewrite(replacement.get(), expr)) {
                    if (!describe || !casts.empty() || arguments.packed || call.argc != 2 ||
                        (arguments.mapped && arguments.present != 3))
                        throw std::runtime_error("unsupported C++ scalar operator operands");
                    return describe_result(call, result, op);
                }
            }
            if (!(expression_type(replacement.get()) == result))
                throw std::runtime_error("scalar replacement type mismatch");
            constant = constant_value(replacement.get());
            if (constant) {
                if (!(constant->type == result)) throw std::runtime_error("scalar replacement type mismatch");
            } else if (at<uint8_t>(replacement.get(), 9) == 30 && result.id() == 10 &&
                       call.argc == 2 && resolved.size() == 2 && casts.empty() && !arguments.packed &&
                       (!arguments.mapped || arguments.present == 3) && resolved[1].id() == 25 && (resolved[0].id() == 19 || resolved[0].id() == 20 ||
                       resolved[0].id() == 32 || resolved[0].id() == 33)) {
                original.emplace(module, fn, binding);
                range.emplace(TemporalPredicate{nullptr, {}, {}, simple.args, *original, fn});
                if (!range->accept(replacement.get()) || !range->low || !range->high || !range->residual)
                    throw std::runtime_error("unsupported C++ temporal predicate replacement");
            } else {
                reference = reference_index(replacement.get());
                if (reference >= resolved.size() || !(resolved[reference] == result))
                    throw std::runtime_error("invalid scalar replacement reference");
            }
        }
    }
    if (!replacement && !scalar.execute) throw std::runtime_error("missing scalar execution callback");
    if (describe) return describe_result(call, result);
    if (dynamic) verify_result(module, call, result);
    if (csr) {
        // This package indexes the component input directly and its
        // ternary edge executor collapses three constants to one insert.
        // Keep literal expressions for bind, then expand the affected lane.
        if (fn.name == "weakly_connected_component") arguments.constants &= ~(UINT64_C(1) << 1);
        if (fn.name == "create_csr_edge" && call.argc == 7) arguments.constants &= ~(UINT64_C(1) << 6);
    }
    Owned local;
    if (!replacement && scalar.init) {
        local = scalar.init(expr.state(), expr.expr(), bind_data.get());
        expr.set_local_state(local.get());
    }

    const std::vector<uint64_t> results{call.out->type};
    const std::vector<LogicalType> logical_results{result};
    // A replacement can discard nullable children. If the callback leaves
    // the original strict function in place, skip NULL rows before dispatch.
    const bool strict = (!replacement || range) && !source.nulls && (fn.desc.flags & IB_CALLED_ON_NULL);
    for (uint64_t offset = 0; offset < call.count;) {
        auto count = std::min<uint64_t>(call.count - offset, 2048);
        if (strict) {
            if (!arguments.valid(call, offset)) {
                call.out->valid[offset++] = 0;
                continue;
            }
            uint64_t n = 1;
            while (n < count && arguments.valid(call, offset + n)) ++n;
            count = n;
        }
        if (constant) {
            Chunk(std::vector<Value>{*constant}, &results, count).copy(call, count, offset);
        } else {
            auto input = arguments.chunk(module, call, incoming, count, offset);
            if (bound_count < incoming.size()) input->truncate(bound_count);
            for (auto i : casts)
                if (i < bound_count && (!replacement || i == reference)) input->cast(i, simple.args[i], cast_argument);
            if (range) {
                Chunk output(module, results, count, &logical_results);
                range->run(call, expr, *input, output, offset, count);
            } else if (replacement) {
                input->project(call, reference, offset, result);
            } else {
                Chunk output(module, results, count, &logical_results);
                scalar.execute(at<duckdb::DataChunk>(input->chunk()), at<duckdb::ExpressionState>(expr.state()),
                               at<duckdb::Vector>(output.vector()));
                output.copy(call, count, offset);
            }
        }
        offset += count;
    }
}
}

// Keep declared names (GetConstant by parameter) separate from expression
// aliases (GetName on the child). Omitted options have no bound child and
// a **kwargs slot expands to one child per supplied field.
void Arguments::label(Expression &expr, const Function &fn, const ib_call &call) const {
    if (!(fn.desc.flags & IB_EXPRESSION_NAMES)) return;
    auto labels = reinterpret_cast<const ib_call_with_names &>(call).expressions;
    if (!labels) throw std::runtime_error("missing C++ expression names");
    at<std::string>(expr.expr(), 16) = labels[call.argc];
    auto &children = expr.children();
    size_t child = 0;
    for (size_t i = 0; i < call.argc; ++i) {
        if (mapped && !supplied(call, present, i) && mapped->option(i)) continue;
        if (packed && i + 1 == call.argc) {
            while (child < children.size()) {
                at<std::string>(children[child], 16) = names.at(child);
                ++child;
            }
        } else {
            at<std::string>(children.at(child), 16) = *labels[i] ? labels[i] : names.at(child);
            ++child;
        }
    }
    if (child != children.size()) throw std::runtime_error("C++ expression name count changed");
}

const std::shared_ptr<const void> &division_definition(bool integral) {
    static const auto real = division(false), whole = division(true);
    return integral ? whole : real;
}

// Cast once into storage shared by the registered and expanded signatures.
// The package owns the original default and can reuse it in other overloads.
const void *cast_default(Function &fn, const Value &source, const LogicalType &target) {
    auto from = source.type.id(), to = target.id();
    auto integral = [](uint8_t id) { return (id >= 10 && id <= 14) || (id >= 28 && id <= 31); };
    Value result;
    if (source.type.has_extension() || target.has_extension() ||
        !source.type.alias().empty() || !target.alias().empty())
        throw std::runtime_error("unsupported C++ parameter default alias cast");
    if (integral(from) && (integral(to) || to == 22 || to == 23 || to == 25)) {
        result = cast_argument(source, target);
    } else if (from == 25) {
        result = literal_value(target, source.bytes());
    } else if (from == enum_id && to == 25) {
        result = literal_value(target, render_scalar(source));
    } else {
        // Delegate fractional rounding, DECIMAL scale and temporal casts to
        // Iceblood. Never concatenate a package value or type alias into SQL.
        if (!option_leaf(source.type, false) && from != 21)
            throw std::runtime_error("unsupported C++ parameter default source");
        if (!supported_option(target) && to != 21)
            throw std::runtime_error("unsupported C++ parameter default target");
        Query query("select cast(? as " + render_literal_type(target) + ")", {source}, false);
        if (query.count() != 1 || query.types.size() != 1 || !(query.types.front() == target))
            throw std::runtime_error("invalid C++ parameter default cast result");
        result = query.value(0, 0);
    }
    if (result.is_null) throw std::runtime_error("invalid NULL from C++ parameter default cast");
    return fn.converted_defaults.emplace_back(std::make_shared<Value>(std::move(result))).get();
}

void register_scalar(Module &module, Function &fn, const void *raw) {
    const auto &scalar = at<Scalar>(raw, layout::properties);
    if (scalar.lambda || std::find(fn.args.begin(), fn.args.end(), IB_LAMBDA) != fn.args.end()) {
        fn.desc.flags |= list_lambda(module, fn, scalar);
        fn.desc.result = IB_ANY;
        return;
    }
    if (!scalar.execute && !scalar.bind && !scalar.resolve && !scalar.bind_expression)
        throw std::runtime_error("missing scalar execution callback");
    const auto declared = result_type(module, fn);
    if (has_template(declared) ||
        ((scalar.resolve || scalar.bind || scalar.bind_expression) && (declared.id() < any_id || has_any(declared)))) {
        fn.desc.result = IB_ANY;
        fn.desc.flags |= IB_RESOLVE_SCALAR;
        if (scalar.bind_expression) fn.desc.flags |= IB_REWRITE_SCALAR;
        fn.desc.init = [](ib_call *call) { return guarded(call, [&] { invoke(*call, true); }); };
    } else {
        fn.desc.result = read_type(module, &declared);
    }
    fn.desc.flags |= IB_CONSTANT_ARGUMENTS;
    if (pgq_csr_function(fn)) {
        // The package erases one constant ID and broadcasts the outcome.
        // Memoize that result across worker batches of the same statement.
        if (fn.name == "delete_csr") fn.desc.flags |= IB_STATEMENT_STABLE | IB_ORDERED;
        else fn.desc.flags |= IB_VOLATILE | IB_ORDERED;
    }
    if (scalar.bind_expression || fn.has_optional()) fn.desc.flags |= IB_CALLED_ON_NULL;
    fn.desc.scalar = [](ib_call *call) { return guarded(call, [&] { invoke(*call, false); }); };
}
}
