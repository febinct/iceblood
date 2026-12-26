#include "scalar.hpp"
#include "context.hpp"
#include "vectors.hpp"
#include <algorithm>
#include <functional>

namespace duckdb {
class DataChunk;
struct ExpressionState;
class Vector;
}

namespace ibcpp {
namespace {
// Use the extension's std::function manager for both inline and heap captures.
// Registration retains the definition. Each bound expression owns a copy.
using Execute = std::function<void(duckdb::DataChunk &, duckdb::ExpressionState &, duckdb::Vector &)>;

using Owned = std::unique_ptr<void, Destroy>;
struct BindInput {
    void *client;
    BoundSimple *simple;
    std::vector<void *> *children;
    void *names, *bound, *binder;
};
static_assert(sizeof(Execute) == 32 && sizeof(Owned) == 8 && sizeof(BindInput) == 48);

struct Scalar {
    uint8_t stability, nulls, errors, collation, capture_aliases, expression_names, ordered;
    Execute execute;
    void *select, *resolve;
    Owned (*bind)(BindInput &);
    Owned (*init)(void *, const void *, void *);
    void *statistics, *lambda, *bind_expression, *modified_databases;
    void *other_callbacks[7];
    std::shared_ptr<void> info;
    std::vector<uint8_t> argument_properties;

    void check() const {
        if (capture_aliases || expression_names || ordered)
            throw std::runtime_error("scalar requires expression names or ordered execution");
        if (resolve || lambda || bind_expression || modified_databases)
            throw std::runtime_error("unsupported scalar planning callback");
    }
};
struct BoundScalar {
    Scalar scalar;
    BoundSignature signature;
};
static_assert(sizeof(Scalar) == 200 && sizeof(BoundScalar) == 400);

void execute(ib_call &call) {
    auto &fn = *static_cast<Function *>(call.user);
    auto &module = *fn.module;
    auto &source = at<Scalar>(fn.definition.get(), layout::properties);
    Expression expr(module, fn, call);
    auto destroy = [](BoundScalar *p) { p->~BoundScalar(); };
    std::unique_ptr<BoundScalar, decltype(destroy)> bound(
        new (expr.bound_function()) BoundScalar{source, BoundSignature(fn, call)}, destroy);
    auto &scalar = bound->scalar;
    auto &signature = bound->signature;
    Owned bind_data;
    if (scalar.bind) {
        BindInput input{expr.client(), &signature.simple, &expr.children(), nullptr, bound.get(), nullptr};
        bind_data = scalar.bind(input);
        scalar.check();
        if (!signature.unchanged() || !expr.arguments_unchanged() || scalar.nulls != source.nulls ||
            scalar.stability != source.stability)
            throw std::runtime_error("scalar bind changed its arguments, result type or properties");
        expr.set_bind_info(bind_data.get());
    }
    if (!scalar.execute) throw std::runtime_error("missing scalar execution callback");
    Owned local;
    if (scalar.init) {
        local = scalar.init(expr.state(), expr.expr(), bind_data.get());
        expr.set_local_state(local.get());
    }

    const uint64_t constants = call.other ? at<uint64_t>(call.other) : 0;
    const std::vector<uint64_t> results{fn.desc.result};
    const std::vector<LogicalType> logical_results{signature.logical_result};
    for (uint64_t offset = 0; offset < call.count;) {
        auto count = std::min<uint64_t>(call.count - offset, 2048);
        Chunk input(module, call.args, call.argc, count, offset, constants, &signature.logical_args);
        Chunk output(module, results, count, &logical_results);
        scalar.execute(at<duckdb::DataChunk>(input.chunk()), at<duckdb::ExpressionState>(expr.state()),
                       at<duckdb::Vector>(output.vector()));
        output.copy(call, count, offset);
        offset += count;
    }
}
}

void register_scalar(Module &, Function &fn, const void *raw) {
    const auto &scalar = at<Scalar>(raw, layout::properties);
    scalar.check();
    if (!scalar.execute && !scalar.bind) throw std::runtime_error("missing scalar execution callback");
    fn.desc.flags |= IB_CONSTANT_ARGUMENTS;
    fn.desc.scalar = [](ib_call *call) { return guarded(call, [&] { execute(*call); }); };
}
}
