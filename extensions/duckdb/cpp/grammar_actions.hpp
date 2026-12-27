#pragma once
#include "aliases.hpp"
#include <algorithm>
#include <optional>
#include <string_view>

// Lower the read-only productions whose transform has a SQL equivalent.
// Match the declared recipe, not a prefix in the user's SQL. In particular,
// no DDL, raw extension statement, MCP invocation or private PEG object is
// synthesized by this path.
namespace ibcpp::grammar {
using Text = std::string;
using Reply = std::optional<Text>;
struct Token { Text text; int type; };
using Tokens = std::vector<Token>;

enum Feature : unsigned {
    interval = 1, predicates = 2, relations = 4, decision = 8, semantic_case = 16, estimate = 32,
    scenario = 64, semantic = 128, dax = 256, amox = 512, onnx = 1024, decide_sql = 2048,
};

template<class Changes> unsigned recognize(const Changes &changes, const Text &name) {
    unsigned features = 0;
    for (auto &c : changes) {
        if (c.kind == 6 && c.name == "InContainsExpression" && c.transform && type_key(name) == "tick")
            features |= interval;
        if (c.kind != 0 && c.kind != 5) continue; // ADD_RULE or REPLACE_RULE
        auto &rule = c.definition;
        if (rule == "RvbbitMeansExpr <- RvbbitAtom Identifier StringLiteral RvbbitAboveOpt?") features |= predicates;
        if (rule == "RvbbitRelationExpr <- RvbbitAtom Identifier RvbbitAtom") features |= relations;
        if (rule == "RvbbitDecideExpr <- 'DECIDE' Identifier 'FOR' Expression") features |= decision;
        if (rule == "RvbbitSemanticCase <- 'SEMANTIC' 'CASE' 'ON' Expression RvbbitWhen+ RvbbitElse? 'END'")
            features |= semantic_case;
        if (rule == "RvbbitEstimate <- 'ESTIMATE' Statement") features |= estimate;
        if (rule == "ShowScenarios <- 'SHOW' 'SCENARIOS'") features |= scenario;
        if (rule == "ShowSemanticStmt <- 'SHOW' 'SEMANTIC' SemanticShowTarget") features |= semantic;
        if (rule == "DaxSqlShowStmt <- 'SHOW' 'SEMANTIC' DaxSqlShowTarget") features |= dax;
        if (rule == "AmoxDecideYesNoCallBody <- Expression AmoxDecideGiven") features |= amox;
        if (rule == "DecideYesNoCallBody <- Expression DecideGiven") features |= onnx;
    }
    return features;
}

inline Text literal(const Text &value) {
    Text out = "'";
    for (char c : value) {
        if (c == '\'') out += c;
        out += c;
    }
    return out + "'";
}

// Statements arrive as typed, unmodified host tokens. Keep literal and
// quoted identifier spellings intact. Only keyword tests fold case.
struct Input {
    const Tokens &tokens;
    size_t end;
    std::vector<size_t> mate;
    explicit Input(const Tokens &tokens) : tokens(tokens), end(tokens.size()), mate(end, end) {
        if (end && tokens.back().type == 7) --end;
        std::vector<size_t> stack;
        for (size_t i = 0; i < end; ++i) {
            auto &word = tokens[i].text;
            if (tokens[i].type == 7) { end = 0; break; }
            if (word == "(" || word == "[" || word == "{") stack.push_back(i);
            if (word == ")" || word == "]" || word == "}") {
                if (stack.empty() || tokens[stack.back()].text != (word == ")" ? "(" : word == "]" ? "[" : "{")) {
                    end = 0;
                    break;
                }
                mate[i] = stack.back();
                mate[stack.back()] = i;
                stack.pop_back();
            }
        }
        if (!stack.empty()) end = 0;
    }
    int type(size_t i) const { return i < end ? tokens[i].type : 0; }
    Text key(size_t i) const { return i < end ? type_key(tokens[i].text) : ""; }
    Text join(size_t a, size_t b) const {
        Text out;
        for (; a < b; ++a) {
            if (!out.empty()) out += ' ';
            out += tokens[a].text;
        }
        return out;
    }
    Text label(size_t i) const {
        if (type(i) == 2) return tokens[i].text;
        if (type(i) != 1 && type(i) != 5) return {};
        auto value = tokens[i].text;
        if (value.front() == '"') {
            value = value.substr(1, value.size() - 2);
            for (size_t p = 0; (p = value.find("\"\"", p)) != value.npos; ++p) value.erase(p, 1);
        }
        return literal(value);
    }
    size_t atom(size_t i) const {
        if (i >= end) return i;
        if (key(i) == "(" || key(i) == "{" || key(i) == "[") return mate[i] + 1;
        if (type(i) == 2 || type(i) == 3) return i + 1;
        if (type(i) != 1 && type(i) != 5) return i;
        auto word = key(i++);
        if ((word == "timestamp" || word == "timestamptz" || word == "timestamp_ns" ||
             word == "date" || word == "interval") && type(i) == 2) return i + 1;
        while (key(i) == "." && (type(i + 1) == 5 || type(i + 1) == 1)) i += 2;
        if (key(i) == "(") i = mate[i] + 1;
        return i;
    }
    size_t boundary(size_t start, size_t stop, std::string_view delimiter) const {
        for (auto i = start; i < stop; ++i) {
            if (key(i) == delimiter) return i;
            if (mate[i] > i && mate[i] < stop) i = mate[i];
        }
        return stop;
    }
};

inline Reply scenarios(const Input &in) {
    auto n = in.end;
    if (n == 2 && in.key(0) == "show" && in.key(1) == "scenarios") return "SELECT * FROM scenario_list()";
    if (n == 4 && in.key(0) == "preview" && in.key(1) == "merge" && in.key(2) == "scenario" && !in.label(3).empty())
        return "SELECT * FROM scenario_merge_preview(" + in.label(3) + ")";
    if (in.key(0) != "diff" || in.key(1) != "scenario" || in.label(2).empty()) return {};
    auto args = in.label(2);
    if (n == 3) return "SELECT * FROM scenario_diff_summary(" + args + ")";
    size_t pos = 3;
    if (in.key(pos) == "vs" || in.key(pos) == "to" || in.key(pos) == "against") {
        if (in.label(4).empty()) return {};
        args += ", " + in.label(4);
        pos = 5;
    }
    if (pos + 1 == n && in.key(pos) == "macros") return "SELECT * FROM scenario_diff_macros(" + args + ")";
    if (pos + 2 == n && in.key(pos) == "on" && !in.label(pos + 1).empty())
        return "SELECT * FROM scenario_diff(" + args + ", " + in.label(pos + 1) + ")";
    return {};
}

inline Reply dax_statement(const Tokens &tokens) {
    Input in(tokens);
    for (size_t i = 0; i + 2 < in.end; ++i) {
        if (i && (in.key(0) != "select" || in.key(i - 1) != "(")) continue;
        if (in.key(i + 1) != "semantic") continue;
        auto op = in.key(i);
        if (op == "show" || op == "describe" || op == "desc") return in.join(0, in.end);
    }
    return {};
}

inline Reply metadata(const Input &in) {
    auto action = in.key(0), what = in.key(2);
    if (in.key(1) != "semantic" || (action != "show" && action != "describe" && action != "desc")) return {};
    Text db = "''", schema = "''", name = "''";
    if (action == "show" && what == "views") {
        if (in.end == 6 && in.key(3) == "in" && !in.label(5).empty()) {
            if (in.key(4) == "schema") schema = in.label(5);
            else if (in.key(4) == "database") db = in.label(5);
            else return {};
        } else if (in.end != 3) return {};
        return "SELECT * FROM __semantic_view_show_views(" + db + ", " + schema + ")";
    }
    if (action != "show" && what != "view") return {};
    size_t pos = 3;
    if (action == "show" && in.end != 3) {
        if (in.key(pos++) != "in") return {};
        if (in.key(pos) == "semantic" && in.key(pos + 1) == "view") pos += 2;
    }
    if (pos != in.end || action != "show" || pos != 3) {
        if (in.label(pos).empty()) return {};
        name = in.label(pos++);
        for (unsigned depth = 0; depth < 2 && in.key(pos) == "."; ++depth) {
            if (in.label(pos + 1).empty()) return {};
            db = schema;
            schema = name;
            name = in.label(pos + 1);
            pos += 2;
        }
        if (pos != in.end) return {};
    }
    auto args = db + ", " + schema + ", " + name + ")";
    if (action != "show") return "SELECT * FROM __semantic_view_describe(" + args;
    if (what == "materializations") return "SELECT * FROM __semantic_view_show_materializations(" + args;
    if (what != "metrics" && what != "facts" && what != "dimensions") return {};
    auto kind = what == "metrics" ? "METRIC" : what == "facts" ? "FACT" : "DIMENSION";
    return "SELECT * FROM __semantic_view_show_members(" + literal(kind) + ", " + args;
}

inline bool expression_start(const Input &in, size_t i) {
    if (!i) return false;
    auto prev = in.key(i - 1);
    return prev == "select" || prev == "where" || prev == "and" || prev == "or" || prev == "not" ||
           prev == "on" || prev == "when" || prev == "then" || prev == "else" || prev == "having" ||
           prev == "qualify" || prev == "by" || prev == "distinct" || prev == "(" || prev == "[" || prev == ",";
}

inline Reply predicate(const Input &in, unsigned features, size_t start, size_t &next) {
    auto pos = in.atom(start);
    if (pos == start) return {};
    auto left_end = pos;
    bool negate = in.key(pos) == "not";
    if (negate) ++pos;
    auto op = in.key(pos++);
    if (op == "in" && (features & interval) && in.type(pos) == 2) {
        auto after = in.key(pos + 1);
        if (in.type(pos + 1) == 4 && after != ")" && after != "," && after != "]") return {};
        // POSITION(needle IN haystack) is a function argument separator.
        if (start >= 2 && in.key(start - 1) == "(" && in.key(start - 2) == "position") return {};
        next = pos + 1;
        return Text(negate ? "(NOT " : "(") + "tick_in(" + in.join(start, left_end) + ", " + in.join(pos, next) + "))";
    }
    if (negate) return {};
    bool relation = op == "contradicts" || op == "implies" || op == "supports";
    if (relation) {
        if (!(features & relations)) return {};
        next = in.atom(pos);
        if (next == pos) return {};
    } else {
        if (!(features & predicates) || (op != "means" && op != "about" && op != "near") || in.type(pos) != 2) return {};
        next = pos + 1;
    }
    auto arguments = in.join(start, left_end) + ", " + in.join(pos, next);
    if (op == "near") op = "similarity";
    auto sql = "rvbbit." + op + "(" + arguments + ")";
    if (in.key(next) != "above") return sql;
    if (relation) throw std::runtime_error(op + " does not take ABOVE");
    if (in.type(next + 1) != 3) return {};
    auto threshold = in.tokens[next + 1].text;
    next += 2;
    if (op == "means") return "rvbbit.truth(" + arguments + ", " + threshold + ")";
    return "(" + sql + " > " + threshold + ")";
}

inline Reply classify(const Input &in, size_t start, size_t &next) {
    if (in.key(start + 1) != "case" || in.key(start + 2) != "on") return {};
    auto pos = in.atom(start + 3);
    if (pos == start + 3) return {};
    auto state = in.join(start + 3, pos);
    struct Branch { Text test, result, threshold; };
    std::vector<Branch> branches;
    while (in.key(pos) == "when") {
        if (branches.size() >= 64 || in.type(++pos) != 2) return {};
        auto test = in.tokens[pos++].text;
        Text threshold = "0.5";
        if (in.key(pos) == "above") {
            if (in.type(++pos) != 3) return {};
            threshold = in.tokens[pos++].text;
        }
        if (in.key(pos++) != "then") return {};
        auto end = in.atom(pos);
        if (end == pos) return {};
        branches.push_back({std::move(test), in.join(pos, end), std::move(threshold)});
        pos = end;
    }
    if (branches.empty()) return {};
    Text otherwise = "'unmatched'";
    if (in.key(pos) == "else") {
        auto end = in.atom(++pos);
        if (end == pos) return {};
        otherwise = in.join(pos, end);
        pos = end;
    }
    if (in.key(pos) != "end") return {};
    next = pos + 1;
    Text tree = "rvbbit.leaf(" + otherwise + ")";
    for (auto i = branches.rbegin(); i != branches.rend(); ++i)
        tree = "rvbbit.branch(" + i->test + ", rvbbit.leaf(" + i->result + "), " + tree + ", " + i->threshold + ")";
    return "struct_extract(rvbbit.decision_tree(" + state + ", " + tree + "), 'label')";
}

inline Reply decide_call(const Input &in, size_t start, size_t &next, bool use_amox, bool choose) {
    if (in.key(start + 1) != "(") return {};
    auto pos = start + 2, end = in.mate[start + 1];
    auto cut = in.boundary(pos, end, choose ? "among" : "given");
    if (cut == end || cut == pos) return {};
    auto question = in.join(pos, cut);
    Text options;
    pos = cut;
    if (choose) {
        if (in.key(++pos) != "(") return {};
        auto close = in.mate[pos++];
        Text keys, values;
        while (pos < close) {
            auto key = in.label(pos++);
            if (key.empty()) return {};
            auto comma = in.boundary(pos, close, ",");
            if (!keys.empty()) { keys += ", "; values += ", "; }
            keys += key;
            values += comma == pos ? "NULL::VARCHAR" : in.join(pos, comma);
            pos = comma + 1;
        }
        if (keys.empty()) return {};
        options = ", map([" + keys + "], [" + values + "])";
        pos = close + 1;
    }
    if (in.key(pos++) != "given" || pos >= end) return {};
    auto first = pos;
    Text state;
    while (pos < end) {
        auto comma = in.boundary(pos, end, ",");
        if (comma == pos) return {};
        auto as = in.boundary(pos, comma, "as");
        if (as == pos || (as != comma && (as + 2 != comma || in.label(as + 1).empty()))) return {};
        if (pos == first && comma == end) state = in.join(pos, as);
        else {
            if (as == comma || in.type(as + 1) == 2) return {};
            if (!state.empty()) state += ", ";
            state += in.tokens[as + 1].text + " := " + in.join(pos, as);
        }
        if (comma == end) break;
        pos = comma + 1;
        if (pos == end) return {};
    }
    if (pos != first) state = "struct_pack(" + state + ")";
    if (use_amox) state = "amox_state(" + state + ")";
    next = end + 1;
    return in.key(start) + "(" + state + ", " + question + options + ")";
}

// DECIDE SQL asks the package for SQL text. Execution of DECIDE templates
// and the dialect's DDL still require the private compiler.
inline Reply compile_template(const Input &in) {
    if (in.key(0) != "decide" || in.key(1) != "sql") return {};
    if (in.key(2) == "(" && in.mate[2] + 1 == in.end && (in.key(3) == "select" || in.key(3) == "from"))
        return "SELECT * FROM anofox_decide_compile_sql(" + literal(in.join(3, in.end - 1)) + ")";
    if (in.type(2) != 2) return {};
    Text args = in.tokens[2].text;
    size_t pos = 3;
    if (in.key(pos) == "with" && in.key(pos + 1) == "(") {
        auto end = in.mate[pos + 1];
        pos += 2;
        if (pos == end) return {};
        while (pos < end) {
            if ((in.type(pos) != 1 && in.type(pos) != 5) ||
                (in.key(pos + 1) != "=" && in.key(pos + 1) != ":=")) return {};
            auto comma = in.boundary(pos + 2, end, ",");
            if (comma <= pos + 2) return {};
            args += ", " + in.tokens[pos].text + " := " + in.join(pos + 2, comma);
            pos = comma + 1;
        }
    }
    if (pos < in.end && (in.key(pos) == "select" || in.key(pos) == "from"))
        args += ", template := " + literal(in.join(pos, in.end));
    else if (pos != in.end) return {};
    return "SELECT * FROM anofox_decide_sql(" + args + ")";
}

inline Reply lower(unsigned features, const Tokens &tokens) {
    if (!features) return {};
    Input in(tokens);
    if (!in.end) return {};
    if (features & decide_sql) return compile_template(in);
    if (features & scenario) {
        if (auto sql = scenarios(in)) return sql;
    }
    if (features & semantic) {
        if (auto sql = metadata(in)) return sql;
    }
    if (features & estimate) {
        size_t skip = in.key(0) == "estimate" ? 1 : in.key(0) == "explain" && in.key(1) == "rvbbit" ? 2 : 0;
        if (skip && (in.key(skip) == "select" || in.key(skip) == "with" || in.key(skip) == "from"))
            return "SELECT * FROM rvbbit.explain_cost(" + literal(in.join(skip, in.end)) + ")";
    }
    Text out;
    size_t copied = 0;
    for (size_t i = 0; i < in.end; ++i) {
        if (!expression_start(in, i)) continue;
        auto word = in.key(i);
        size_t next = i;
        Reply replacement;
        if (word == "semantic" && (features & semantic_case)) replacement = classify(in, i, next);
        else if (word == "decide" && (features & decision) && in.type(i + 1) == 5 && in.key(i + 2) == "for") {
            next = in.atom(i + 3);
            if (next > i + 3)
                replacement = "rvbbit.run_tree(" + in.label(i + 1) + ", " + in.join(i + 3, next) + ")";
        } else if ((features & amox) && (word == "amox_yes_no" || word == "amox_choose"))
            replacement = decide_call(in, i, next, true, word == "amox_choose");
        else if ((features & onnx) && (word == "decision_yes_no" || word == "decision_choose"))
            replacement = decide_call(in, i, next, false, word == "decision_choose");
        else if (features & (predicates | relations | interval)) replacement = predicate(in, features, i, next);
        if (!replacement) continue;
        out += in.join(copied, i) + " " + *replacement + " ";
        copied = next;
        i = next - 1;
    }
    if (!copied) return {};
    return out + in.join(copied, in.end);
}
}
