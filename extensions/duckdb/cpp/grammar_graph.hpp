#pragma once

#include "grammar_peg.hpp"

namespace ibcpp::grammar {
// The graph parser consumes verbatim source, including comments inside
// the match. Use the host's token spellings to exclude the SQL terminator.
inline Reply graph_source(const Input &in, std::string_view source) {
    if (in.end < 2 || in.key(0) != "match" || source.empty()) return {};
    size_t pos = 0, begin = 0;
    for (size_t i = 0; i < in.end; ++i) {
        while (pos < source.size()) {
            if (source.substr(pos, 2) == "--") {
                pos = source.find_first_of("\r\n", pos + 2);
                if (pos == source.npos) return {};
            } else if (source.substr(pos, 2) == "/*") {
                pos += 2;
                unsigned nesting = 1;
                while (nesting) {
                    if (pos >= source.size()) return {};
                    if (source.substr(pos, 2) == "/*") { ++nesting; pos += 2; }
                    else if (source.substr(pos, 2) == "*/") { --nesting; pos += 2; }
                    else ++pos;
                }
            } else if (std::string_view(" \r\n\t\f\v").find(source[pos]) != source.npos) ++pos;
            else break;
        }
        if (!i) begin = pos;
        auto &token = in.tokens[i];
        if (source.substr(pos, token.text.size()) != token.text) return {};
        if (token.type == 4 && token.text.front() == '$')
            throw std::runtime_error("graph parameters require the package parameter parser");
        pos += token.text.size();
    }
    return "SELECT * FROM qw_graph_query(current_setting('qw_selected_graph'), "
           "current_setting('qw_graph_dialect'), " + literal(Text(source.substr(begin, pos - begin))) + ")";
}

// GRAPH_TABLE's binder validates the v1 descriptor against the provider
// query. Only simple property projections can be mapped without an AST.
// Repeated properties share a slot, but retain independent SQL aliases.
struct GraphTable {
    const Input &in;
    peg::Match match;
    std::map<Text, Text> variables, slots;
    Text path, elements, properties, projection, target;

    GraphTable(const Input &in, const peg::Program &program) : in(in), match{program, in} {}

    static Text simple(Text name) {
        if (name.size() > 2 && name.front() == '"' && name.back() == '"') name = name.substr(1, name.size() - 2);
        if (name.empty() || (name.front() >= '0' && name.front() <= '9') ||
            name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != Text::npos)
            throw std::runtime_error("GRAPH_TABLE requires simple graph identifiers");
        return name;
    }

    void element(size_t pos, bool edge) {
        auto variable = simple(in.tokens[pos + 1].text);
        auto canonical = variables.emplace(type_key(variable), variable).first->second;
        auto binding = canonical + ":" + simple(in.tokens[pos + 3].text);
        if (!elements.empty()) elements += ",";
        elements += (edge ? "e:" : "n:") + binding;
        path += edge ? "-[" + binding + "]->" : "(" + binding + ")";
    }

    Text slot(size_t pos) {
        auto name = simple(in.tokens[pos].text);
        auto variable = variables.find(type_key(name));
        if (variable == variables.end()) throw std::runtime_error("Unknown GRAPH_TABLE pattern variable " + name);
        auto property = variable->second + "." + simple(in.tokens[pos + 2].text);
        auto inserted = slots.emplace(property, "qw_col" + std::to_string(slots.size()));
        if (inserted.second) {
            if (!properties.empty()) { properties += ","; projection += ", "; }
            properties += property;
            projection += property + " AS " + inserted.first->second;
        }
        return inserted.first->second;
    }

    Reply lower(size_t start, size_t &end) {
        if (in.key(start + 1) != "(" || in.type(start + 2) != 5 || in.key(start + 3) != "match") return {};
        auto close = in.mate[start + 1];
        size_t pos = start + 4;
        auto first = match.rule("QwPgqVertex", pos);
        if (!first || *first != pos + 5) return {};
        element(pos, false);
        pos = *first;
        while (auto step = match.rule("QwPgqStep", pos)) {
            if (*step != pos + 12) return {};
            element(pos + 1, true);
            element(pos + 7, false);
            pos = *step;
        }
        auto where = pos;
        if (in.key(pos) == "where") pos = in.until(pos + 1, close, {"columns"});
        if (in.key(pos) != "columns" || in.key(pos + 1) != "(" || in.mate[pos + 1] != close - 1) return {};
        auto columns = pos;
        pos += 2;
        while (pos < close - 1) {
            if (!in.word(pos) || in.key(pos + 1) != "." || !in.word(pos + 2)) return {};
            auto field = slot(pos);
            auto alias = in.identifier(pos + 2);
            pos += 3;
            if (in.key(pos) == "as" && in.word(pos + 1)) {
                alias = in.identifier(pos + 1);
                pos += 2;
            }
            if (!target.empty()) target += ", ";
            target += field + " AS " + alias;
            if (pos == close - 1) break;
            if (in.key(pos++) != "," || pos == close - 1) return {};
        }
        if (target.empty()) return {};
        Text filter;
        if (where != columns) {
            // Keep the predicate on the host. Provider prefilters are
            // optional and cannot replace SQL comparison semantics.
            if (columns != where + 6 || !in.word(where + 1) || in.key(where + 2) != "." || !in.word(where + 3) ||
                (in.type(where + 5) != 2 && in.type(where + 5) != 3)) return {};
            auto op = in.key(where + 4);
            if (op != "=" && op != "<>" && op != "!=" && op != ">" && op != "<" && op != ">=" && op != "<=") return {};
            filter = " WHERE " + slot(where + 1) + " " + op + " " + in.tokens[where + 5].text;
        }
        end = close + 1;
        return "(SELECT " + target + " FROM qw_graph_query(" + in.label(start + 2) + ", 'cypher', " +
               literal("MATCH " + path + " RETURN " + projection) + ", pgq := " +
               literal("v1|" + elements + "|" + properties) + ")" + filter + ")";
    }
};

inline Reply graph_tables(const Input &in, const peg::Program &program) {
    Text out;
    size_t copied = 0;
    for (size_t i = 1; i < in.end; ++i) {
        if (in.key(i) != "graph_table" || (in.key(i - 1) != "from" && in.key(i - 1) != "join")) continue;
        size_t next = i;
        auto sql = GraphTable(in, program).lower(i, next);
        if (!sql) return {};
        out += in.join(copied, i) + " " + *sql + " ";
        copied = next;
        i = next - 1;
    }
    if (!copied) return {};
    return out + in.join(copied, in.end);
}
}
