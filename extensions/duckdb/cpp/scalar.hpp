#pragma once
#include "types.hpp"
#include "registration.hpp"

namespace ibcpp {
// Scalar and aggregate bind callbacks receive this same BoundSimpleFunction
// subobject. The unmodified argument and return types follow the definition.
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

    explicit BoundSignature(const Function &fn) : definition(fn.definition) {
        const auto *raw = definition.get();
        simple.path = at<std::vector<std::string>>(raw, 72);
        if (simple.path.empty()) simple.path.emplace_back();
        simple.path.back() = fn.name;
        simple.extra = at<std::string>(raw, 40);
        simple.positional = fn.args.size();
        const auto *params = at<const unsigned char *>(raw, layout::signature);
        for (size_t i = 0; i < fn.args.size(); ++i)
            simple.args.push_back(copy_type(params + layout::parameter_size * i + layout::parameter_type));
        simple.result = copy_type(static_cast<const unsigned char *>(raw) + layout::signature + layout::result);
        logical_args = simple.args;
        logical_result = simple.result;
    }

    bool unchanged() const {
        if (simple.positional != logical_args.size() || !simple.named.empty() ||
            simple.args.size() != logical_args.size() || !(simple.result == logical_result))
            return false;
        for (size_t i = 0; i < logical_args.size(); ++i)
            if (!(simple.args[i] == logical_args[i])) return false;
        return true;
    }
};
static_assert(sizeof(BoundSimple) == 152 && sizeof(BoundSignature) == 200);
}
