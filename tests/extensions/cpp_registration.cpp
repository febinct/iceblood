#include "context.hpp"
#include "registration.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include <cassert>
#include <functional>

namespace duckdb {
class DataChunk;
struct ExpressionState;
class Vector;
}

using namespace ibcpp;

namespace {
using Names = std::vector<std::string>;
using Types = std::vector<LogicalType>;
using Owned = std::unique_ptr<void, Destroy>;
struct Param {
    std::string name;
    LogicalType type;
    std::shared_ptr<Value> value;
    uint8_t kind;
};
struct Option {
    std::string name;
    Names aliases;
    LogicalType type;
};
struct Signature {
    char prefix[40]{};
    std::string extra;
    char path[56]{};
    std::vector<Param> params;
    std::shared_ptr<std::vector<Option>> options;
    LogicalType result;
};
struct Table {
    Signature signature;
    Owned (*bind)(void *, void *, Types &, Names &);
    void *reserved[4]{};
    void (*scan)(void *, void *, void *);
    char other[240]{};
    std::shared_ptr<void> info;
    char scheduling[16]{};
};
static_assert(sizeof(Param) == layout::parameter_size && sizeof(Option) == layout::option_size);
static_assert(offsetof(Option, aliases) == layout::option_aliases && sizeof(Signature) == layout::properties);
static_assert(sizeof(Table) == 496 && offsetof(Table, scan) == 216);

size_t binds;
std::shared_ptr<Table> options(const LogicalType &type) {
    auto table = std::make_shared<Table>();
    auto &s = table->signature;
    s.params = {{"kwargs", {}, {}, layout::kwargs}};
    s.options = std::make_shared<std::vector<Option>>();
    s.options->push_back({"step", {"stride", "delta"}, type});
    table->bind = [](void *, void *input, Types &types, Names &names) {
        ++binds;
        using Named = std::vector<std::pair<std::string, Value>>;
        auto &args = *at<Named *>(input, 8);
        assert(args.size() <= 1);
        if (!args.empty()) {
            assert(args[0].first == "step");
            auto &value = args[0].second;
            assert(!value.is_null && value.data.lo == 42);
        }
        types.push_back(make_type(Module{}, IB_BIGINT));
        names.push_back(args.empty() ? "absent" : args[0].first);
        return Owned{};
    };
    table->scan = [](void *, void *, void *) {};
    return table;
}

void check_options(Module &m) {
    auto type = make_type(m, IB_BIGINT);
    auto invalid = options(type);
    invalid->signature.options->at(0).aliases.push_back("STEP");
    auto missing_bind = options(type);
    missing_bind->bind = nullptr;
    publish(m, layout::table, "typed_options", {invalid, missing_bind, options(type)});
    assert(m.functions.size() == 1);
    auto &fn = *m.functions.front();
    auto &t = *static_cast<ib_table_with_options *>(fn.desc.user);
    assert(fn.desc.argc == 3 && t.base.optional == 7 && t.options == 7);
    assert(!std::strcmp(t.base.names[0], "step") && !std::strcmp(t.base.names[1], "stride"));
    assert(!std::strcmp(t.base.names[2], "delta"));
    uint64_t value = 42;
    for (uint64_t present : {0, 1, 2, 4, 3, 6}) {
        uint8_t valid[3]{};
        ib_vector args[3]{};
        for (unsigned i = 0; i < 3; ++i) {
            valid[i] = (present >> i) & 1;
            args[i] = {IB_BIGINT, &value, &valid[i]};
        }
        ib_table_schema schema{};
        char error[IB_ERROR_SIZE]{};
        ib_call call{};
        call.error = error;
        call.user = t.base.user;
        call.other = &present;
        call.out = reinterpret_cast<ib_vector *>(&schema);
        call.args = args;
        call.argc = 3;
        call.count = 1;
        auto before = binds;
        if (present == 3 || present == 6) {
            assert(!fn.desc.scalar(&call) && std::strstr(error, "duplicate C++ table argument step"));
            assert(binds == before);
        } else {
            assert(fn.desc.scalar(&call) && binds == before + 1);
            assert(schema.count == 1 && !std::strcmp(schema.columns[0].name, present ? "step" : "absent"));
            call.release(call.owner);
        }
    }

    // At capacity aliases must not displace a later canonical option.
    auto full = options(type);
    for (int i = 1; i < IB_MAX_DYNAMIC_ARGS; ++i)
        full->signature.options->push_back({"opt" + std::to_string(i), {}, type});
    publish(m, layout::table, "full_options", {full});
    assert(m.functions.size() == 2);
    auto &last = *m.functions.back();
    assert(last.desc.argc == IB_MAX_DYNAMIC_ARGS && last.table.options == UINT64_MAX);
    assert(!std::strcmp(last.table.base.names[63], "opt63"));
}

struct Scalar {
    Signature signature;
    uint8_t stability = 0, special = 0, flags[6]{};
    std::function<void(duckdb::DataChunk &, duckdb::ExpressionState &, duckdb::Vector &)> execute;
    void *select = nullptr, *resolve = nullptr;
    Owned (*bind)(void *);
    void *other[12]{};
    std::shared_ptr<void> info;
    std::vector<uint8_t> properties;
};
static_assert(sizeof(Scalar) == 376);

size_t executions;
std::shared_ptr<Scalar> add(const LogicalType &type, const LogicalType &second) {
    auto scalar = std::make_shared<Scalar>();
    auto &s = scalar->signature;
    s.params = {{"x", type, std::make_shared<Value>(Value{type, false, {5, 0}}), layout::positional},
                {"y", second, std::make_shared<Value>(Value{type, false, {7, 0}}), layout::standard}};
    s.result = type;
    scalar->bind = [](void *input) {
        auto &children = *at<std::vector<void *> *>(input, 16);
        assert(children.size() == 2);
        if (auto value = constant_value(children[1])) {
            assert(value->type.id() == 14 && (value->is_null || value->data.lo == 7));
        }
        return Owned{};
    };
    scalar->execute = [](duckdb::DataChunk &chunk, duckdb::ExpressionState &, duckdb::Vector &out) {
        ++executions;
        for (uint64_t i = 0; i < at<uint64_t>(&chunk, 24); ++i) {
            auto x = chunk_value(&chunk, 0, i);
            auto y = chunk_value(&chunk, 1, i);
            x.data.lo += y.is_null ? 100 : y.data.lo;
            set_vector_value(&out, i, x);
        }
    };
    return scalar;
}

void check_defaults(Module &m) {
    auto type = make_type(m, IB_BIGINT);
    auto any = make_type(m, IB_ANY);
    publish(m, layout::scalar, "add_defaults", {add(type, any)});
    auto strict = add(type, type);
    strict->signature.params[1].value = std::make_shared<Value>();
    publish(m, layout::scalar, "strict_defaults", {strict});
    auto special = std::make_shared<Scalar>(*strict);
    special->special = 1;
    publish(m, layout::scalar, "special_defaults", {special});
    // The host resolves omitted arguments across both overloads.
    publish(m, layout::scalar, "conflicting_defaults", {add(type, type), add(type, any)});

    constexpr size_t count = 2049;
    std::vector<uint64_t> x(count, 13), y(count, 19), result(count);
    std::vector<uint8_t> valid(count, 1), output(count);
    ib_vector args[] = {{IB_BIGINT, x.data(), valid.data()}, {IB_BIGINT, y.data(), valid.data()}};
    ib_vector out{IB_BIGINT, result.data(), output.data()};
    size_t calls = 0;
    for (auto &fn : m.functions) {
        auto &desc = fn->desc;
        if (desc.kind != IB_SCALAR) continue;
        assert(desc.argc == 2 && (desc.flags & IB_PARAMETERS));
        auto &params = *static_cast<ib_table_with_options *>(desc.user);
        assert(params.base.optional == 3 && params.base.positional == 2);
        assert(!params.base.names[0] && !std::strcmp(params.base.names[1], "y"));
        for (uint64_t present = 0; present < 4; ++present) {
            ib_call_with_types frame{};
            frame.present = present;
            auto &call = frame.base;
            char error[IB_ERROR_SIZE]{};
            call.error = error;
            call.user = params.base.user;
            call.count = count;
            call.args = args;
            call.argc = desc.argc;
            call.out = &out;
            auto before = executions;
            assert(desc.scalar(&call));
            ++calls;
            if (fn->name == "strict_defaults" && !(present & 2)) {
                assert(before == executions && !output.front() && !output.back());
            } else {
                auto second = (present & 2) ? 19 : fn->name == "special_defaults" ? 100 : 7;
                uint64_t expected = ((present & 1) ? 13 : 5) + second;
                assert(executions == before + 2);
                assert(output.front() && output.back() && result.front() == expected && result.back() == expected);
            }
        }
    }
    assert(calls == 20);
}

void check_scalar_options(Module &m) {
    auto type = make_type(m, IB_BIGINT);
    auto fn = add(type, type);
    auto &sig = fn->signature;
    sig.params[1] = {"options", make_type(m, IB_ANY), {}, layout::kwargs};
    sig.options = options(type)->signature.options;
    fn->bind = [](void *input) {
        auto &names = *at<Names *>(input, 24);
        auto &args = *at<std::vector<void *> *>(input, 16);
        assert((names == Names{"x", "step"}));
        assert(constant_value(args[0])->data.lo == 5 && constant_value(args[1])->data.lo == 42);
        return Owned{};
    };
    publish(m, layout::scalar, "scalar_options", {fn});
    auto &desc = m.functions.back()->desc;
    auto &params = *static_cast<ib_table_with_options *>(desc.user);
    assert(desc.argc == 4 && params.options == 14 && params.base.optional == 15);
    uint64_t step = 42, result = 0, constants = 8;
    uint8_t absent = 0, valid = 1, written = 0;
    ib_vector empty{IB_BIGINT, nullptr, &absent};
    ib_vector args[] = {empty, empty, empty, {IB_BIGINT, &step, &valid}};
    ib_vector out{IB_BIGINT, &result, &written};
    ib_call_with_types frame{};
    auto &call = frame.base;
    char error[IB_ERROR_SIZE]{};
    call.error = error;
    call.user = params.base.user;
    call.argc = desc.argc;
    call.count = 1;
    call.args = args;
    call.out = &out;
    call.other = &constants;
    frame.present = 8;
    assert(desc.scalar(&call) && written && result == 47);
    args[1] = args[3];
    frame.present = 10;
    assert(!desc.scalar(&call) && std::strstr(error, "duplicate C++ argument step"));
}

void check_variadic(Module &m) {
    auto type = make_type(m, IB_BIGINT);
    auto any = make_type(m, IB_ANY);
    auto fn = add(type, any);
    fn->signature.params = {{"args", any, {}, layout::varargs}, {"options", any, {}, layout::kwargs}};
    fn->bind = [](void *input) {
        auto &names = *at<Names *>(input, 24);
        assert(names.size() == at<std::vector<void *> *>(input, 16)->size());
        for (auto &name : names) assert(name.empty());
        return Owned{};
    };
    fn->execute = [](duckdb::DataChunk &chunk, duckdb::ExpressionState &, duckdb::Vector &out) {
        auto first = chunk_value(&chunk, 0, 0);
        auto second = chunk_value(&chunk, 1, 0);
        assert(first.type.id() == 14 && second.type.id() == 25 && second.bytes() == "Hello");
        set_vector_value(&out, 0, first);
    };
    auto before = m.functions.size();
    publish(m, layout::scalar, "variadic", {fn});
    assert(m.functions.size() == before + 1);
    auto &desc = m.functions[before]->desc;
    assert(desc.argc == 2 && (desc.flags & IB_VARIADIC) && (desc.flags & IB_PARAMETERS));
    auto &params = *static_cast<ib_table_with_options *>(desc.user);
    assert(params.base.positional == 1 && params.options == 2);
    assert(!std::strcmp(params.base.names[1], "**kwargs"));
    ib_string s{"Hello", 5};
    uint64_t x = 29, y = 0;
    uint8_t valid = 1, written = 0;
    uint8_t absent = 0;
    ib_vector args[] = {{IB_BIGINT, &x, &valid}, {IB_VARCHAR, &s, &valid}, {IB_INTEGER, nullptr, &absent}};
    ib_vector out{IB_BIGINT, &y, &written};
    ib_call_with_types frame{};
    auto &call = frame.base;
    char error[IB_ERROR_SIZE]{};
    call.error = error;
    call.user = params.base.user;
    call.count = 1;
    call.argc = 3;
    frame.present = 3;
    call.args = args;
    call.out = &out;
    assert(desc.scalar(&call) && written && y == x);
    frame.present = 2;
    assert(!desc.scalar(&call) && std::strstr(error, "missing required"));
    frame.present = 8;
    assert(!desc.scalar(&call) && std::strstr(error, "presence mask"));
}
}

int main() {
    for (auto version : {"v2.0.0", "v2.0.1"}) {
        Module m;
        m.name = "registration";
        m.version = version;
        check_options(m);
        check_defaults(m);
        check_scalar_options(m);
        check_variadic(m);
    }
}
