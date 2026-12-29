#pragma once

#include "grammar_actions.hpp"
#include <functional>
#include <map>
#include <set>

namespace duckdb {
// A cursor borrows the expression only for the call. Long strings point
// into the immutable production, short strings occupy the inline payload.
struct PEGExpression {
    uint8_t type;
    alignas(8) uint32_t size;
    char payload[12]{};
    std::vector<PEGExpression> children;
};
static_assert(sizeof(PEGExpression) == 48 && offsetof(PEGExpression, size) == 8 && offsetof(PEGExpression, children) == 24);
using Cursor = std::function<bool(const PEGExpression &)>;
}

namespace ibcpp::grammar::peg {
enum Kind : uint8_t { literal, reference, call, sequence, choice, optional, plus, star };

struct Node {
    Kind kind;
    Text value;
    std::vector<Node> items;
    explicit Node(Kind kind, Text value = {}) : kind(kind), value(std::move(value)) {}

    duckdb::PEGExpression view() const {
        duckdb::PEGExpression result{kind, uint32_t(value.size()), {}, {}};
        auto ptr = value.data();
        if (value.size() <= 12) std::memcpy(result.payload, ptr, value.size());
        else {
            std::memcpy(result.payload, ptr, 4);
            std::memcpy(result.payload + 4, &ptr, 8);
        }
        for (auto &item : items) result.children.push_back(item.view());
        return result;
    }
};

// Unrecognized PEG operations must never degrade to a partial production.
struct Invalid : std::runtime_error {
    explicit Invalid(const Text &why) : std::runtime_error("invalid extension grammar: " + why) {}
};

struct Reader {
    const Text &source;
    size_t pos = 0;

    char peek() {
        while (pos < source.size()) {
            char c = source[pos];
            if (c == '#') {
                while (pos < source.size() && source[pos] != '\n') ++pos;
            } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos;
            else return c;
        }
        return 0;
    }
    Text name() {
        peek();
        auto first = pos;
        while (pos < source.size()) {
            char c = source[pos];
            if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9')) break;
            ++pos;
        }
        if (first == pos) throw Invalid("expected a rule name");
        return source.substr(first, pos - first);
    }
    Text head() {
        auto result = name();
        peek();
        if (source.compare(pos, 2, "<-")) throw Invalid("expected <-");
        pos += 2;
        return result;
    }
    Node term(unsigned depth) {
        char c = peek();
        if (c == 39) {
            auto first = ++pos;
            auto end = source.find(char(39), first);
            if (end == source.npos || first == end) throw Invalid("invalid literal");
            pos = end + 1;
            return Node(literal, source.substr(first, end - first));
        }
        bool grouped = c == '(';
        Text label = grouped ? "" : name();
        if (!grouped && (pos == source.size() || source[pos] != '(')) return Node(reference, label);
        ++pos;
        Node inner = alternatives(depth + 1);
        if (peek() != ')') throw Invalid("missing )");
        ++pos;
        if (grouped && inner.kind == sequence) return inner;
        Node group(grouped ? sequence : call, label);
        group.items.push_back(std::move(inner));
        return group;
    }
    Node alternatives(unsigned depth) {
        if (depth > 48) throw Invalid("nesting limit");
        Node options(choice);
        for (;;) {
            Node seq(sequence);
            while (peek() && peek() != ')' && peek() != '/') {
                Node item = term(depth);
                char op = peek();
                if (op == '?' || op == '+' || op == '*') {
                    ++pos;
                    Node repeat(op == '?' ? optional : op == '+' ? plus : star);
                    repeat.items.push_back(std::move(item));
                    item = std::move(repeat);
                }
                seq.items.push_back(std::move(item));
            }
            if (seq.items.empty()) throw Invalid("empty alternative");
            if (seq.items.size() == 1) options.items.push_back(std::move(seq.items.front()));
            else options.items.push_back(std::move(seq));
            if (peek() != '/') break;
            ++pos;
        }
        if (options.items.size() == 1) return std::move(options.items.front());
        return options;
    }
    Node read() {
        if (source.size() > 65536) throw Invalid("rule length limit");
        auto result = alternatives(0);
        if (peek() || pos != source.size()) throw Invalid("trailing input");
        return result;
    }
};

struct Program {
    std::map<Text, Node> rules;

    template<class Change> void apply(const Change &change) {
        auto key = type_key(change.name);
        auto found = rules.find(key);
        Reader reader{change.definition};
        if (change.kind == 0 || change.kind == 5) {
            if (type_key(reader.head()) != key) throw Invalid("rule name mismatch");
            if (change.kind == 0 && found != rules.end()) throw Invalid("duplicate rule " + key);
            if (change.kind == 5 && found == rules.end()) throw Invalid("missing rule " + key);
            rules.insert_or_assign(key, reader.read());
            return;
        }
        if (change.kind > 4 || found == rules.end()) throw Invalid("unsupported change to " + key);
        auto &rule = found->second;
        if (rule.kind != choice) {
            if (change.kind > 2) throw Invalid("expected a choice");
            Node options(choice, "/");
            options.items.push_back(std::move(rule));
            rule = std::move(options);
        }
        auto &items = rule.items;
        auto cursor = change.kind == 2 ? items.begin() : items.end();
        if (change.cursor) {
            cursor = std::find_if(items.begin(), items.end(), [&](auto &node) { return change.cursor(node.view()); });
            if (cursor == items.end()) throw Invalid("choice cursor did not match " + key);
            if (change.kind == 1) ++cursor;
        } else if (change.kind > 2) throw Invalid("missing choice cursor");
        if (change.kind == 3) {
            items.erase(cursor);
            if (items.size() == 1) {
                auto single = std::move(items.front());
                rule = std::move(single);
            }
        } else if (change.kind == 4) *cursor = reader.read();
        else items.insert(cursor, reader.read());
    }
};

// Positions are values, so an unsuccessful choice cannot consume part of a
// token span. Bound speculative work even for deeply ambiguous recipes.
struct Match {
    const Program &program;
    const Input &in;
    size_t steps = 100000;
    using End = std::optional<size_t>;

    End rule(const Text &name, size_t pos, unsigned depth = 0) {
        auto key = type_key(name);
        auto it = program.rules.find(key);
        if (it != program.rules.end()) return run(it->second, pos, depth);
        if ((key == "identifier" && in.type(pos) == 5) || (key == "colid" && in.word(pos)) ||
            (key == "stringliteral" && in.type(pos) == 2) || (key == "numberliteral" && in.type(pos) == 3))
            return pos + 1;
        return {};
    }
    End run(const Node &node, size_t pos, unsigned depth) {
        if (depth > 128 || !steps) throw Invalid("match limit");
        --steps;
        switch (node.kind) {
        case literal:
            if (pos < in.end && in.key(pos) == type_key(node.value)) return pos + 1;
            return {};
        case reference: return rule(node.value, pos, depth + 1);
        case sequence:
            for (auto &part : node.items) {
                auto end = run(part, pos, depth + 1);
                if (!end) return {};
                pos = *end;
            }
            return pos;
        case choice:
            for (auto &part : node.items)
                if (auto end = run(part, pos, depth + 1)) return end;
            return {};
        case optional: return run(node.items.front(), pos, depth + 1).value_or(pos);
        case call:
            if (node.value != "List") throw Invalid("unknown grammar function");
            [[fallthrough]];
        case plus:
        case star: {
            auto start = pos;
            for (;;) {
                bool separator = node.kind == call && pos != start;
                if (separator && in.key(pos) != ",") break;
                auto end = run(node.items.front(), pos + separator, depth + 1);
                if (!end) break;
                if (*end <= pos + separator) throw Invalid("empty repetition");
                pos = *end;
            }
            if (pos == start && node.kind != star) return {};
            return pos;
        }
        }
        throw Invalid("unknown operation");
    }
};
}
