#pragma once

// The Yardstick override returns a SELECT over its own query executor.
// Run that query through the same host validation as any other parser
// reply. Do not evaluate expressions, options or a sequence of queries
// to obtain the SQL. A warning-bearing reply must not lose its warning.
template<class Warn> Reply yardstick_query(const Text &sql, Warn warn) {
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
    Text warning;
    if (sql.compare(pos, 2, ", ") == 0) {
        pos += 2;
        warning = quoted();
    }
    if (sql.substr(pos) != ")" || query.empty()) throw std::runtime_error("unsupported Yardstick result");
    if (!warning.empty()) warn(warning);
    return query;
}

inline Reply yardstick_query(const Text &sql) {
    return yardstick_query(sql, [](const Text &message) { throw std::runtime_error("Yardstick warning: " + message); });
}

// The extension checks warnings_as_errors and writes to its configured
// log sink. Also surface the diagnostic when logging is off in the worker.
inline void yardstick_warning(Module &module, const Text &message) {
    for (auto &fn : module.functions) {
        if (fn->name != "yardstick_warning" || fn->desc.kind != IB_SCALAR || fn->desc.result != IB_BOOL ||
            fn->args.size() != 1 || fn->args.front() != IB_VARCHAR || !fn->desc.scalar ||
            (fn->desc.flags & (IB_VARIADIC | IB_EXPRESSION_NAMES))) continue;
        ib_string input{message.data(), message.size()};
        uint64_t result = 0, supplied = 1;
        uint8_t given = 1, valid = 0;
        ib_vector arg{IB_VARCHAR, &input, &given}, out{IB_BOOL, &result, &valid};
        char error[IB_ERROR_SIZE]{};
        ib_call_with_types frame{};
        frame.present = supplied;
        auto &call = frame.base;
        call = {1, 1, &arg, &out, nullptr, &supplied, fn.get(), error, nullptr, nullptr};
        auto status = fn->desc.scalar(&call);
        if (call.release) call.release(call.owner);
        if (!status) throw std::runtime_error(error);
        if (call.count != 1 || !valid || result != 1) throw std::runtime_error("invalid Yardstick warning result");
        std::fprintf(stderr, "Yardstick warning: %s\n", message.c_str());
        return;
    }
    throw std::runtime_error("missing yardstick_warning: " + message);
}
