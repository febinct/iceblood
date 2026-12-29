#pragma once

// DECIDE's struct keys and Timestral's partition names come from the
// unbound expression. The pre-bind printer quotes every identifier. Keep
// those quotes only where the SQL identifier printer requires them. This
// spelling is a label only, never substituted for the original expression.
inline bool field_quotes(const Text &name) {
    if (name.empty() || (name[0] == '_' && name.size() > 1 && name[1] >= '0' && name[1] <= '9')) return true;
    auto lower = type_key(name);
    for (size_t i = 0; i < lower.size(); ++i) {
        auto c = lower[i];
        if (c != '_' && !(c >= 'a' && c <= 'z') && !(i && c >= '0' && c <= '9')) return true;
    }
    return parser_keyword(lower);
}

inline Text field_identifier(const Text &label) {
    Text result = "\"";
    for (auto ch : label) {
        if (ch == '"') result += ch;
        result += ch;
    }
    return result + '"';
}

inline Text field_name(const Input &in, size_t start, size_t stop, bool partition = false) {
    while (start < stop && in.key(start) == "(" && in.mate[start] + 1 == stop) {
        ++start;
        --stop;
    }
    if (start == stop) return {};
    if (in.path(start) == stop && in.key(start) != "null" && in.key(start) != "true" && in.key(start) != "false")
        return partition ? in.tokens[stop - 1].text : in.identifier(stop - 1);
    auto expr = parsed_expression_name(in.join(start, stop));
    if (!expr || expr->empty()) return {};
    Text result;
    auto &text = *expr;
    for (size_t i = 0; i < text.size();) {
        auto quote = text[i];
        if (quote != '"' && quote != '\'') {
            result += text[i++];
            continue;
        }
        auto begin = i++;
        while (i < text.size()) {
            if (text[i++] != quote) continue;
            if (i == text.size() || text[i] != quote) break;
            ++i;
        }
        if (i - begin < 2 || text[i - 1] != quote) return {};
        auto name = text.substr(begin + 1, i - begin - 2);
        bool type = begin >= 4 && text.compare(begin - 4, 4, " AS ") == 0;
        if (quote == '"' && (!field_quotes(name) || (type && name.find('"') == Text::npos))) result += name;
        else result.append(text, begin, i - begin);
    }
    return field_identifier(result);
}
