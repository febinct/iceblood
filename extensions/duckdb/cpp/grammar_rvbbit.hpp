#pragma once

inline Text semantic_fragment(const Input &, unsigned, size_t, size_t, unsigned);

inline Reply predicate(const Input &in, unsigned features, size_t start, size_t &next, unsigned depth) {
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
    auto arguments = semantic_fragment(in, features, start, left_end, depth) + ", " +
                     semantic_fragment(in, features, pos, next, depth);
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

inline Reply classify(const Input &in, unsigned features, size_t start, size_t &next, unsigned depth) {
    if (in.key(start + 1) != "case" || in.key(start + 2) != "on") return {};
    auto pos = in.until(start + 3, in.end, {"when"});
    if (pos == start + 3) return {};
    auto state = semantic_fragment(in, features, start + 3, pos, depth);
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
        branches.push_back({std::move(test), semantic_fragment(in, features, pos, end, depth), std::move(threshold)});
        pos = end;
    }
    if (branches.empty()) return {};
    Text otherwise = "'unmatched'";
    if (in.key(pos) == "else") {
        auto end = in.until(++pos, in.end, {"end"});
        if (end == pos) return {};
        otherwise = semantic_fragment(in, features, pos, end, depth);
        pos = end;
    }
    if (in.key(pos) != "end") return {};
    next = pos + 1;
    Text tree = "rvbbit.leaf(" + otherwise + ")";
    for (auto i = branches.rbegin(); i != branches.rend(); ++i)
        tree = "rvbbit.branch(" + i->test + ", rvbbit.leaf(" + i->result + "), " + tree + ", " + i->threshold + ")";
    return "struct_extract(rvbbit.decision_tree(" + state + ", " + tree + "), 'label')";
}

inline Reply semantic_expression(const Input &in, unsigned features, size_t i, size_t &next, unsigned depth) {
    auto word = in.key(i);
    if (word == "semantic" && (features & semantic_case)) return classify(in, features, i, next, depth);
    if (word == "decide" && (features & decision) && in.type(i + 1) == 5 && in.key(i + 2) == "for") {
        next = in.until(i + 3, in.end, {",", ")", "]", "as", "from", "where", "group", "order", "having",
                                       "qualify", "limit", "union", "except", "intersect", "then", "else", "end"});
        if (next > i + 3)
            return "rvbbit.run_tree(" + in.label(i + 1) + ", " + semantic_fragment(in, features, i + 3, next, depth) + ")";
        return {};
    }
    if (features & (predicates | relations)) return predicate(in, features, i, next, depth);
    return {};
}

// Transform a child only inside its own expression span. In particular,
// the parent operator must not be visible while parsing its left atom.
inline Text semantic_fragment(const Input &in, unsigned features, size_t start, size_t end, unsigned depth) {
    if (depth >= 32) throw std::runtime_error("semantic expression nesting limit");
    if (end <= start + 1) return in.join(start, end);
    Tokens tokens(in.tokens.begin() + start, in.tokens.begin() + end);
    Input child(tokens);
    if (!child.end) throw std::runtime_error("invalid semantic expression");
    Text result;
    size_t copied = 0;
    for (size_t i = 0; i < child.end; ++i) {
        if (i && !expression_start(child, i)) continue;
        size_t next = i;
        if (auto sql = semantic_expression(child, features, i, next, depth + 1)) {
            if (!result.empty()) result += " ";
            if (i > copied) result += child.join(copied, i) + " ";
            result += *sql;
            copied = next;
            i = next - 1;
        }
    }
    if (!result.empty() && copied < child.end) result += " ";
    return result + child.join(copied, child.end);
}
