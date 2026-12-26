#include "csv.hpp"
#include "aliases.hpp"
#include "casts.hpp"
#include "connection.hpp"
#include "constants.hpp"
#include "paths.hpp"
#include "registration.hpp"
#include "vectors.hpp"
#include "wire.hpp"
#include <algorithm>

namespace ibcpp {
namespace {
using Names = std::vector<std::string>;
using Types = std::vector<LogicalType>;
using Options = std::vector<std::pair<std::string, Value>>;
using Owned = std::unique_ptr<void, Destroy>;
using Reader = Owned (*)(const void *);

// Only the leading members of the named map and scan inputs are read.
struct BindInput {
    const std::vector<Value> &args;
    const Options &options;
    void *input_types, *input_names, *info, *binder, *function;
};
static_assert(sizeof(BindInput) == 56);

struct GlobInput {
    uint8_t behavior = 0; // DISALLOW_EMPTY
    bool allow_empty = false;
    std::string extension = "csv";
};
static_assert(sizeof(GlobInput) == 40);

// An injected MultiFileReader owns file selection. Its paths can be roots,
// so pass those to CreateFileList and scan only the returned files.
Value expand(void *client, const BindInput &in, Reader create) {
    const auto &arg = in.args.front();
    Names paths;
    if (arg.type.id() == 101) {
        for (auto &v : arg.children()) paths.push_back(v.bytes());
    } else paths.push_back(arg.bytes());
    auto reader = create(in.function);
    if (!reader) throw std::runtime_error("missing C++ CSV file reader");
    using List = std::shared_ptr<void> (*)(void *, void *, const Names &, const GlobInput &);
    using Files = std::vector<OpenFileInfo> (*)(const void *);
    auto list = at<List>(at<void *>(reader.get()), 3 * sizeof(void *))(reader.get(), client, paths, GlobInput{});
    if (!list) throw std::runtime_error("missing C++ CSV file list");
    auto files = at<Files>(at<void *>(list.get()), 4 * sizeof(void *))(list.get());

    Module schema;
    auto text = make_type(schema, IB_VARCHAR);
    Value result{make_type(schema, schema.shape(IB_LIST, {{"", IB_VARCHAR}}))};
    std::vector<Value> values;
    for (auto &file : files) {
        // Per-file options can select a different source. A path alone
        // would lose that information when sent to the host reader.
        if (file.extended_info)
            throw std::runtime_error("C++ CSV per-file open options unavailable");
        // A second glob expansion would change the package's file list.
        if (file.path.empty() || file.path.find_first_of("*?[") != std::string::npos)
            throw std::runtime_error("unsupported pattern in resolved C++ CSV file name");
        values.emplace_back(Value{text}).set_bytes(std::move(file.path));
    }
    result.set_children(std::move(values));
    return result;
}

struct Plan {
    std::string sql;
    Types types;
    Names names;

    virtual ~Plan() = default;
    virtual std::unique_ptr<Plan> copy() const { return std::make_unique<Plan>(*this); }
    virtual bool equals(const Plan &other) const { return this == &other; }
    virtual bool cacheable() const { return false; }
};

std::unique_ptr<Plan> bind(void *client, const BindInput &in, Types &types, Names &names) {
    if (in.args.size() != 1 || in.args.front().is_null)
        throw std::runtime_error("read_csv requires a path or list of paths");
    auto plan = std::make_unique<Plan>();
    auto create = at<Reader>(in.function, 176);
    auto paths = create ? expand(client, in, create) : in.args.front();
    std::string sql = "select * from read_csv(" + render_literal(paths);
    const Value *columns = nullptr;
    bool hive = false;
    for (auto &[key, value] : in.options) {
        auto name = type_key(key);
        if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz_") != std::string::npos)
            throw std::runtime_error("invalid C++ CSV option name");
        if (name == "columns") columns = &value;
        if (name == "hive_partitioning") hive = true;
        sql += ", " + name + " := " + render_literal(value);
    }
    // The package supplies the file list and schema. Directory segments
    // that happen to contain '=' must not add columns to this scan.
    if (create && !hive) sql += ", hive_partitioning := false";
    if (create && paths.children().empty()) {
        // A reader can resolve a table with no data files. There is no
        // file for the engine to sniff, so require its declared schema.
        if (!columns || columns->type.id() != 100)
            throw std::runtime_error("empty C++ CSV file list requires columns");
        Module schema;
        auto tag = read_type(schema, &columns->type);
        auto &shape = schema.shapes.at(tag - IB_NESTED(0));
        for (size_t i = 0; i < shape.count; ++i) {
            plan->names.emplace_back(shape.fields[i].name);
            plan->types.push_back(parse_type(columns->children().at(i).bytes(), client));
        }
    } else {
        plan->sql = sql + ")";
        ib_query_result result{};
        ipc::table_plan(plan->sql, false, result);
        std::unique_ptr<void, decltype(result.release)> owner(result.owner, result.release);
        Module schema;
        auto &s = result.schema;
        if (s.type_count) schema.shapes.assign(s.types, s.types + s.type_count);
        for (size_t i = 0; i < s.count; ++i) {
            plan->names.emplace_back(s.columns[i].name);
            plan->types.push_back(make_type(schema, s.columns[i].type));
        }
    }
    names = plan->names;
    types = plan->types;
    return plan;
}

struct Cursor {
    std::unique_ptr<Query> rows;
    uint64_t offset = 0;
    virtual ~Cursor() = default;
    virtual uint64_t max_threads() const { return 1; }
};

struct InitInput {
    const Plan *plan;
    std::vector<uint64_t> ids;
};

std::unique_ptr<Cursor> open(void *, const InitInput &in) {
    auto &plan = *in.plan;
    if (in.ids.size() != plan.types.size())
        throw std::runtime_error("C++ CSV schema does not match the requested columns");
    for (size_t i = 0; i < in.ids.size(); ++i)
        if (in.ids[i] != i) throw std::runtime_error("C++ CSV projection pushdown unavailable");
    auto cursor = std::make_unique<Cursor>();
    if (!plan.sql.empty()) {
        cursor->rows = std::make_unique<Query>(plan.sql, true);
        if (cursor->rows->types != plan.types || cursor->rows->names != plan.names)
            throw std::runtime_error("C++ CSV schema changed since bind");
    }
    return cursor;
}

struct ScanInput {
    const Plan *plan;
    void *local;
    Cursor *global;
};

void scan(void *, const ScanInput &in, void *output) {
    auto &cursor = *in.global;
    if (!cursor.rows || cursor.offset == cursor.rows->count()) return;
    auto &rows = *cursor.rows;
    auto n = std::min<uint64_t>(2048, rows.count() - cursor.offset);
    Chunk batch(Module{}, rows.data().columns, rows.types.size(), n, cursor.offset, 0, &rows.types);
    batch.move_to(output);
    cursor.offset += n;
}

struct Parameter {
    std::string name;
    LogicalType type;
    std::shared_ptr<const void> value;
    uint8_t kind;
};
static_assert(sizeof(Parameter) == layout::parameter_size);

// Packages copy the declaration, install their file reader, then bind a
// BoundTableFunction whose first member is the callback block.
struct Declaration {
    virtual ~Declaration() = default;
    std::string name = "read_csv", extra;
    Names path{"system", "main", name};
    std::string empty;
    std::vector<Parameter> parameters;
    std::shared_ptr<void> kwargs;
    LogicalType result;
    decltype(&bind) bind_fn = bind;
    void *replace = nullptr, *bind_operator = nullptr;
    decltype(&open) global = open;
    void *local = nullptr;
    decltype(&scan) scan_fn = scan;
    void *optional[16]{};
    Reader reader = nullptr;
    void *other[11]{};
    uint8_t flags[16]{};
    std::shared_ptr<void> info;
    uint8_t order = 1, scheduling[15]{};
};
static_assert(sizeof(Declaration) == 496);
}

std::vector<std::shared_ptr<const void>> csv_functions() {
    Module schema;
    std::vector<std::shared_ptr<const void>> functions;
    auto any = make_type(schema, IB_ANY);
    for (bool list : {false, true}) {
        auto fn = std::make_shared<Declaration>();
        auto arg = make_type(schema, list ? schema.shape(IB_LIST, {{"", IB_ANY}}) : IB_VARCHAR);
        fn->parameters = {{list ? "paths" : "path", arg, {}, layout::standard},
                          {"options", any, {}, layout::kwargs}};
        functions.push_back(std::move(fn));
    }
    return functions;
}
}
