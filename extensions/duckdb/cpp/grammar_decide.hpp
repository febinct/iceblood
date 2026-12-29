#pragma once

// DECIDE dialect commands hand SQL templates to the package as text.
// The prompt, options and rule expressions stay SQL expressions.
struct Decide {
    const Input &in;
    size_t pos = 1;

    bool take(std::string_view key) {
        if (in.key(pos) != key) return false;
        ++pos;
        return true;
    }

    Text template_sql(size_t start, size_t end);
    Reply query();

    Text source(bool table_only = false) {
        if (!table_only && in.type(pos) == 2) return in.tokens[pos++].text;
        if (!table_only && take("(")) {
            auto start = pos;
            pos = in.mate[pos - 1] + 1;
            if (!in.query(start)) return {};
            return template_sql(start, pos - 1);
        }
        auto start = pos;
        pos = in.path(pos);
        if (pos == start) return {};
        return literal(in.qualified(start, pos));
    }

    bool options(Text &args, bool rule = false) {
        if (rule && in.key(pos) != "(") return true;
        if (!rule && (in.key(pos + 1) != "(" || !take("with"))) return true;
        if (!take("(")) return false;
        auto end = in.mate[pos - 1];
        if (pos == end) return false;
        while (pos < end) {
            auto key = in.identifier(pos++);
            if (key.empty() || (!take("=") && !take(":=")) || pos >= end) return false;
            auto comma = in.boundary(pos, end, ",");
            if (comma == pos || comma + 1 == end) return false;
            args += ", " + key + " := " + in.join(pos, comma);
            pos = comma + 1;
        }
        return true;
    }

    bool entries(Text &args, bool check, bool parts) {
        if (!take("(")) return false;
        auto end = in.mate[pos - 1];
        if (pos == end) return false;
        args += "[";
        do {
            if (!in.word(pos)) return false;
            auto name = in.label(pos++);
            if (args.back() != '[') args += ", ";
            args += "struct_pack(\"name\" := " + name;
            if (check) {
                if (in.type(pos) != 2) return false;
                args += ", \"rule\" := " + in.tokens[pos++].text;
                if (!options(args, true)) return false;
            } else {
                args += ", description := ";
                args += in.type(pos) == 2 ? in.tokens[pos++].text : "''";
                if (parts) {
                    args += ", \"on\" := ";
                    if (take("on")) {
                        if (!take("(") || in.mate[pos - 1] == pos) return false;
                        auto close = in.mate[pos - 1];
                        auto expr = template_sql(pos, close);
                        if (expr.empty()) return false;
                        args += expr;
                        pos = close + 1;
                    } else args += "''";
                }
                if (!take(":") || in.key(pos) != "(") return false;
                auto sql = source();
                if (sql.empty()) return false;
                args += ", \"sql\" := " + sql;
            }
            args += ")";
        } while (take(","));
        args += "]";
        return pos == end && take(")");
    }

    Reply statement() {
        if (in.key(0) != "decide") return query();
        bool check = take("check");
        bool summary = check && take("summary");
        bool map = !check && take("map");
        bool plot = !check && !map && take("plot");
        bool sql = take("sql");
        Text fn, args;
        if (check) {
            if (!take("on") || (args = source()).empty()) return {};
            fn = summary ? "check_summary" : "check";
            Text opts;
            if (!options(opts)) return {};
            if (in.key(pos) == "(") {
                args += ", ";
                if (!entries(args, true, false)) return {};
            }
            args += opts;
        } else if (map) {
            if (!take("from") || (args = source()).empty() || !take("into")) return {};
            auto target = source(true);
            if (target.empty()) return {};
            args += ", " + target;
            if (!options(args)) return {};
            fn = sql ? "map_columns" : "map";
        } else if (sql && !plot && in.key(pos) == "(") {
            if ((args = source()).empty()) return {};
            fn = "compile_sql";
        } else {
            if (in.type(pos) != 2) return {};
            args = in.tokens[pos++].text;
            fn = plot ? (sql ? "plot" : "plot_query") : (sql ? "sql" : "query");
            if (plot && take("from")) {
                auto input = source();
                if (input.empty()) return {};
                args += ", \"source\" := " + input;
            }
            if (!options(args)) return {};
            if (!plot && (in.key(pos) == "parts" || in.key(pos) == "choose")) {
                auto parts = in.key(pos++) == "parts";
                args += parts ? ", parts := " : ", templates := ";
                if (!entries(args, false, parts)) return {};
                if (parts && take("combine")) {
                    if (in.key(pos) != "(") return {};
                    auto query = source();
                    if (query.empty()) return {};
                    args += ", combine := " + query;
                }
            } else if (in.query(pos)) {
                auto text = template_sql(pos, in.end);
                if (text.empty()) return {};
                args += ", template := " + text;
                pos = in.end;
            }
        }
        if (pos != in.end) return {};
        auto query = "SELECT * FROM anofox_decide_" + fn + "(" + args + ")";
        if (sql && check) return "SELECT * FROM anofox_decide_compile_sql(" + literal(query) + ")";
        return query;
    }
};

#include "grammar_slots.hpp"

inline Text Decide::template_sql(size_t start, size_t end) {
    try {
        return literal(DecideTemplate{in}.expand(start, end));
    } catch (const DecideTemplate::Invalid &) {
        return {};
    }
}

inline Reply Decide::query() {
    if (!in.query(0)) return {};
    DecideTemplate compiler{in};
    try {
        auto sql = compiler.expand(0, in.end);
        if (compiler.has_inline) return "SELECT * FROM anofox_decide_compile_query(" + literal(sql) + ")";
        if (compiler.changed) return sql;
    } catch (const DecideTemplate::Invalid &) {
        return {};
    }
    return {};
}
