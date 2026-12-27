#pragma once
#include "types.hpp"
#include "context.hpp"
#include "registration.hpp"

namespace ibcpp {
class Chunk;

// The binder sees the declared argument order, including constant defaults.
// The executor consumes the same order with host vectors for supplied values.
struct Arguments {
    std::unique_ptr<Function> mapped;
    std::vector<std::string> names;
    std::vector<LogicalType> types, input_types;
    std::vector<Value> literals;
    std::vector<std::pair<size_t, LogicalType>> constraints;
    TemplateTypes templates;
    std::vector<const Value *> defaults;
    std::vector<ib_vector> vectors;
    uint64_t constants = 0, present = 0;
    std::vector<uint8_t> present_tail, extra;
    bool packed = false;
    ib_call empty{};

    Arguments(Function &, const ib_call &);
    const ib_call &binding(const ib_call &call) const { return mapped ? empty : call; }
    bool valid(const ib_call &, uint64_t row) const;
    void label(Expression &, const Function &, const ib_call &) const;
    std::unique_ptr<Chunk> chunk(Module &, const ib_call &, const std::vector<LogicalType> &,
                                 uint64_t count, uint64_t offset) const;
};

// Scalar and aggregate bind callbacks receive this same BoundSimpleFunction
// subobject. Resolve ANY before exposing either copy of the argument list.
struct BoundSimple {
    std::vector<std::string> path;
    std::string empty, extra;
    std::vector<LogicalType> args;
    uint64_t positional;
    std::vector<std::string> named;
    LogicalType result;
};
struct BoundSignature {
    BoundSimple simple;
    std::shared_ptr<const void> definition;
    std::vector<LogicalType> logical_args;
    LogicalType logical_result;

    explicit BoundSignature(const Function &fn, const ib_call &call) : definition(fn.definition) {
        const auto *raw = definition.get();
        simple.path = {"system", "main", fn.name};
        simple.extra = at<std::string>(raw, 40);
        simple.positional = (fn.desc.flags & IB_PARAMETERS) ? fn.table.base.positional : fn.args.size();
        for (size_t i = simple.positional; i < fn.args.size(); ++i)
            simple.named.emplace_back(fn.names.at(i));
        for (size_t i = 0; i < fn.args.size(); ++i)
            simple.args.push_back(argument_type(*fn.module, fn, i, call));
        simple.result = result_type(*fn.module, fn);
        logical_args = simple.args;
        logical_result = simple.result;
    }

    void specialize(const Arguments &arguments) {
        if (!has_template(simple.result)) return;
        simple.result = apply_templates(arguments.templates, simple.result);
        logical_result = simple.result;
    }

    bool unchanged(const Function &fn) const {
        if (simple.positional != ((fn.desc.flags & IB_PARAMETERS) ? fn.table.base.positional : logical_args.size()) ||
            simple.named.size() != logical_args.size() - simple.positional ||
            simple.args.size() != logical_args.size() || !(simple.result == logical_result))
            return false;
        for (size_t i = 0; i < simple.named.size(); ++i)
            if (simple.named[i] != fn.names.at(simple.positional + i)) return false;
        for (size_t i = 0; i < logical_args.size(); ++i)
            if (!(simple.args[i] == logical_args[i])) return false;
        return true;
    }
};
static_assert(sizeof(BoundSimple) == 152 && sizeof(BoundSignature) == 200);
}
