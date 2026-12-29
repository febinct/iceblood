#pragma once

// The public DECIDE compiler accepts SQL containing these marker functions.
// Preserve the surrounding query, including its placeholders. Slot names,
// table names and the list of alternative functions are strings. The
// arguments themselves are expressions and can contain further slots.
struct DecideTemplate {
    const Input &in;
    bool changed = false, has_inline = false;

    struct Invalid {};
    static Text upper(Text text) {
        for (auto &c : text) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        return text;
    }

    Text choices(size_t pos, size_t stop, unsigned depth, bool arguments = false) {
        Text args;
        if (pos == stop && !arguments) throw Invalid{};
        while (pos < stop) {
            auto comma = in.boundary(pos, stop, ",");
            if (pos == comma || comma + 1 == stop) throw Invalid{};
            if (!args.empty()) args += ", ";
            if (arguments && pos + 1 < comma && in.word(pos) &&
                (in.key(pos + 1) == ":=" || in.key(pos + 1) == "=>")) {
                args += "(" + in.tokens[pos].text + " = " + expand(pos + 2, comma, depth + 1) + ")";
            } else args += expand(pos, comma, depth + 1);
            pos = comma + 1;
        }
        return args;
    }

    Text alternatives(size_t pos, size_t stop, bool table) {
        Text names;
        if (pos == stop) throw Invalid{};
        while (pos < stop) {
            auto end = in.path(pos);
            if (end == pos || end > stop || (end < stop && (in.key(end) != "," || end + 1 == stop))) throw Invalid{};
            auto name = in.qualified(pos, end);
            if (!names.empty()) names += table ? ", " : ",";
            names += table ? literal(name) : name;
            pos = end + 1;
        }
        return names;
    }

    Text slot(size_t &pos, size_t stop, bool table, unsigned depth) {
        auto p = pos + 1;
        auto name = in.word(p) ? in.label(p++) : "''";
        auto op = in.key(p);
        if (p >= stop || (op != ":" && op != "[" && op != "(")) return {};
        if (table && op != "[") return {};
        if (op == ":") {
            if (++p >= stop || !in.word(p)) throw Invalid{};
            pos = p + 1;
            return "__anofox_slot_typed(" + name + ", " + upper(in.label(p)) + ")";
        }
        auto end = in.mate[p];
        if (end >= stop) throw Invalid{};
        if (op == "(" && !in.query(p + 1)) {
            // Preserve a plain parameter in expressions such as ? IN (...).
            if (p == pos + 1 || in.key(pos + 1) != "in") throw Invalid{};
            return {};
        }
        pos = end + 1;
        if (op == "(")
            return "__anofox_slot_subquery(" + name + ", (" + expand(p + 1, end, depth + 1) + "))";
        if (table)
            return "__anofox_slot_table(" + name + ", " + alternatives(p + 1, end, true) + ")";
        if (pos < stop && in.key(pos) == "(") {
            auto close = in.mate[pos];
            if (close >= stop) throw Invalid{};
            auto args = choices(pos + 1, close, depth, true);
            pos = close + 1;
            return "__anofox_slot_call(" + name + ", " + literal(alternatives(p + 1, end, false)) +
                   (args.empty() ? "" : ", " + args) + ")";
        }
        if (p + 2 == end && in.key(p + 1) == "*") return "__anofox_slot_wildcard(" + name + ")";
        return "__anofox_slot_expr(" + name + ", " + choices(p + 1, end, depth) + ")";
    }

    Text inline_decide(size_t &pos, size_t stop, unsigned depth) {
        auto p = pos + 1;
        auto kind = in.key(p);
        if (kind == "choice" || kind == "score") ++p;
        else kind = "binary";
        if (p >= stop || in.type(p) != 2) return {};
        auto prompt = in.tokens[p++].text;
        Text state = "NULL", answers = "NULL";
        if (p < stop && in.key(p) == "on") {
            auto end = in.atom(++p);
            if (end <= p || end > stop) throw Invalid{};
            state = expand(p, end, depth + 1);
            p = end;
        }
        if (kind != "binary") {
            if (p >= stop || in.key(p) != "[" || in.mate[p] >= stop) throw Invalid{};
            answers = "list_value(" + choices(p + 1, in.mate[p], depth) + ")";
            p = in.mate[p] + 1;
        }
        auto args = literal(kind) + ", " + prompt + ", " + state + ", " + answers;
        Decide options{in, p};
        if (!options.options(args) || options.pos > stop) throw Invalid{};
        pos = options.pos;
        has_inline = true;
        return "__anofox_inline_decide(" + args + ")";
    }

    bool postfix(size_t pos, size_t stop) const {
        return pos + 1 < stop && in.key(pos + 1) == "?" && in.tokens[pos + 1].adjacent;
    }

    // Bound an expression at this query level. A slot can be named after
    // a keyword, e.g. "?from:DATE". Neither its name nor the type ends
    // the expression. AND? is distinct from the AND in BETWEEN.
    size_t clause_end(size_t pos, size_t stop, bool join = false) const {
        while (pos < stop) {
            pos = in.until(pos, stop, {"?", "and", "select", "from", "where", "group", "having", "window", "qualify",
                                        "order", "limit", "offset", "union", "except", "intersect", "join", "inner",
                                        "outer", "left", "right", "full", "asof", "cross", "semi", "anti"});
            if (pos >= stop) break;
            auto key = in.key(pos);
            if (key == "?") {
                ++pos;
                if (in.word(pos) && (in.key(pos + 1) == "[" || in.key(pos + 1) == ":" || in.key(pos + 1) == "(")) ++pos;
                if (in.key(pos) == ":") pos += 2;
                if (pos > stop) throw Invalid{};
                continue;
            }
            if (key == "and") {
                if (postfix(pos, stop)) break;
            } else if (key == "group" || key == "order") {
                if (in.key(pos + 1) == "by") break;
            } else if (key == "left" || key == "right" || key == "inner" || key == "outer" ||
                       key == "full" || key == "asof" || key == "cross" || key == "semi" || key == "anti") {
                if (join && (in.key(pos + 1) == "join" || in.key(pos + 1) == "outer")) break;
            } else break;
            ++pos;
        }
        return pos;
    }

    Text optional_join(size_t &pos, size_t stop, unsigned depth) {
        auto start = pos + 2;
        // JOIN ?tbl[a,b] is an ordinary join whose right side is a slot.
        if (in.key(start) == "[" || (in.word(start) && in.key(start + 1) == "[")) return {};
        auto qual = in.until(start, stop, {"on", "using", "join", "where", "select"});
        if (qual <= start || qual + 1 >= stop) throw Invalid{};
        auto sql = "JOIN " + expand(start, qual, depth + 1) + " ON ";
        if (in.key(qual) == "on") {
            pos = clause_end(qual + 1, stop, true);
            return sql + "__anofox_opt_join(" + expand(qual + 1, pos, depth + 1) + ")";
        }
        if (in.key(qual) != "using" || in.key(qual + 1) != "(") throw Invalid{};
        auto end = in.mate[qual + 1];
        if (end >= stop || end == qual + 2) throw Invalid{};
        Text keys;
        for (auto k = qual + 2; k < end; k += 2) {
            if (!in.word(k) || k + 2 == end || (k + 1 < end && in.key(k + 1) != ",")) throw Invalid{};
            if (!keys.empty()) keys += ", ";
            keys += in.label(k);
        }
        pos = end + 1;
        return sql + "__anofox_opt_join_using(" + keys + ")";
    }

    Text semantic_join(size_t &pos, size_t stop) {
        auto p = pos + 1;
        // Validate both sources and the literal predicate before treating
        // DECIDE as a keyword. It can also be an ordinary table alias.
        auto source = [&]() -> Text {
            auto start = p;
            Text value;
            if (in.key(p) == "(" && in.query(p + 1)) {
                auto end = in.mate[p];
                if (end >= stop) return {};
                p = end + 1;
                value = literal(in.join(start + 1, end));
            } else {
                p = in.path(p);
                if (p <= start || p > stop) return {};
                value = literal(in.qualified(start, p));
            }
            if (in.key(p) == "as" && in.word(p + 1)) p += 2;
            else if (in.word(p) && (in.key(p + 1) == "decide" || in.key(p + 1) == "on")) ++p;
            return value;
        };
        auto left = source();
        if (left.empty() || p + 2 >= stop || in.key(p) != "decide" || in.key(p + 1) != "join") return {};
        p += 2;
        auto right = source();
        if (right.empty() || p + 1 >= stop || in.key(p) != "on" || in.type(p + 1) != 2) return {};
        auto args = left + ", " + right + ", " + in.tokens[p + 1].text;
        Decide options{in, p + 2};
        if (!options.options(args) || options.pos > stop) throw Invalid{};
        pos = options.pos;
        return "FROM anofox_decide_join(" + args + ")";
    }

    Text predicate(size_t &pos, size_t stop, unsigned depth) {
        auto optional = postfix(pos, stop);
        auto start = pos + (optional ? 2 : 1);
        auto end = clause_end(start, stop);
        auto tail = [&] { return end < stop && in.key(end) == "and" && postfix(end, stop); };
        if (!optional && !tail()) return {};
        // WHERE x OR y AND? z means (x OR y) AND optional(z).
        auto sql = Text("WHERE ") + (optional ? "__anofox_opt_where(" : "(") + expand(start, end, depth + 1) + ")";
        while (tail()) {
            start = end + 2;
            end = clause_end(start, stop);
            sql += " AND __anofox_opt_and(" + expand(start, end, depth + 1) + ")";
        }
        pos = end;
        return sql;
    }

    Text direction(size_t &pos, size_t stop, unsigned depth) {
        auto start = pos;
        auto end_term = in.until(start, stop, {",", "limit", "offset", "union", "except", "intersect"});
        auto marker = end_term;
        for (auto i = start; i < end_term; ++i) {
            if (in.key(i) == "?") marker = i;
            if (in.mate[i] > i && in.mate[i] < end_term) i = in.mate[i];
        }
        if (marker == start || marker == end_term) return {};
        auto p = marker + 1;
        auto name = in.word(p) ? in.label(p++) : "''";
        if (p >= stop || in.key(p) != "[" || in.mate[p] >= stop) return {};
        auto end = in.mate[p];
        Text dirs;
        for (auto i = p + 1; i < end; i += 2) {
            if ((in.key(i) != "asc" && in.key(i) != "desc") || i + 2 == end ||
                (i + 1 < end && in.key(i + 1) != ",")) return {};
            if (!dirs.empty()) dirs += ",";
            dirs += upper(in.key(i));
        }
        if (dirs.empty()) return {};
        auto expr = expand(start, marker, depth + 1);
        pos = end + 1;
        return "__anofox_slot_order(" + name + ", " + literal(dirs) + ", " + expr + ")";
    }

    Text expand(size_t start, size_t stop, unsigned depth = 0) {
        if (start >= stop || stop > in.end || depth > 64) throw Invalid{};
        Text result;
        bool sorting = false;
        size_t term = stop, copied = start;
        for (auto i = start; i < stop;) {
            auto k = in.key(i);
            auto next = i;
            Text sql;
            if (k == "order" && in.key(i + 1) == "by") {
                sorting = true;
                term = i + 2;
            } else if (sorting && k == ",") term = i + 1;
            else if (k == "limit" || k == "offset" || k == "union" || k == "except" || k == "intersect")
                sorting = false;
            if (sorting && i == term) sql = direction(next, stop, depth);
            if (!sql.empty()) {
                term = stop;
            } else if (k == "?") {
                bool table = i > start && (in.key(i - 1) == "from" || in.key(i - 1) == "join");
                sql = slot(next, stop, table, depth);
            } else if (k == "decide") sql = inline_decide(next, stop, depth);
            else if (k == "from") sql = semantic_join(next, stop);
            else if (k == "join" && in.key(i + 1) == "?") sql = optional_join(next, stop, depth);
            else if (k == "where") sql = predicate(next, stop, depth);
            else if (k == "limit" && postfix(i, stop)) {
                next = clause_end(i + 2, stop);
                sql = "LIMIT __anofox_opt_limit(" + expand(i + 2, next, depth + 1) + ")";
            } else if (k == "(" || k == "[" || k == "{") {
                auto end = in.mate[i];
                if (end >= stop) throw Invalid{};
                if (in.key(i + 1) == "decide" && i > start && (in.key(i - 1) == "from" || in.key(i - 1) == "join")) {
                    // The outer grammar handles parenthesized SELECT atoms.
                    throw Invalid{};
                }
                if (i + 1 < end) {
                    auto inner = expand(i + 1, end, depth + 1);
                    if (inner != in.join(i + 1, end)) sql = k + inner + in.key(end);
                }
                next = end + 1;
            }
            if (sql.empty()) {
                i = next > i ? next : i + 1;
                continue;
            }
            if (next <= i || next > stop) throw Invalid{};
            changed = true;
            if (i > copied) result += in.join(copied, i) + " ";
            result += sql;
            if (next < stop) result += " ";
            copied = i = next;
        }
        return result + in.join(copied, stop);
    }
};
