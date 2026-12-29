#pragma once
#include "types.hpp"
#include <algorithm>

namespace ibcpp {
// Compact shape descriptors exist only while decoding the plan. A statement
// may refer to a child type by its own number, independent of graph order.
struct PlanningTypes {
    std::vector<LogicalType> roots;
    std::string schema_text;

    void add_root(const Module &graph, uint64_t descriptor) {
        if (roots.size() >= 1024 || descriptor < IB_NESTED(0) ||
            descriptor - IB_NESTED(0) >= graph.shapes.size())
            throw std::runtime_error("invalid planning type descriptor");
        roots.push_back(make_type(graph, descriptor));
    }
    const LogicalType &lookup(uint64_t tag) const {
        return roots.at(tag - IB_NESTED(0));
    }
    uint64_t find(const LogicalType &type) const {
        auto it = std::find(roots.begin(), roots.end(), type);
        return it == roots.end() ? 0 : ib_nested_type_id(it - roots.begin());
    }
};

// A host descriptor has no executable function pointer. Retain its identity
// through copies of a BoundScalarFunction, including its null handling.
struct PlanningScalarInfo {
    virtual ~PlanningScalarInfo() = default;
    std::string name, suffix;
    bool special = false;
};
}
