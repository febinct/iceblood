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
    forecast_call = 4096, similarity = 8192, yardstick = 16384,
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
        if (rule == "ForecastCallBody <- Expression ForecastOrderBy ForecastOption*") features |= forecast_call;
        if (rule == "SimilarityScoreExpr <- 'SIMILARITY' 'SCORE' PrefixExpression 'AGAINST' PrefixExpression 'USING' SimilarityScoreMetric")
            features |= similarity;
        if (rule == "YardstickMeasureAlias <- Expression 'AS' 'MEASURE' ColIdOrString") features |= yardstick;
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
    bool word(size_t pos) const { return type(pos) == 1 || type(pos) == 5; }
    size_t path(size_t pos) const {
        if (!word(pos)) return pos;
        ++pos;
        while (key(pos) == "." && word(pos + 1)) pos += 2;
        return pos;
    }
    Text qualified(size_t pos, size_t stop) const {
        Text name;
        for (; pos < stop; ++pos) name += tokens[pos].text;
        return name;
    }
    Text identifier(size_t pos, Text suffix = "") const {
        if (!word(pos) && type(pos) != 2) return {};
        auto &name = tokens[pos].text;
        if (name.empty()) return {};
        auto mark = name[0];
        auto quoted = mark == '"' || mark == 39 || mark == '`';
        if (type(pos) == 2 && mark != 39) return {};
        Text result = "\"";
        for (size_t i = quoted; i < name.size() - quoted; ++i) {
            if (quoted && name[i] == mark && name[i + 1] != mark) return {};
            if (quoted && name[i] == mark) ++i;
            if (name[i] == '"') result += '"';
            result += name[i];
        }
        return result + suffix + "\"";
    }
    bool query(size_t pos) const {
        auto first = key(pos);
        return first == "select" || first == "from" || first == "with" || first == "values" || first == "table";
    }
    size_t until(size_t pos, size_t stop, std::initializer_list<std::string_view> words) const {
        unsigned cases = 0;
        for (; pos < stop; ++pos) {
            auto k = key(pos);
            if (!cases && std::find(words.begin(), words.end(), k) != words.end()) break;
            if (k == "case") ++cases;
            if (k == "end" && cases) --cases;
            if (mate[pos] > pos && mate[pos] < stop) pos = mate[pos];
        }
        return pos;
    }
    size_t atom(size_t i) const {
        if (i >= end) return i;
        if (key(i) == "(" || key(i) == "{" || key(i) == "[") return mate[i] + 1;
        if (type(i) == 2 || type(i) == 3) return i + 1;
        if (type(i) != 1 && type(i) != 5) return i;
        auto word = key(i++);
        if (word == "case") {
            auto close = until(i, end, {"end"});
            return close < end ? close + 1 : i - 1;
        }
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

#include "grammar_tick.hpp"
#include "grammar_models.hpp"
#include "grammar_yardstick.hpp"
#include "grammar_similarity.hpp"

inline Reply scenarios(const Input &in) {
    auto n = in.end;
    if (n == 2 && in.key(0) == "show" && in.key(1) == "scenarios") return "SELECT * FROM scenario_list()";
    if (n == 4 && in.key(0) == "preview" && in.key(1) == "merge" && in.key(2) == "scenario" && !in.label(3).empty())
        return "SELECT * FROM scenario_merge_preview(" + in.label(3) + ")";
    if (in.key(0) == "compare" && in.key(1) == "scenarios" && in.key(2) == "(") {
        Text names;
        auto close = in.mate[2];
        for (size_t pos = 3; pos < close; pos += 2) {
            if (in.label(pos).empty() || (pos + 1 != close && in.key(pos + 1) != ",")) return {};
            if (!names.empty()) names += ", ";
            names += in.label(pos);
        }
        if (names.empty() || in.key(close - 1) == "," || in.key(close + 1) != "as" ||
            in.key(close + 2) != "(" || in.mate[close + 2] != n - 1 || !in.query(close + 3)) return {};
        return "SELECT * FROM scenario_compare([" + names + "], " + literal(in.join(close + 3, n - 1)) + ")";
    }
    if (in.key(0) == "in" && in.key(1) == "scenario" && !in.label(2).empty()) {
        size_t pos = 3;
        if (in.key(pos) == "(" && in.mate[pos] == n - 1) { ++pos; --n; }
        if (in.query(pos)) return "SELECT * FROM scenario_eval(" + in.label(2) + ", " + literal(in.join(pos, n)) + ")";
        return {};
    }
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
    if (in.key(pos) == "on" && pos + 1 < n && in.path(pos + 1) == n && n - pos <= 4)
        return "SELECT * FROM scenario_diff(" + args + ", " + literal(in.qualified(pos + 1, n)) + ")";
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
    size_t pos = 3;
    Text db = "''", schema = "''", name = "''", filter;
    if (action == "show" && in.key(pos) == "like" && in.type(pos + 1) == 2) {
        filter = " WHERE \"name\" ILIKE " + in.tokens[pos + 1].text;
        pos += 2;
    }
    if (action == "show" && what == "views") {
        if (pos != in.end) {
            if (in.key(pos++) != "in") return {};
            auto kind = in.key(pos++);
            if (!in.word(pos)) return {};
            if (kind == "database") db = in.label(pos++);
            else if (kind == "schema") {
                schema = in.label(pos++);
                if (in.key(pos) == "." && in.word(pos + 1)) {
                    db = schema;
                    schema = in.label(pos + 1);
                    pos += 2;
                }
            } else return {};
            if (pos != in.end) return {};
        }
        return "SELECT * FROM __semantic_view_show_views(" + db + ", " + schema + ")" + filter;
    }
    if (action != "show" && what != "view") return {};
    if (action != "show" || pos != in.end) {
        if (action == "show") {
            if (in.key(pos++) != "in") return {};
            if (in.key(pos) == "semantic" && in.key(pos + 1) == "view") pos += 2;
        }
        if (!in.word(pos)) return {};
        name = in.label(pos++);
        for (unsigned depth = 0; depth < 2 && in.key(pos) == "."; ++depth) {
            if (!in.word(pos + 1)) return {};
            db = schema;
            schema = name;
            name = in.label(pos + 1);
            pos += 2;
        }
    }
    auto args = db + ", " + schema + ", " + name;
    if (action == "show" && what == "dimensions" && in.key(pos) == "for" && in.key(pos + 1) == "metric") {
        pos += 2;
        if (pos == in.end || in.path(pos) != in.end) return {};
        Text members;
        for (; pos < in.end; pos += 2) {
            if (!members.empty()) members += ", ";
            members += in.label(pos);
        }
        return "SELECT * FROM __semantic_view_show_dimensions_for_metric(" + args + ", [" + members + "])" + filter;
    }
    if (pos != in.end) return {};
    args += ")" + filter;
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
           prev == "qualify" || prev == "by" || prev == "=" || prev == "||" || prev == "+" || prev == "-" ||
           prev == ">" || prev == "<" || prev == ">=" || prev == "<=" || prev == "<>" || prev == "!=" || prev == "distinct" || prev == "(" || prev == "[" || prev == ",";
}

inline Reply predicate(const Input &in, unsigned features, size_t start, size_t &next) {
    auto pos = in.atom(start);
    if (pos == start) return {};
    auto left_end = pos;
    auto op = in.key(pos++);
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
    auto pos = in.until(start + 3, in.end, {"when"});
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
        auto end = in.until(pos, in.end, {"when", "else", "end"});
        if (end == pos) return {};
        branches.push_back({std::move(test), in.join(pos, end), std::move(threshold)});
        pos = end;
    }
    if (branches.empty()) return {};
    Text otherwise = "'unmatched'";
    if (in.key(pos) == "else") {
        auto end = in.until(++pos, in.end, {"end"});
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

#include "grammar_decide.hpp"

// A grammar can accept a query as a SELECT atom. Only replace a whole
// parenthesized atom, never an arbitrary prefix of a longer statement.
inline Reply statement(unsigned features, const Input &in) {
    if (features & decide_sql) return Decide{in}.statement();
    if (features & scenario) {
        if (auto sql = scenarios(in)) return sql;
    }
    if (features & semantic) {
        if (auto sql = metadata(in)) return sql;
    }
    if (features & similarity) {
        if (auto sql = Similarity{in, 0}.statement()) return sql;
    }
    if (features & estimate) {
        size_t skip = in.key(0) == "estimate" ? 1 : in.key(0) == "explain" && in.key(1) == "rvbbit" ? 2 : 0;
        if (skip && in.query(skip)) return "SELECT * FROM rvbbit.explain_cost(" + literal(in.join(skip, in.end)) + ")";
    }
    return {};
}

inline Reply table_clause(const Input &in, unsigned features, size_t start, size_t &next) {
    auto source = in.atom(start);
    if (source == start) return {};
    auto pos = source;
    auto clause = [](const Text &key) { return key == "decide" || key == "timestral_forecast" || key == "at"; };
    if (in.key(pos) == "as") {
        if (!in.word(pos + 1)) return {};
        pos += 2;
    } else if (in.word(pos) && !clause(in.key(pos))) ++pos;
    if (in.key(pos) == "(" && pos != source) pos = in.mate[pos] + 1;
    auto op = in.key(pos);
    if (!clause(op) || in.key(pos + 1) != "(") return {};
    auto end = in.mate[pos + 1];
    next = end + 1;
    if (op == "decide" && (features & (amox | onnx))) return decide_table(in, start, pos + 2, end, features & amox);
    if (op == "timestral_forecast" && (features & forecast_call)) return forecast(in, start, pos + 2, end, true);
    if (op != "at" || !(features & scenario) || in.key(pos + 2) != "scenario" ||
        in.key(pos + 3) != "=>" || pos + 4 >= end || in.path(start) != source) return {};
    auto sql = "scenario_table(" + literal(in.qualified(start, source)) + ", " + in.join(pos + 4, end) + ")";
    if (source != pos) return sql + " " + in.join(source, pos);
    if (in.key(next) == "as" || in.type(next) == 5) return sql;
    return sql + " AS " + in.tokens[source - 1].text;
}

inline Reply lower(unsigned features, const Tokens &tokens) {
    if (!features) return {};
    Input in(tokens);
    if (!in.end) return {};
    if (features & interval) {
        if (auto sql = tick(in)) return sql;
    }
    if (auto sql = statement(features, in)) return sql;
    Text out;
    size_t copied = 0;
    for (size_t i = 1; i < in.end; ++i) {
        auto word = in.key(i);
        size_t next = i;
        Reply replacement;
        if (word == "(" && (in.key(i + 1) == "show" || in.key(i + 1) == "describe" || in.key(i + 1) == "desc" ||
                            in.key(i + 1) == "compare" || in.key(i + 1) == "in" || in.key(i + 1) == "diff" ||
                            in.key(i + 1) == "preview" || in.key(i + 1) == "decide" || in.key(i + 1) == "similarity")) {
            Tokens inner(tokens.begin() + i + 1, tokens.begin() + in.mate[i]);
            if (auto sql = statement(features, Input(inner))) {
                replacement = "(" + *sql + ")";
                next = in.mate[i] + 1;
            }
        }
        if (!replacement && (features & (amox | onnx | forecast_call | scenario)) &&
            (in.key(i - 1) == "from" || in.key(i - 1) == "join"))
            replacement = table_clause(in, features, i, next);
        if (!replacement && expression_start(in, i)) {
            if ((features & similarity) && word == "similarity") {
                Similarity parser{in, i + 1};
                replacement = parser.scalar();
                next = parser.pos;
            } else if ((features & forecast_call) && word == "timestral_forecast" && in.key(i + 1) == "(") {
                next = in.mate[i + 1] + 1;
                replacement = forecast(in, i, i + 2, next - 1, false);
            } else if (word == "semantic" && (features & semantic_case)) replacement = classify(in, i, next);
            else if (word == "decide" && (features & decision) && in.type(i + 1) == 5 && in.key(i + 2) == "for") {
                next = in.until(i + 3, in.end, {",", ")", "]", "as", "from", "where", "group", "order", "having",
                                                    "qualify", "limit", "union", "except", "intersect", "then", "else", "end"});
                if (next > i + 3) replacement = "rvbbit.run_tree(" + in.label(i + 1) + ", " + in.join(i + 3, next) + ")";
            } else if ((features & amox) && (word == "amox_yes_no" || word == "amox_choose"))
                replacement = decide_call(in, i, next, true, word == "amox_choose");
            else if ((features & onnx) && (word == "decision_yes_no" || word == "decision_choose"))
                replacement = decide_call(in, i, next, false, word == "decision_choose");
            else if (features & (predicates | relations)) replacement = predicate(in, features, i, next);
        }
        if (!replacement) continue;
        out += in.join(copied, i) + " " + *replacement + " ";
        copied = next;
        i = next - 1;
    }
    if (!copied) return {};
    return out + in.join(copied, in.end);
}
}
