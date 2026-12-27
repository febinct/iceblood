#pragma once
#include "types.hpp"

namespace ibcpp::expression_node {
// The bind API takes an owning vector of expressions. A scalar call can
// supply typed literals. All remaining arguments are column references.
struct Node {
    uint8_t type, kind;
    std::string alias;
    uint32_t start = UINT32_MAX, length = 0;
    LogicalType result;
    void *stats = nullptr;

    Node(uint8_t type, uint8_t kind, LogicalType result) : type(type), kind(kind), result(result) {}
    virtual ~Node() = default;
    virtual bool aggregate() const { return false; }
    virtual bool window() const { return false; }
    virtual bool subquery() const { return false; }
    virtual bool scalar() const { return false; }
    virtual bool parameter() const { return false; }
    virtual std::string name() const { return alias.empty() ? render() : alias; }
    virtual std::string render() const = 0;
    virtual uint64_t hash() const { return std::hash<std::string>{}(render()); }
    virtual bool equals(const Node &other) const { return this == &other; }
    virtual void verify() const {
        if (!result.info) throw std::runtime_error("untyped extension expression");
    }
    virtual void set_result(LogicalType t) { result = t; }
    virtual bool unstable() const { return false; }
    virtual bool consistent() const { return !unstable(); }
    virtual bool propagates_nulls() const { return true; }
    virtual bool foldable() const { return scalar() && !unstable(); }
    virtual bool can_throw() const { return false; }
};
static_assert(sizeof(Node) == 72);

// RequiresRebind was inserted immediately before Copy in 2.0.1.
struct CurrentNode : Node {
    using Node::Node;
    virtual bool requires_rebind() const { return false; }
};
template<class Base> struct Copyable : Base {
    using Base::Base;
    virtual std::unique_ptr<Node> copy() const = 0;
    virtual void serialize(void *) const { throw std::runtime_error("cannot serialize extension expressions"); }
};
}
