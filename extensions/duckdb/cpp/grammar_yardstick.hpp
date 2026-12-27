#pragma once

// The Yardstick override returns a SELECT over its own query executor.
// Run that query through the same host validation as any other parser
// reply. Do not evaluate expressions, options or a sequence of queries
// to obtain the SQL. A warning-bearing reply must not lose its warning.
inline Reply yardstick_query(const Text &sql) {
    constexpr std::string_view head = "select * from yardstick(";
    if (type_key(sql.substr(0, head.size())) != head) return {};
    size_t pos = head.size();
    auto quoted = [&]() -> Text {
        if (pos >= sql.size() || sql[pos++] != 39) throw std::runtime_error("expected quoted Yardstick SQL");
        Text value;
        while (pos < sql.size()) {
            auto c = sql[pos++];
            if (c == 39) {
                if (pos == sql.size() || sql[pos] != 39) return value;
                ++pos;
            }
            value += c;
        }
        throw std::runtime_error("unterminated Yardstick SQL");
    };
    auto query = quoted();
    if (sql.compare(pos, 2, ", ") == 0) {
        pos += 2;
        throw std::runtime_error("Yardstick warning: " + quoted());
    }
    if (sql.substr(pos) != ")" || query.empty()) throw std::runtime_error("unsupported Yardstick result");
    return query;
}
