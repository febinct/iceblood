#pragma once

// semantic_layer's grammar owns the serialization of its definitions. Its
// public parser returns one row per statement. Accept exactly one non-null
// SQL string and let the normal host parser enforce the single-query rule.
struct GrammarScan {
    Function &fn;
    alignas(16) void *cursor = nullptr;
    char error[IB_ERROR_SIZE]{};
    bool opened = false;

    explicit GrammarScan(Function &fn) : fn(fn) {}
    ~GrammarScan() {
        if (opened) close();
    }
    bool close() {
        opened = false;
        ib_call call{0, 0, nullptr, nullptr, &cursor, nullptr, &fn, error, nullptr, nullptr};
        return fn.desc.destroy(&call);
    }
    std::string run(const std::string &sql) {
        ib_string input{sql.data(), sql.size()};
        uint8_t given = 1;
        ib_vector arg{IB_VARCHAR, &input, &given};
        ib_table_schema schema{};
        uint64_t present = 1;
        ib_call_with_types frame{};
        frame.present = present;
        frame.base = {1, 1, &arg, reinterpret_cast<ib_vector *>(&schema), &cursor, &present, &fn, error, nullptr, nullptr};
        if (!fn.desc.init(&frame.base)) throw std::runtime_error(error);
        opened = true;
        if (schema.count != 1 || !schema.columns || schema.columns[0].type != IB_VARCHAR)
            throw std::runtime_error("expected one SQL column from " + fn.name);
        ib_string result{};
        uint8_t valid = 0;
        ib_vector out{IB_VARCHAR, &result, &valid};
        auto fetch = [&]() {
            ib_call call{1, 0, nullptr, &out, &cursor, nullptr, &fn, error, nullptr, nullptr};
            if (!fn.desc.update(&call)) throw std::runtime_error(error);
            return call.count;
        };
        if (fetch() != 1 || !valid || !result.data || !result.size || result.size > (1u << 29) ||
            std::memchr(result.data, 0, result.size))
            throw std::runtime_error("invalid SQL from " + fn.name);
        std::string query(result.data, result.size);
        if (fetch()) throw std::runtime_error("multiple statements from " + fn.name);
        if (!close()) throw std::runtime_error(error);
        return query;
    }
};

Reply semantic_statement(Module &module, const std::vector<Token> &tokens) {
    grammar::Input in(tokens);
    auto function = grammar::semantic_compiler(in);
    if (!function) return {};
    for (auto &fn : module.functions) {
        auto &d = fn->desc;
        if (fn->name == *function && d.kind == IB_TABLE && d.state_size == sizeof(void *) &&
            (d.flags & IB_DYNAMIC_SCHEMA) && !(d.flags & IB_VARIADIC) && d.init && d.update && d.destroy &&
            fn->args.size() == 1 && fn->args.front() == IB_VARCHAR)
            return GrammarScan(*fn).run(in.join(0, in.end));
    }
    throw std::runtime_error("missing semantic view compiler: " + *function);
}
