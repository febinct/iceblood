#pragma once
#include "expression_node.hpp"

namespace ibcpp::list_planning {
using Owned = std::unique_ptr<void, Destroy>;
using expression_node::Node;
using expression_node::Copyable;

template<class Base> Owned duplicate(const Owned &expr) {
    if (!expr) throw std::runtime_error("missing lambda body");
    return Owned(at<Copyable<Base>>(expr.get()).copy().release());
}

// BoundReferenceExpression addresses the element chunk, never a table.
template<class Base> struct Reference final : Copyable<Base> {
    uint64_t index;
    Reference(LogicalType type, uint64_t index) : Copyable<Base>(227, 36, type), index(index) {}
    std::string render() const override { return "#" + std::to_string(index); }
    bool equals(const Node &other) const override {
        return other.kind == 36 && other.type == 227 && other.result == this->result &&
               index == at<uint64_t>(&other, sizeof(Node));
    }
    std::unique_ptr<Node> copy() const override {
        auto result = std::make_unique<Reference>(this->result, index);
        result->alias = this->alias;
        return result;
    }
};

struct Body {
    Owned expression;
    std::vector<Owned> captures;
    uint64_t count;
    std::vector<std::string> names;
};

// Both supported releases retain the bound lambda in slot one, and
// transfer its captured expressions to the parent's trailing children.
template<class Base> struct Lambda final : Copyable<Base> {
    Body body;
    Lambda(LogicalType type, Body data) : Copyable<Base>(231, 41, type), body(std::move(data)) {}
    std::string render() const override {
        if (!body.expression) throw std::runtime_error("missing lambda expression");
        std::string text;
        for (const auto &name : body.names) text += (text.empty() ? "lambda " : ", ") + name;
        if (!text.empty()) text += ": ";
        return text + at<Node>(body.expression.get()).render();
    }
    uint64_t hash() const override {
        if (!body.expression) throw std::runtime_error("missing lambda expression");
        return at<Node>(body.expression.get()).hash() * 31 + body.count;
    }
    bool equals(const Node &other) const override {
        if (other.kind != 41 || other.type != 231 || !(other.result == this->result)) return false;
        auto &rhs = at<Body>(&other, sizeof(Node));
        return body.count == rhs.count && body.captures.empty() && rhs.captures.empty() &&
               body.expression && rhs.expression && at<Node>(body.expression.get()).equals(at<Node>(rhs.expression.get()));
    }
    std::unique_ptr<Node> copy() const override {
        if (!body.captures.empty()) throw std::runtime_error("unexpected lambda capture");
        Body data{duplicate<Base>(body.expression), {}, body.count, body.names};
        auto result = std::make_unique<Lambda>(this->result, std::move(data));
        result->alias = this->alias;
        return result;
    }
};

// ListLambdaBindData owns a second expression. An extension may copy the
// call, but any rewrite must leave the two representations in agreement.
template<class Base> struct Binding {
    LogicalType result;
    Owned body;
    bool indexed, initial;

    Binding(LogicalType type, Owned expr, bool indexed, bool initial)
        : result(type), body(std::move(expr)), indexed(indexed), initial(initial) {}
    virtual ~Binding() = default;
    virtual Owned copy() const {
        return Owned(new Binding(result, duplicate<Base>(body), indexed, initial));
    }
    virtual bool equals(const Binding &other) const {
        return at<void *>(this) == at<void *>(&other) && result == other.result && indexed == other.indexed &&
               initial == other.initial && body && other.body && at<Node>(body.get()).equals(at<Node>(other.body.get()));
    }
    virtual bool cacheable() const { return true; }
    virtual const void *expression() const { return body.get(); }
    virtual Owned recover() const {
        return Owned(new Lambda<Base>(lambda_type(), Body{duplicate<Base>(body), {}, indexed ? 2u : 1u, {}}));
    }
    static const Binding &checked(const Owned &data) {
        Binding sample({}, {}, false, false);
        if (!data || at<void *>(data.get()) != at<void *>(&sample))
            throw std::runtime_error("unsupported C++ lambda bind replacement");
        return at<Binding>(data.get());
    }
};

static_assert(sizeof(Reference<Node>) == 80 && sizeof(Lambda<Node>) == 136 && sizeof(Binding<Node>) == 32);
}
