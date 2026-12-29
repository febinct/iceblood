#pragma once

// Scenario key maps use logical names: a table in main has no schema
// prefix. Preserve dots inside quoted identifiers and reject a catalog.
inline Text scenario_keys(const Input &in, size_t &pos) {
    if (in.key(pos) != "(") return {};
    auto close = in.mate[pos++];
    Text tables, columns;
    std::map<Text, bool> seen;
    while (pos < close) {
        auto end = in.path(pos);
        if (end == pos || end > pos + 3 || in.key(end) != "(") return {};
        Text name;
        for (; pos < end; ++pos) {
            if (in.key(pos) == ".") continue;
            auto quoted = in.identifier(pos);
            if (quoted.empty()) return {};
            auto value = quoted.substr(1, quoted.size() - 2);
            if (value == "main" && pos + 1 < end) continue;
            if (!name.empty()) name += ".";
            name += value.find_first_of(".\"") == Text::npos ? value : quoted;
        }
        if (!seen.emplace(type_key(name), true).second) return {};
        if (!tables.empty()) { tables += ", "; columns += ", "; }
        tables += literal(name);
        auto stop = in.mate[pos++];
        columns += "[";
        for (;;) {
            if (pos >= stop || in.label(pos).empty()) return {};
            columns += in.label(pos++);
            if (pos == stop) break;
            if (in.key(pos++) != ",") return {};
            columns += ", ";
        }
        columns += "]";
        if (++pos == close) break;
        if (in.key(pos++) != "," || pos == close) return {};
    }
    if (tables.empty()) return {};
    ++pos;
    return "map([" + tables + "], [" + columns + "])";
}

// Only top-level lifecycle statements can request a registry change.
// ATTACH, OVER and MERGE need writable catalogs outside this worker.
inline Reply scenario_lifecycle(const Input &in) {
    auto action = in.key(0);
    bool materialized = action == "create" && in.key(1) == "materialized";
    size_t pos = materialized ? 2 : 1;
    if (in.key(pos++) != "scenario") return {};
    bool exists = action == "drop" && in.key(pos) == "if" && in.key(pos + 1) == "exists";
    if (exists) pos += 2;
    auto args = in.label(pos++);
    if (args.empty()) return {};
    Text keys;
    if (action == "create") {
        Text comment, from;
        while (pos < in.end) {
            auto key = in.key(pos++);
            if (key == "comment" && comment.empty() && in.type(pos) == 2) comment = in.label(pos++);
            else if (key == "from" && from.empty() && !in.label(pos).empty()) from = in.label(pos++);
            else if (key == "with" && keys.empty() && in.key(pos++) == "keys") {
                keys = scenario_keys(in, pos);
                if (keys.empty()) return {};
            } else return {};
        }
        if (!comment.empty()) args += ", " + comment;
        if (materialized) args += ", mode := 'materialized'";
        if (!from.empty()) args += ", from_scenario := " + from;
    } else if (action == "drop") {
        if (exists) args += ", if_exists := true";
    } else {
        bool alter = action == "alter";
        if (alter) action = in.key(pos++);
        if (alter && action == "add" && in.key(pos++) == "keys") {
            action = "refresh";
            keys = scenario_keys(in, pos);
            if (keys.empty()) return {};
        } else if (action != "freeze" && action != "unfreeze") return {};
    }
    if (pos != in.end) return {};
    if (!keys.empty()) args += ", key_columns := " + keys;
    return "SELECT * FROM scenario_" + action + "(" + args + ")";
}

inline Reply scenario_what_if(const Input &in) {
    if (in.key(0) != "what" || in.key(1) != "if" || in.key(2) != "(") return {};
    auto close = in.mate[2], start = close + 1, end = in.end;
    auto dml = in.key(3);
    if (close <= 4 || (dml != "insert" && dml != "update" && dml != "delete")) return {};
    bool compare = in.key(start) == "compare";
    if (compare) {
        if (in.key(++start) != "(" || in.mate[start] != end - 1) return {};
        ++start;
        --end;
    }
    if (!in.query(start)) return {};
    // Both arguments are SQL literals. Only the extension interprets
    // mutations and builds its hypothetical relations.
    return "SELECT * FROM scenario_what_if(" + literal(in.join(3, close)) + ", " +
           literal(in.join(start, end)) + ", compare := " + (compare ? "true" : "false") + ")";
}
