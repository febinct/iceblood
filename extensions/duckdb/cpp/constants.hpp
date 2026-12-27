#pragma once
#include "types.hpp"

namespace ibcpp {
// The host marks literals at compilation. Equal values in a callback batch
// (including a singleton) say nothing about whether an expression is constant.
class Literals {
    std::vector<bool> literal;
    std::vector<Value> values;
public:
    Literals(const Module &, const Function &, const ib_call &);
    void replace(size_t i, Value v) { values.at(i) = std::move(v); }
    const Value *get(size_t i) const { return i < values.size() && literal[i] ? &values[i] : nullptr; }
};

bool parser_keyword(const std::string &lower);
bool equal_literal(const Value &, const Value &);
bool same_literal(const Value &, const Value &);
std::string render_literal_type(const LogicalType &);
// Scalar VARCHAR representation, without SQL quotes or type suffixes.
std::string render_scalar(const Value &);
std::string render_literal(const Value &, bool exact_decimals = false);
}
