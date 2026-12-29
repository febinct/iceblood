#include "context.hpp"
#include "opaque.hpp"
#include "registration.hpp"
#include "scalar.hpp"
#include "table_callbacks.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include <cassert>
#include <cstdlib>
#include <functional>
#include <optional>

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

    // Aliases stay available even when the canonical names span several words.
    auto full = options(type);
    for (int i = 1; i < 129; ++i)
        full->signature.options->push_back({"opt" + std::to_string(i), {}, type});
    publish(m, layout::table, "full_options", {full});
    assert(m.functions.size() == 2);
    auto &last = *m.functions.back();
    assert(last.desc.argc == 131 && last.table.options == UINT64_MAX && (last.desc.flags & IB_WIDE_ARGS));
    const auto &wide = *static_cast<const ib_wide_parameters *>(last.desc.user);
    assert(!std::strcmp(wide.base.base.names[128], "opt128"));
    assert(!std::strcmp(wide.base.base.names[130], "delta"));
    assert(wide.tail[66] == (IB_OPTIONAL | IB_OPTION));
    uint8_t valid = 1;
    uint64_t present = 0;
    std::vector<ib_vector> args(131);
    std::vector<uint8_t> tail(67);
    tail[66] = IB_SUPPLIED;
    args[130] = {IB_BIGINT, &value, &valid};
    ib_table_schema schema{};
    ib_call_with_arguments frame{};
    frame.tail = tail.data();
    auto &call = frame.base.base.base;
    char error[IB_ERROR_SIZE]{};
    call.error = error;
    call.user = wide.base.base.user;
    call.other = &present;
    call.out = reinterpret_cast<ib_vector *>(&schema);
    call.args = args.data();
    call.argc = args.size();
    call.count = 1;
    assert(last.desc.scalar(&call));
    assert(!std::strcmp(schema.columns[0].name, "step"));
    call.release(call.owner);
    call.release = nullptr;
    args[0] = args[130];
    present = 1;
    assert(!last.desc.scalar(&call) && std::strstr(error, "duplicate C++ table argument step"));
}

// A function can return a pre-bound source that has no direct SQL entry
// point. Its public names need not be the source column names.
struct ScanBind {
    static inline size_t live = 0;
    bool read = false, projects = true;
    ScanBind() { ++live; }
    virtual ~ScanBind() { --live; }
};
struct ScanNode {
    virtual ~ScanNode() = default;
    uint8_t kind = 25;
    std::vector<Owned> children, expressions;
    Types types;
    uint64_t estimate = 0, estimated = 0, table = 0;
    tables::Behavior callbacks{};
    std::byte signature[168]{};
    std::unique_ptr<ScanBind> bind = std::make_unique<ScanBind>();
    std::shared_ptr<void> info;
    Types returned;
    Names names{"ignored", "value"};
    std::byte virtual_columns[56]{};
    std::vector<uint64_t> projection{1};
    std::map<uint64_t, Owned> filters;
    std::vector<Owned> multi_filters;
    std::byte parameters[104]{};
    uint8_t ordinality = 0;
    Types inputs;
    Names input_names;
    std::vector<uint64_t> projected;
    std::string file_filters;
    std::optional<std::vector<Owned>> file_expressions;
    std::optional<uint64_t> total, filtered;
    Owned sample;
    bool pushed = false;
    Owned at_clause;
    std::shared_ptr<void> dynamic;
    std::optional<uint64_t> ordinal;
    Owned row_groups;
    std::vector<uint64_t> partitions;
    std::vector<tables::ColumnIndex> columns;
};
static_assert(sizeof(ScanNode) == 1216);

void check_planned_scan(Module &m) {
    auto source = std::make_shared<Table>();
    at<tables::BindOperator>(source.get(), 192) =
        [](void *, tables::BindInput &input, uint64_t table, Names &names) {
            auto node = std::make_unique<ScanNode>();
            node->table = table;
            node->returned = {make_type(Module{}, IB_INTEGER), make_type(Module{}, IB_BIGINT)};
            node->columns.emplace_back(0);
            node->columns.emplace_back(1);
            names = {"output"};
            auto &info = input.function.callbacks.info;
            node->pushed = info && *static_cast<int *>(info.get()) == 1;
            node->bind->projects = !info;
            if (info) {
                node->columns.erase(node->columns.begin());
                node->projection.clear();
            }
            at<uint8_t>(&node->callbacks, 273) = node->bind->projects;
            node->callbacks.global = [](void *, tables::InitInput &in) {
                assert(ScanBind::live == 1 && in.bind && in.indexes.back().index == 1);
                if (at<ScanBind>(in.bind).projects) {
                    assert((in.ids == std::vector<uint64_t>{0, 1}));
                    assert(in.projection == std::vector<uint64_t>{1});
                } else assert(in.ids == std::vector<uint64_t>{1} && in.projection.empty());
                return tables::Owned{};
            };
            node->callbacks.scan = [](void *, tables::ScanInput &in, void *out) {
                assert(ScanBind::live == 1);
                auto &state = at<ScanBind>(in.bind);
                if (std::exchange(state.read, true)) return;
                Value answer{make_type(Module{}, IB_BIGINT), false, {73, 0}};
                std::vector<Value> values;
                if (!state.projects) values.push_back(Value{make_type(Module{}, IB_INTEGER), false, {51, 0}});
                values.push_back(answer);
                Chunk(values).move_to(out);
            };
            return tables::Owned(reinterpret_cast<tables::State *>(node.release()));
        };
    publish(m, layout::table, "planned_scan", {source});
    auto &fn = *m.functions.back();
    assert(fn.name == "planned_scan");
    ib_table_schema schema{};
    ib_call call{};
    uint64_t mask = 0;
    void *state = nullptr;
    char error[IB_ERROR_SIZE]{};
    call.user = fn.table.base.user;
    call.error = error;
    call.other = &mask;
    call.state = &state;
    call.out = reinterpret_cast<ib_vector *>(&schema);
    assert(fn.desc.scalar(&call) && ScanBind::live == 1);
    assert(schema.count == 1 && schema.columns[0].type == IB_BIGINT && !std::strcmp(schema.columns[0].name, "output"));
    call.release(call.owner);
    call.owner = nullptr;
    call.release = nullptr;
    for (bool projects : {true, false}) {
        if (!projects) source->info = std::make_shared<int>(0);
        call.out = reinterpret_cast<ib_vector *>(&schema);
        assert(!ScanBind::live && fn.desc.init(&call) && ScanBind::live == 1);
        int64_t value = 0;
        uint8_t valid = 0;
        ib_vector out{IB_BIGINT, &value, &valid};
        call.out = &out;
        call.count = 1;
        assert(fn.desc.update(&call) && call.count == 1 && valid && value == 73);
        assert(fn.desc.destroy(&call) && !state && !ScanBind::live);
    }
    source->info = std::make_shared<int>(1);
    call.out = reinterpret_cast<ib_vector *>(&schema);
    assert(!fn.desc.init(&call) && !state && !ScanBind::live && std::strstr(error, "unsupported C++ scan modifiers"));
}

struct Scalar {
    Signature signature;
    uint8_t stability = 0, special = 0, flags[6]{};
    std::function<void(duckdb::DataChunk &, duckdb::ExpressionState &, duckdb::Vector &)> execute;
    void *select = nullptr;
    void (*resolve)(void *) = nullptr;
    Owned (*bind)(void *);
    void *init = nullptr, *statistics = nullptr, *bind_lambda = nullptr;
    void *other[9]{};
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

void check_list_lambdas(const std::string &version) {
    struct Placeholder {
        void *vptr = nullptr;
        uint8_t kind = 0, id = 106, physical = 2, immortal = 1;
        uint32_t refs = 0;
        std::string alias;
        void *extension = nullptr;
    } slot;
    Module m;
    m.name = "dependency_group";
    m.version = version;
    auto list = make_type(m, m.shape(IB_LIST, {{"", IB_ANY}}));
    auto fn = std::make_shared<Scalar>();
    fn->signature.params = {{"list", list, {}, layout::standard},
                            {"lambda", LogicalType(reinterpret_cast<TypeInfo *>(&slot)), {}, layout::standard}};
    fn->signature.result = list;
    fn->special = 1;
    fn->bind_lambda = &slot;
    fn->bind = [](void *) -> Owned { std::abort(); };
    fn->execute = [](duckdb::DataChunk &, duckdb::ExpressionState &, duckdb::Vector &) { std::abort(); };

    // A name collision cannot opt an unrelated callback into host lowering.
    publish(m, layout::scalar, "list_filter", {fn});
    DefinitionOwners owners;
    owners.emplace(fn, "core_functions");
    publish(m, layout::scalar, "other_filter", {fn}, owners);
    publish(m, layout::scalar, "list_reduce", {fn}, owners);
    slot.physical = 7;
    publish(m, layout::scalar, "list_filter", {fn}, owners);
    slot.physical = 2;
    fn->bind_lambda = nullptr;
    publish(m, layout::scalar, "list_filter", {fn}, owners);
    assert(m.functions.empty());
    fn->bind_lambda = &slot;
    publish(m, layout::scalar, "list_filter", {fn}, owners);
    assert(m.functions.size() == 1);
    const auto &desc = m.functions.front()->desc;
    assert(!std::strcmp(desc.name, "core_functions:list_filter"));
    assert(desc.flags == (IB_LAMBDA_FILTER | IB_REGISTRATION_OWNER | IB_QUALIFY_ON_CONFLICT |
                          IB_CALLED_ON_NULL | IB_PARAMETERS));
    assert(desc.argc == 2 && desc.args[0] == IB_ANY_LIST && desc.args[1] == IB_LAMBDA);
    assert(desc.result == IB_ANY && !desc.scalar && !desc.init);
}

void check_temporal(Module &m) {
    struct Pattern {
        void *vptr = nullptr;
        uint8_t kind = 10, id = any_id, physical = 255, immortal = 1;
        uint32_t refs = 0;
        std::string alias;
        void *extension = nullptr;
        LogicalType target;
        uint64_t score = 200;
    } pattern;
    pattern.target = make_type(m, IB_ANY);
    auto type = make_type(m, IB_DATE);
    auto fn = std::make_shared<Scalar>();
    fn->signature.params = {{"x", LogicalType(reinterpret_cast<TypeInfo *>(&pattern)), {}, layout::positional},
                            {"mode", type, std::make_shared<Value>(Value{type, false, {1, 0}}), layout::standard}};
    fn->signature.result = type;
    fn->resolve = [](void *input) {
        auto &types = at<BoundSimple *>(input, 8)->args;
        auto &args = *at<std::vector<void *> *>(input, 16);
        assert(types.size() == 2 && is_any(types[0]) && at<uint64_t>(types[0].info, 64) == 200);
        if (expression_type(args[0]).id() != 19) throw std::runtime_error("expected timestamp");
        types[0] = make_type(Module{}, IB_DATE);
    };
    fn->bind = [](void *input) {
        auto &types = at<BoundSimple *>(input, 8)->args;
        auto &args = *at<std::vector<void *> *>(input, 16);
        assert(expression_type(args.front()).id() == 15);
        Destroy{}(args.back());
        args.pop_back();
        types.pop_back();
        return Owned{};
    };
    fn->execute = [](duckdb::DataChunk &chunk, duckdb::ExpressionState &, duckdb::Vector &out) {
        assert(at<uintptr_t>(&chunk, 8) - at<uintptr_t>(&chunk) == 24);
        set_vector_value(&out, 0, chunk_value(&chunk, 0, 0));
    };
    auto before = m.functions.size();
    publish(m, layout::scalar, "temporal", {fn});
    assert(m.functions.size() == before + 1);
    auto &f = *m.functions.back();
    assert(f.args[0] == IB_ANY_COST_BASE + 200);
    int64_t ticks = -1, result = 0;
    uint8_t absent = 0, valid = 1, written = 0;
    ib_vector args[] = {{IB_TIMESTAMP, &ticks, &valid}, {IB_DATE, &ticks, &absent}};
    ib_vector out{IB_DATE, &result, &written};
    ib_call_with_types frame{};
    auto &call = frame.base;
    char error[IB_ERROR_SIZE]{};
    call.error = error;
    call.user = &f;
    call.argc = 2;
    call.count = 1;
    call.args = args;
    call.out = &out;
    frame.present = 1;
    assert(f.desc.scalar(&call) && written && result == -1);
    args[0].type = IB_INTEGER;
    assert(!f.desc.scalar(&call) && std::strstr(error, "expected timestamp"));
    args[0].type = IB_TIMESTAMP;
    args[1].valid = &valid;
    frame.present = 3;
    assert(!f.desc.scalar(&call) && std::strstr(error, "scalar bind changed"));
    // The fixture's immortal declaration is borrowed from this frame.
    m.functions.pop_back();
}

void check_defaults(Module &m) {
    auto type = make_type(m, IB_BIGINT);
    auto any = make_type(m, IB_ANY);
    publish(m, layout::scalar, "add_defaults", {add(type, any)});
    auto converted = add(type, type);
    converted->signature.params[1].value->type = make_type(m, IB_INTEGER);
    publish(m, layout::scalar, "converted_defaults", {converted});
    assert(converted->signature.params[1].value->type.id() == 13);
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
    assert(calls == 24);
}

void check_table_binding(Module &m) {
    auto type = make_type(m, IB_UINTEGER);
    auto integer = make_type(m, IB_INTEGER);
    auto make_table = [&](int32_t value) {
        auto table = options(type);
        auto &sig = table->signature;
        sig.options.reset();
        auto step = std::make_shared<Value>(Value{integer, false, {uint32_t(value), 0}});
        sig.params = {{"step", type, step, layout::keyword}};
        table->bind = [](void *, void *input, Types &types, Names &names) {
            using Named = std::vector<std::pair<std::string, Value>>;
            auto &args = *at<Named *>(input, 8);
            assert(args.size() == 1 && args[0].first == "step");
            assert(args[0].second.type.id() == 30 && args[0].second.data.lo == 42);
            types.push_back(args[0].second.type);
            names.push_back("step");
            return Owned{};
        };
        return table;
    };
    auto before = m.functions.size();
    publish(m, layout::table, "invalid_default", {make_table(-1)});
    assert(m.functions.size() == before);
    publish(m, layout::table, "unsigned_default", {make_table(42)});
    assert(m.functions.size() == before + 1);
    ib_table_schema schema{};
    char error[IB_ERROR_SIZE]{};
    uint64_t present = 0;
    uint8_t valid = 0;
    ib_vector arg{IB_UINTEGER, nullptr, &valid};
    ib_call call{};
    call.error = error;
    call.user = m.functions.back()->table.base.user;
    call.other = &present;
    call.out = reinterpret_cast<ib_vector *>(&schema);
    call.args = &arg;
    call.argc = call.count = 1;
    assert(m.functions.back()->desc.scalar(&call));
    assert(schema.count == 1 && schema.columns[0].type == IB_UINTEGER);
    call.release(call.owner);

    auto kwargs = options(type);
    kwargs->signature.options.reset();
    kwargs->signature.params.front().type = type;
    kwargs->bind = make_table(42)->bind;
    publish(m, layout::table, "open_options", {kwargs});
    assert(m.functions.size() == before + 2);
    auto &fn = *m.functions.back();
    assert(fn.keyword_type == IB_UINTEGER && fn.args.front() == IB_ANY);
    std::string payload(1, '\1');
    uint64_t step = 42;
    payload.append(reinterpret_cast<const char *>(&step), sizeof(step));
    ib_string data{payload.data(), payload.size()};
    valid = present = 1;
    arg = {m.shape(IB_STRUCT, {{"step", IB_UINTEGER}}), &data, &valid};
    call.user = fn.table.base.user;
    assert(fn.desc.scalar(&call));
    assert(schema.count == 1 && schema.columns[0].type == IB_UINTEGER);
    call.release(call.owner);
    arg.type = m.shape(IB_STRUCT, {{"step", IB_INTEGER}});
    assert(!fn.desc.scalar(&call) && std::strstr(error, "C++ keyword argument type mismatch"));

    auto scan = make_table(42);
    scan->bind = nullptr;
    scan->scan = [](void *, void *, void *) { assert(false); };
    publish(m, layout::table, "plan_scan", {scan});
    assert(m.functions.size() == before + 3);
    auto &plan = *m.functions.back();
    assert(plan.desc.kind == IB_TABLE && !std::strcmp(plan.desc.name, "plan_scan"));
    assert(plan.desc.argc == 1 && plan.desc.args[0] == IB_UINTEGER);
    call.user = plan.table.base.user;
    present = valid = 0;
    arg = {IB_UINTEGER, nullptr, &valid};
    assert(!plan.desc.scalar(&call) && std::strstr(error, "directly - it has no bind function"));
    assert(!plan.desc.init(&call) && std::strstr(error, "directly - it has no bind function"));
}

void check_opaque(Module &m) {
    auto t = options(pointer_type());
    t->signature.options.reset();
    t->signature.params = {{"handle", pointer_type(), {}, layout::standard}};
    t->bind = [](void *, void *, Types &, Names &) -> Owned { assert(false); return {}; };
    publish(m, layout::table, "opaque", {t});
    auto &fn = *m.functions.back();
    assert(fn.name == "opaque" && fn.args.at(0) == IB_BLOB && (fn.desc.flags & IB_TYPE_ALIASES));
    uint8_t valid = 1;
    uint64_t present = 1;
    ib_string bytes{"0x1234", 6};
    ib_vector arg{IB_BLOB, &bytes, &valid};
    ib_table_schema schema{};
    char error[IB_ERROR_SIZE]{};
    ib_call call{};
    call.error = error;
    call.user = fn.table.base.user;
    call.other = &present;
    call.out = reinterpret_cast<ib_vector *>(&schema);
    call.args = &arg;
    call.argc = call.count = 1;
    for (auto v : {0, 1}) {
        valid = v;
        assert(!fn.desc.scalar(&call) && std::strstr(error, "POINTER requires"));
    }

    OpaqueScans scans, other;
    auto owner = std::make_shared<OpaqueCall>();
    std::weak_ptr<OpaqueCall> alive(owner);
    auto sql = scans.issue(std::move(owner));
    auto key = sql.substr(sql.find('\'') + 1, 32);
    bytes = {key.data(), key.size()};
    arg.type = IB_VARCHAR;
    assert(scans.resolve(call, false) == alive.lock());
    auto expired = [&](OpaqueScans &registry) {
        try { registry.resolve(call, true); }
        catch (const std::runtime_error &e) { return std::strstr(e.what(), "expired") != nullptr; }
        return false;
    };
    assert(expired(other));
    auto cursor = scans.resolve(call, true);
    assert(cursor && !alive.expired() && expired(scans));
    cursor.reset();
    assert(alive.expired());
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

    // An alias above slot 127 compacts to argument 1. The bind callback
    // checks the concrete value and canonical name before execution.
    auto wide = std::make_shared<Scalar>(*fn);
    auto options = std::make_shared<std::vector<Option>>(*sig.options);
    wide->signature.options = options;
    for (int i = 0; i < 128; ++i) options->push_back({"extra" + std::to_string(i), {}, type});
    publish(m, layout::scalar, "wide_scalar_options", {wide});
    auto &last = *m.functions.back();
    assert(last.desc.argc == 132 && !std::strcmp(last.names.back(), "delta"));
    ib_call_with_arguments extended{};
    std::vector<uint8_t> tail(68);
    tail.back() = IB_LITERAL | IB_SUPPLIED;
    extended.tail = tail.data();
    auto &high = extended.base.base.base;
    high = call;
    high.user = last.table.base.user;
    high.argc = last.desc.argc;
    constants = 0;
    std::vector<ib_vector> inputs(high.argc, empty);
    inputs.back() = args[3];
    high.args = inputs.data();
    written = 0;
    assert(last.desc.scalar(&high) && written && result == 47);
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
        check_list_lambdas(version);
        check_options(m);
        check_defaults(m);
        check_table_binding(m);
        check_scalar_options(m);
        check_variadic(m);
        check_opaque(m);
        check_temporal(m);
        check_planned_scan(m);
    }
}
