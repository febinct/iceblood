#include "planning.hpp"
#include "profiling.hpp"
#include "catalog.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "expression_node.hpp"
#include "scalar.hpp"
#include "table_callbacks.hpp"
#include "syntax.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include <algorithm>
#include <charconv>
#include <functional>
#include <map>
#include <set>
#include <string_view>
#include <type_traits>

namespace ibcpp {
namespace {
using Owned = std::unique_ptr<void, Destroy>;
using Shared = std::shared_ptr<void>;
using Types = std::vector<LogicalType>;
using Text = std::string;
using View = std::string_view;
using Binding = std::pair<uint64_t, uint64_t>;
constexpr uint8_t projection = 1, filter = 2, group_by = 3, limit = 6, order_by = 7,
                  logical_get = 25, expression_get = 28, dummy_scan = 29, comparison_join = 52, cross_product = 54;

[[noreturn]] void invalid() { throw std::runtime_error("invalid C++ planning request"); }
[[noreturn]] void unsupported() { throw std::runtime_error("unsupported C++ logical plan rewrite"); }

// Both patches use this LogicalOperator layout. Projection and dummy scan
// each add just a TableIndex. The nodes own all their children, so replacing
// a subtree or throwing after consuming a constant is safe.
struct Operator {
    uint8_t kind;
    std::vector<Owned> children, expressions;
    Types types;
    uint64_t cardinality = 1;
    bool estimated = true;

    explicit Operator(uint8_t kind) : kind(kind) {}
    virtual ~Operator() = default;
    virtual Text sql(void *, void *) { unsupported(); }
    virtual std::vector<Binding> bindings() = 0;
    virtual uint64_t root_index() {
        auto columns = bindings();
        if (columns.empty()) unsupported();
        for (auto &c : columns) if (c.first != columns.front().first) unsupported();
        return columns.front().first;
    }
    virtual Text name() const = 0;
    virtual ProfileExtra parameters() const {
        ProfileExtra result;
        Text labels;
        for (auto &expr : expressions) {
            if (!expr) unsupported();
            if (!labels.empty()) labels += '\n';
            labels += at<expression_node::Node>(expr.get()).name();
        }
        result.add("Expressions", std::move(labels));
        if (estimated) result.add("__estimated_cardinality__", std::to_string(cardinality));
        return result;
    }
    virtual Text render(void *, void *) const {
        if (kind == dummy_scan || kind == logical_get) return name();
        Text result = name();
        for (auto &expr : expressions) {
            if (!expr) unsupported();
            using Render = Text (*)(const void *);
            result += "\n" + at<Render>(at<void *>(expr.get()), 8 * sizeof(void *))(expr.get());
        }
        for (auto &child : children) {
            if (!child) unsupported();
            result += "\n" + at<Operator>(child.get()).render(nullptr, nullptr);
        }
        return result;
    }
    virtual void verify(void *) {
        if (kind == dummy_scan || kind == logical_get) {
            if (!children.empty() || !expressions.empty()) unsupported();
        } else if (kind == comparison_join || kind == cross_product) {
            if (children.size() != 2 || !children[0] || !children[1]) unsupported();
        } else if (children.size() != 1 || !children[0]) unsupported();
        if (kind == projection && expressions.empty()) unsupported();
    }
    virtual uint64_t estimate(void *) { return cardinality; }
    virtual void serialize(void *) const { unsupported(); }
    virtual Owned copy(void *) const { unsupported(); }
    virtual bool require_optimizer() const { return true; }
    virtual bool serializable() const { return false; }
    virtual bool has_projection_map() const { return false; }
    virtual std::vector<uint64_t> table_indexes() const { return {}; }
    virtual void resolve() {
        if (kind == dummy_scan) {
            if (types.empty()) types.push_back(make_type(Module{}, IB_INTEGER));
        } else {
            for (auto &expr : expressions) types.push_back(expression_type(expr.get()));
        }
    }
};
static_assert(sizeof(Operator) == 104);

struct Indexed : Operator {
    uint64_t table;
    Indexed(uint8_t kind, uint64_t table) : Operator(kind), table(table) {}
    uint64_t root_index() override { return table; }
    Text name() const override { return kind == projection ? "PROJECTION" : "DUMMY_SCAN"; }
    std::vector<uint64_t> table_indexes() const override { return {table}; }
    std::vector<Binding> bindings() override {
        std::vector<Binding> columns;
        size_t count = kind == projection ? expressions.size() : types.size();
        for (size_t i = 0; i < count; ++i) columns.emplace_back(table, i);
        return columns;
    }
};
static_assert(sizeof(Indexed) == 112);

struct PassThrough : Operator {
    PassThrough(uint8_t kind, Owned child) : Operator(kind) {
        children.push_back(std::move(child));
        types = input().types;
        estimated = input().estimated;
        cardinality = input().cardinality;
    }
    Operator &input() {
        if (children.size() != 1 || !children[0] || has_projection_map()) unsupported();
        return at<Operator>(children[0].get());
    }
    void resolve() override { types = input().types; }
    std::vector<Binding> bindings() override { return input().bindings(); }
};
struct Filter : PassThrough {
    std::vector<uint64_t> projection_map;
    explicit Filter(Owned input) : PassThrough(filter, std::move(input)) {}
    Text name() const override { return "FILTER"; }
    bool has_projection_map() const override { return !projection_map.empty(); }
};
static_assert(sizeof(Filter) == 128);

struct Values : Indexed {
    Types expr_types;
    std::vector<std::vector<Owned>> rows;

    Values() : Indexed(expression_get, 0) {}
    std::vector<Binding> bindings() override {
        std::vector<Binding> columns;
        for (size_t i = 0; i < expr_types.size(); ++i) columns.emplace_back(table, i);
        return columns;
    }
    Text name() const override { return "EXPRESSION_GET"; }
    Text render(void *, void *) const override { return "EXPRESSION_GET\nDUMMY_SCAN"; }
    uint64_t estimate(void *) override { return rows.size(); }
    void resolve() override { types = expr_types; }
};
static_assert(sizeof(Values) == 160);

// Host scans expose their schema and column bindings. The host retains
// execution: no borrowed package catalog, bind data, or scan callbacks.
struct Scan : Indexed {
    tables::Behavior callbacks{};
    BoundSimple signature{};
    std::shared_ptr<const void> definition;
    Owned bind;
    Shared info;
    Types returned;
    std::vector<Text> names;
    std::unordered_map<uint64_t, std::pair<Text, LogicalType>> virtual_columns;
    std::vector<uint64_t> projections;
    std::map<uint64_t, Owned> filters;
    std::vector<Owned> multi_filters;
    std::vector<Value> parameters;
    tables::Named named;
    uint8_t ordinality = 0;
    Types input_types;
    std::vector<Text> input_names;
    std::vector<uint64_t> projected_input;
    Text file_filters;
    std::optional<std::vector<Owned>> file_expressions;
    std::optional<uint64_t> total_files, filtered_files;
    Owned sample;
    bool pushed = false;
    Owned at_clause;
    Shared dynamic_filters;
    std::optional<uint64_t> ordinal;
    Owned row_groups;
    std::vector<uint64_t> partitions;
    std::vector<tables::ColumnIndex> columns;

    Scan(const Text &function, const Types &schema, const std::vector<Text> &labels)
        : Indexed(logical_get, 0), returned(schema), names(labels) {
        signature.path = {"system", "main", function};
        types = returned;
        estimated = false;
        cardinality = 0;
        for (size_t i = 0; i < types.size(); ++i) columns.emplace_back(i);
    }
    Text name() const override {
        Text result = signature.path.back();
        for (auto &c : result) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        return result;
    }
    void resolve() override { types = returned; }
    void check(uint64_t index, const Text &fn, const Types &schema, const std::vector<Text> &labels) const {
        // Check every pushdown field before retaining the original scan.
        if (table != index || !children.empty() || !expressions.empty() || types != schema || returned != schema ||
            names != labels || estimated || cardinality || columns.size() != schema.size() ||
            signature.path != std::vector<Text>{"system", "main", fn} || !signature.empty.empty() ||
            !signature.extra.empty() || !signature.args.empty() || signature.positional || !signature.named.empty() ||
            signature.result.id() || definition || bind || info || !virtual_columns.empty() || !projections.empty() ||
            !filters.empty() || !multi_filters.empty() || !parameters.empty() || !named.values.empty() ||
            !named.index.empty() || ordinality || !input_types.empty() || !input_names.empty() ||
            !projected_input.empty() || !file_filters.empty() || file_expressions || total_files || filtered_files ||
            sample || pushed || at_clause || dynamic_filters || ordinal || row_groups || !partitions.empty()) unsupported();
        if (callbacks.bind || callbacks.replace || callbacks.bind_operator || callbacks.global || callbacks.local ||
            callbacks.scan || callbacks.in_out || callbacks.in_out_final || callbacks.info) unsupported();
        for (auto b : callbacks.optional_callbacks_and_flags) if (b) unsupported();
        for (auto b : callbacks.scheduling) if (b) unsupported();
        for (size_t i = 0; i < columns.size(); ++i) {
            const auto &c = columns[i];
            if (!c.has_index || c.index != i || !c.field.empty() || c.type.id() || c.full_read != 1 ||
                !c.children.empty()) unsupported();
        }
    }
};
static_assert(sizeof(Scan) == 1216);

struct OrderKey {
    uint8_t direction, nulls;
    Owned expression, stats;
};
struct LimitValue {
    uint8_t kind = 0;
    uint64_t rows = 0;
    double percent = -1;
    Owned expression;

    void check(bool present) const {
        if (kind != unsigned(present) || (!present && rows) || percent != -1 || expression) unsupported();
    }
};
struct Order : PassThrough {
    std::vector<OrderKey> keys;
    std::vector<uint64_t> projection_map;
    explicit Order(Owned child) : PassThrough(order_by, std::move(child)) {}
    Text name() const override { return "ORDER_BY"; }
    bool has_projection_map() const override { return !projection_map.empty(); }
};
struct Limit : PassThrough {
    LimitValue count, offset;
    std::optional<uint64_t> unpruned;
    explicit Limit(Owned child) : PassThrough(limit, std::move(child)) {}
    Text name() const override { return "LIMIT"; }
    uint64_t estimate(void *context) override {
        auto n = input().estimate(context);
        return count.kind ? std::min(n, count.rows) : n;
    }
};
static_assert(sizeof(OrderKey) == 24 && sizeof(Order) == 152 && sizeof(Limit) == 184);

struct Group : Operator {
    uint64_t group, aggregate, grouping = UINT64_MAX;
    std::vector<Owned> keys;
    std::vector<std::set<uint64_t>> sets;
    std::vector<std::vector<uint64_t>> grouping_functions;
    std::vector<Owned> stats;
    uint8_t validity = 0;

    explicit Group(uint64_t table) : Operator(group_by), group(table), aggregate(table + 1) {}
    Text name() const override { return "AGGREGATE"; }
    std::vector<uint64_t> table_indexes() const override { return {group, aggregate}; }
    std::vector<Binding> bindings() override {
        std::vector<Binding> result;
        for (size_t i = 0; i < keys.size(); ++i) result.emplace_back(group, i);
        for (size_t i = 0; i < expressions.size(); ++i) result.emplace_back(aggregate, i);
        return result;
    }
    void resolve() override {
        for (auto &key : keys) types.push_back(expression_type(key.get()));
        Operator::resolve();
    }
};
static_assert(sizeof(Group) == 232);

struct Product : Operator {
    explicit Product(uint8_t kind = cross_product) : Operator(kind) {}
    Text name() const override { return kind == cross_product ? "CROSS_PRODUCT" : "COMPARISON_JOIN"; }
    virtual bool both_sides() const { return true; }
    std::vector<Binding> bindings() override {
        std::vector<Binding> result;
        for (size_t i = 0; i < (both_sides() ? 2u : 1u); ++i) {
            auto columns = at<Operator>(children.at(i).get()).bindings();
            result.insert(result.end(), columns.begin(), columns.end());
        }
        return result;
    }
    void resolve() override {
        types = at<Operator>(children.at(0).get()).types;
        if (both_sides()) {
            auto &right = at<Operator>(children.at(1).get()).types;
            types.insert(types.end(), right.begin(), right.end());
        }
    }
};
struct Condition {
    Owned left, right;
    uint8_t comparison = 0;
    Owned left_stats, right_stats;
};
constexpr uint8_t join_types[] = {3, 1, 4, 5, 6}; // INNER, LEFT, OUTER, SEMI, ANTI
struct Join : Product {
    uint8_t type; // Reuses the tail padding after Operator::estimated.
    uint64_t mark = UINT64_MAX;
    std::vector<uint64_t> left_map, right_map;
    std::vector<Condition> conditions;
    Types marks;
    std::vector<Owned> duplicates;
    bool flipped = false, convert_mark = true;
    Owned pushdown;

    explicit Join(uint8_t type) : Product(comparison_join), type(type) {}
    bool both_sides() const override { return type < 5; }
    bool has_projection_map() const override { return !left_map.empty() || !right_map.empty(); }
};

static_assert(sizeof(Product) == 104 && sizeof(Condition) == 40 && sizeof(Join) == 248);

struct Bound {
    Owned plan;
    Types types;
    std::vector<Text> names;
    uint8_t set_operation = 0;
    std::vector<Shared> binders;
    std::vector<Bound> children;
    std::vector<Owned> originals;
};
static_assert(sizeof(Bound) == 136);

} // namespace

// Packages can use their own Binder::GetStatementProperties even when
// they leave the plan alone. The properties belong to the shared global
// binder state, immediately after the next table index on both releases.
struct StatementProperties {
    struct Identity { uint64_t oid; std::optional<uint64_t> version; };
    struct Modification { Identity catalog; uint64_t flags; };
    Names<Identity> reads;
    Names<Modification> writes;
    bool transaction = true, parameters_bound = true;
    uint8_t result = 0; // QUERY_RESULT
    uint64_t parameters = 0;
    bool rebind = false;

    void check() const {
        if (!reads.empty() || !writes.empty() || !transaction || !parameters_bound || result || parameters || rebind)
            throw std::runtime_error("unsupported C++ statement property rewrite");
    }
};

namespace {
struct GlobalState {
    uint64_t next_table = 0;
    StatementProperties properties;
};
static_assert(sizeof(StatementProperties) == 136 && offsetof(StatementProperties, result) == 114);
static_assert(offsetof(GlobalState, properties) == 8);

// The adapter supplies no private catalog. Column bindings come from
// the scan operator, including the original SQL widths.
struct Binder : std::enable_shared_from_this<Binder> {
    void *client;
    Binder *owner = this;
    std::vector<Owned> bindings;
    Names<Shared> using_columns;
    std::vector<Owned> ctes;
    struct Correlated { Binding binding; LogicalType type; Text name; uint64_t depth; };
    std::vector<Correlated> correlated;
    uint64_t delimiter = uint64_t{1} << 63;
    Text alias;
    void *macro = nullptr, *lambdas = nullptr;
    std::unordered_map<uint64_t, void *> recursive;
    std::shared_ptr<Binder> parent;
    uint8_t kind = 0; // REGULAR_BINDER
    std::shared_ptr<GlobalState> global = std::make_shared<GlobalState>();
    explicit Binder(void *client) : client(client) {}
};
static_assert(sizeof(Binder) == 296 + sizeof(Shared));
struct Optimizer {
    void *client;
    Binder *binder;
};
struct Input {
    void *client, *owner, *info;
};
struct Callback {
    PlanMethod call;
    Shared info;
};
struct Planning {
    std::vector<Callback> pre_bind, bound, before, after, sql_value;
};
Planning &planning(Module &m) {
    if (!m.planning_state) m.planning_state = std::make_shared<Planning>();
    return at<Planning>(m.planning_state.get());
}

// Use only the package's own parser to supply a pre-bind AST. An
// extension can reject a statement or prepare catalog state. A changed
// AST cannot be replaced with a query string after parameter extraction.
void pre_bind(Module &m, const Planning &hooks, const Text &sql) {
    if (hooks.pre_bind.empty()) return;
    Context context(m, Context::Role::bind);
    auto stmt = parse_statement(m, context.client(), sql);
    if (!stmt || at<uint8_t>(stmt.get(), 8) != 1) return; // SELECT
    using Render = Text (*)(void *);
    auto render = at<Render>(at<void *>(stmt.get()), 16);
    auto original = render(stmt.get());
    auto binder = std::make_shared<Binder>(context.client());
    for (auto &callback : hooks.pre_bind) {
        Input input{context.client(), binder.get(), callback.info.get()};
        reinterpret_cast<void (*)(Input &, void *)>(callback.call)(input, stmt.get());
    }
    binder->global->properties.check();
    if (at<uint8_t>(stmt.get(), 8) != 1 || original != render(stmt.get()))
        throw std::runtime_error("unsupported C++ pre-bind statement rewrite");
}

// The host resolves columns first and binds the rendered result as one
// expression. FINISH_BINDING without a result also stops builtin lookup.
std::optional<Text> sql_value(Module &m, const Planning &hooks, const Text &name) {
    if (hooks.sql_value.empty()) return {};
    Context context(m, Context::Role::bind);
    auto binder = std::make_shared<Binder>(context.client());
    for (auto &callback : hooks.sql_value) {
        Input input{context.client(), binder.get(), callback.info.get()};
        Owned expr;
        auto status = reinterpret_cast<int (*)(Input &, const Text &, Owned &)>(callback.call)(input, name, expr);
        binder->global->properties.check();
        if (status != 0 && status != 1) invalid();
        if (expr) {
            using Render = Text (*)(const void *);
            auto sql = at<Render>(at<void *>(expr.get()), 8 * sizeof(void *))(expr.get());
            if (sql.empty() || sql.find('\0') != Text::npos) invalid();
            return sql;
        }
        if (status == 1) return Text{};
    }
    return {};
}

View take(View &in, char delimiter) {
    auto pos = in.find(delimiter);
    if (pos == View::npos) invalid();
    auto field = in.substr(0, pos);
    in.remove_prefix(pos + 1);
    return field;
}
int64_t number(View in) {
    int64_t n;
    auto r = std::from_chars(in.data(), in.data() + in.size(), n);
    if (r.ec != std::errc{} || r.ptr != in.data() + in.size()) invalid();
    return n;
}
Text decode(View s) {
    if (s.size() % 2) invalid();
    auto digit = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        invalid();
    };
    Text out;
    out.reserve(s.size() / 2);
    for (size_t i = 0; i < s.size(); i += 2)
        out += char(16 * digit(s[i]) + digit(s[i + 1]));
    return out;
}
void encode(Text &out, View bytes) {
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char b : bytes) {
        out += hex[b >> 4];
        out += hex[b & 15];
    }
}
bool strings(uint64_t tag) { return tag == IB_VARCHAR || tag == IB_BLOB || tag == IB_UUID; }
bool wide(uint64_t tag) { return (tag >= IB_HUGEINT && tag <= IB_INTERVAL) || tag >= 0x10000; }

// Use native extension slots in both directions. This preserves the signed
// integer widths, floating-point bits, UUID order and packed intervals.
LogicalType plan_type(Module &m, uint64_t tag) {
    if (!tag || (tag > IB_INTERVAL && tag != IB_TIMESTAMP_S && tag != IB_TIMESTAMP_MS &&
                 (tag >> 16 != 1 || !IB_DECIMAL((tag >> 8) & 255, tag & 255)))) invalid();
    return make_type(m, tag);
}
Value literal(Module &m, uint64_t tag, View raw) {
    uint8_t valid = raw != "n";
    ib_wide bits{};
    ib_string bytes{};
    Text storage;
    ib_vector v{tag, &bits, &valid};
    if (valid && strings(tag)) {
        if (raw.empty() || raw.front() != 'x') invalid();
        storage = decode(raw.substr(1));
        bytes = {storage.data(), storage.size()};
        v.data = &bytes;
    } else if (valid) {
        bits.lo = number(wide(tag) ? take(raw, '/') : raw);
        if (wide(tag)) bits.hi = number(raw);
    }
    return make_value(plan_type(m, tag), v);
}

void write_literal(Text &out, uint64_t tag, const Value &v) {
    if (v.is_null) {
        out += 'n';
        return;
    }
    if (tag == IB_VARCHAR || tag == IB_BLOB) {
        out += 'x';
        encode(out, v.bytes());
        return;
    }
    uint8_t valid = 0;
    ib_wide bits{};
    ib_string bytes{};
    ib_vector slot{tag, strings(tag) ? static_cast<void *>(&bytes) : &bits, &valid};
    ib_call call{};
    call.out = &slot;
    call.count = 1;
    struct Release {
        ib_call &call;
        ~Release() { if (call.release) call.release(call.owner); }
    } release{call};
    Chunk(std::vector<Value>{v}).project(call, 0, 0, v.type);
    if (!valid) unsupported();
    if (strings(tag)) {
        out += 'x';
        encode(out, View(bytes.data, bytes.size));
    } else {
        out += std::to_string(int64_t(bits.lo));
        if (wide(tag)) out += "/" + std::to_string(int64_t(bits.hi));
    }
}

// Comparison operators in 2.0 are bound scalar calls, with the comparison
// type on the expression itself. LogicalArgss own just the child vector.
constexpr uint8_t comparison_types[] = {25, 26, 27, 28, 29, 30, 37, 40};
constexpr const char *comparison_names[] = {"=", "!=", "<", ">", "<=", ">=", "IS DISTINCT FROM", "IS NOT DISTINCT FROM"};
constexpr const char *math_names[] = {"+", "-", "*"};
using expression_node::Node;
using expression_node::CurrentNode;
using expression_node::Copyable;
constexpr uint8_t unary_types[] = {14, 15, 13};
constexpr const char *unary_names[] = {"IS NULL", "IS NOT NULL", "NOT", "upper", "lower"};
struct LogicalArgs {
    std::vector<Owned> children;
};
struct ScalarCall {
    uint8_t flags[8]{};
    std::function<void()> execute;
    void *callbacks[15]{};
    Shared info;
    std::vector<uint8_t> properties;
    BoundSimple signature{};
    std::shared_ptr<const void> definition;
    Types arguments;
    LogicalType result;
    std::vector<Owned> children;
    Owned bind;
    bool is_operator = true;

    ScalarCall(const Text &op, const LogicalType &operand, const LogicalType &type, bool distinct, size_t arity = 2)
        : arguments(arity, operand), result(type), is_operator(arity == 2) {
        flags[1] = distinct;
        signature.path = {"system", "main", op};
        signature.args = arguments;
        signature.positional = arity;
        signature.result = type;
    }
    void check(const Text &op, const LogicalType &operand, const LogicalType &type, bool distinct, size_t arity = 2) const {
        for (size_t i = 0; i < sizeof(flags); ++i) if (flags[i] != (i == 1 && distinct)) unsupported();
        for (auto callback : callbacks) if (callback) unsupported();
        if (bind || definition || is_operator != (arity == 2) || execute || info || !properties.empty() ||
            signature.path != std::vector<Text>{"system", "main", op} || !signature.extra.empty() ||
            !signature.empty.empty() || signature.positional != arity || !signature.named.empty() ||
            signature.args != arguments || !(signature.result == type) || !(result == type) ||
            arguments != Types(arity, operand)) unsupported();
    }
};
static_assert(sizeof(ScalarCall) == 440);

// BoundAggregateFunction occupies the first 416 bytes. Keep the callback
// table empty: execution and any aggregate-specific state stay with the host.
struct AggregateCall {
    uint8_t properties[16]{};
    uint8_t callbacks[184]{};
    Shared info;
    BoundSimple signature{};
    std::shared_ptr<const void> definition;
    Types arguments;
    LogicalType result;
    std::vector<Owned> children;
    Owned bind;
    uint8_t mode, state_export = 1;
    Owned filter, orders;

    AggregateCall(const Text &name, Types args, const LogicalType &type, bool distinct)
        : arguments(std::move(args)), result(type), mode(distinct ? 2 : 1) {
        properties[1] = name == "count" || name == "count_star";
        signature.path = {"system", "main", name};
        signature.args = arguments;
        signature.positional = arguments.size();
        signature.result = type;
    }
    void check(const Text &name, const Types &args, const LogicalType &type, bool distinct) const {
        for (size_t i = 0; i < sizeof(properties); ++i)
            if (properties[i] != (i == 1 && (name == "count" || name == "count_star"))) unsupported();
        for (auto b : callbacks) if (b) unsupported();
        if (info || definition || bind || filter || orders || state_export != 1 || mode != (distinct ? 2 : 1) ||
            signature.path != std::vector<Text>{"system", "main", name} || !signature.extra.empty() ||
            !signature.empty.empty() || signature.positional != args.size() || !signature.named.empty() ||
            signature.args != args || !(signature.result == type) || !(result == type) || arguments != args ||
            children.size() != args.size()) unsupported();
    }
};
static_assert(sizeof(AggregateCall) == 472 && offsetof(AggregateCall, children) == 416);

template<class Base, class Data> struct Compound final : Copyable<Base> {
    Data data;
    Compound(uint8_t op, LogicalType type, Data args)
        : Copyable<Base>(op, std::is_same_v<Data, LogicalArgs> ? (op >= 50 ? 30 : 34) :
                             std::is_same_v<Data, AggregateCall> ? 25 : 33, type), data(std::move(args)) {}
    Text render() const override {
        Text op;
        if constexpr (std::is_same_v<Data, LogicalArgs>) {
            if (this->type >= 50) op = this->type == 50 ? "AND" : "OR";
            else op = this->type == 13 ? "NOT" : this->type == 14 ? "IS NULL" : "IS NOT NULL";
        } else if constexpr (std::is_same_v<Data, AggregateCall>) {
            op = data.signature.path.back();
            if (data.children.empty()) return op + "()";
            if (data.children.size() != 1 || !data.children[0]) unsupported();
            return op + (data.mode == 2 ? "(DISTINCT " : "(") + at<Node>(data.children[0].get()).render() + ")";
        } else op = data.signature.path.back();
        if (data.children.size() == 1 && data.children[0])
            return op + "(" + at<Node>(data.children[0].get()).render() + ")";
        if (data.children.size() != 2 || !data.children[0] || !data.children[1]) unsupported();
        return "(" + at<Node>(data.children[0].get()).render() + " " + op + " " +
               at<Node>(data.children[1].get()).render() + ")";
    }
    uint64_t hash() const override {
        // Hash child expressions with the same semantics as their Equals
        // implementations, including equal floating-point zeros.
        uint64_t h = (uint64_t(this->type) << 8) | this->result.id();
        if constexpr (!std::is_same_v<Data, LogicalArgs>) {
            for (auto &part : data.signature.path) h = h * 31 + std::hash<Text>{}(part);
        }
        for (auto &child : data.children) {
            if (!child) unsupported();
            h = h * 31 + at<Node>(child.get()).hash();
        }
        return h;
    }
    bool equals(const Node &other) const override {
        if (other.kind != this->kind || other.type != this->type || !(other.result == this->result)) return false;
        auto &rhs = at<Data>(&other, sizeof(Node));
        if constexpr (!std::is_same_v<Data, LogicalArgs>) {
            if (data.signature.path != rhs.signature.path || data.signature.args != rhs.signature.args) return false;
        }
        if constexpr (std::is_same_v<Data, AggregateCall>) {
            if (data.mode != rhs.mode) return false;
        }
        if (data.children.size() != rhs.children.size()) return false;
        for (size_t i = 0; i < data.children.size(); ++i) {
            if (!data.children[i] || !rhs.children[i]) return false;
            auto &a = at<Node>(data.children[i].get());
            auto &b = at<Node>(rhs.children[i].get());
            if (!(a.result == b.result) || !a.equals(b)) return false;
        }
        return true;
    }
    bool aggregate() const override {
        if constexpr (std::is_same_v<Data, AggregateCall>) return true;
        for (auto &child : data.children) if (child && at<Node>(child.get()).aggregate()) return true;
        return false;
    }
    bool scalar() const override {
        if constexpr (std::is_same_v<Data, AggregateCall>) return false;
        for (auto &child : data.children) if (!child || !at<Node>(child.get()).scalar()) return false;
        return true;
    }
    bool propagates_nulls() const override {
        if (this->kind == 30 || this->type == 37 || this->type == 40 || this->type == 14 || this->type == 15)
            return false;
        if constexpr (std::is_same_v<Data, AggregateCall>) if (data.properties[1]) return false;
        for (auto &child : data.children) if (!child || !at<Node>(child.get()).propagates_nulls()) return false;
        return true;
    }
    bool can_throw() const override {
        if (this->type == 141) return true;
        for (auto &child : data.children) if (!child || at<Node>(child.get()).can_throw()) return true;
        return false;
    }
    std::unique_ptr<Node> copy() const override {
        auto copied = [&]() -> Data {
            if constexpr (std::is_same_v<Data, LogicalArgs>) return {};
            else if constexpr (std::is_same_v<Data, AggregateCall>)
                return AggregateCall(data.signature.path.back(), data.arguments, this->result, data.mode == 2);
            else return ScalarCall(data.signature.path.back(), data.arguments.at(0), this->result,
                                   data.flags[1], data.arguments.size());
        }();
        for (auto &child : data.children) {
            if (!child) unsupported();
            copied.children.emplace_back(at<Copyable<Base>>(child.get()).copy().release());
        }
        auto result = std::make_unique<Compound>(this->type, this->result, std::move(copied));
        result->alias = this->alias;
        return result;
    }
};
static_assert(sizeof(Compound<Node, LogicalArgs>) == 96 && sizeof(Compound<CurrentNode, ScalarCall>) == 512);

template<class Data> Owned compound(const Module &m, uint8_t op, LogicalType type, Data args, const Text &name) {
    Owned expr;
    if (m.version == "v2.0.0") expr.reset(new Compound<Node, Data>(op, type, std::move(args)));
    else expr.reset(new Compound<CurrentNode, Data>(op, type, std::move(args)));
    at<Node>(expr.get()).alias = name;
    return expr;
}

// Column ordinals on the wire are local to one operator. The package
// addresses a column by the table that produced it, even across joins.
struct Columns {
    Types types;
    std::vector<Binding> bindings;

    void add(const LogicalType &type, uint64_t table, uint64_t index) {
        types.push_back(type);
        bindings.emplace_back(table, index);
    }
    void append(const Columns &other) {
        types.insert(types.end(), other.types.begin(), other.types.end());
        bindings.insert(bindings.end(), other.bindings.begin(), other.bindings.end());
    }
};

size_t width(View value, bool optional = false) {
    size_t n = number(value);
    if ((!n && !optional) || n > 4096) invalid();
    return n;
}
bool flag(View value) {
    if (value != "0" && value != "1") invalid();
    return value == "1";
}

struct Measure {
    Text name;
    bool distinct;
    uint64_t arg;
    Types arguments;
};

// No operator in this description is owned by the package. The addresses
// identify the original shape even if a callback replaces two identically
// typed scans. Validate each before inspecting its operator-specific fields.
struct Shape {
    Text header;
    const void *address = nullptr, *dummy = nullptr, *order = nullptr;
    uint8_t kind = 0, join = 0;
    uint64_t table = 0, cardinality = 0, rows = 0;
    bool estimated = false, has_limit = false, has_offset = false;
    std::vector<Shape> children;
    Columns output, join_input;
    // A package dummy scan has a placeholder INTEGER. It is absent from
    // the host schema and cannot be addressed by expressions on the wire.
    Types with_placeholders;
    std::vector<uint64_t> tags;
    Text function;
    std::vector<Text> names;
    std::vector<Measure> measures;
    size_t predicates = 0;
};

struct Plan {
    Bound statement;
    Shape shape;
    std::vector<uint64_t> tags;
    uint64_t next_table = 0;
    LogicalType dummy, boolean;

    Owned one() {
        auto result = std::make_unique<Indexed>(dummy_scan, next_table++);
        result->types.push_back(dummy);
        return Owned(result.release());
    }

    Owned read_values(Module &m, Shape &spec, View header, View &payload) {
        spec.rows = number(take(header, ':'));
        size_t n = width(header);
        if (!spec.rows || spec.rows > 65536 / n) invalid();
        auto scan = std::make_unique<Values>();
        scan->table = spec.table = next_table++;
        scan->cardinality = spec.rows;
        scan->children.push_back(one());
        spec.dummy = scan->children.front().get();
        for (size_t i = 0; i < spec.rows; ++i) {
            auto &expressions = scan->rows.emplace_back();
            for (size_t j = 0; j < n; ++j) {
                auto field = take(payload, '\n');
                uint64_t tag = number(take(field, ':'));
                auto value = literal(m, tag, field);
                if (i == 0) {
                    spec.tags.push_back(tag);
                    spec.output.add(value.type, spec.table, j);
                } else if (spec.tags[j] != tag) invalid();
                expressions.push_back(make_constant_expression(m, value, {}));
            }
        }
        scan->types = scan->expr_types = spec.output.types;
        return Owned(scan.release());
    }

    Owned read_scan(Module &m, Shape &spec, View header, View &payload) {
        size_t n = width(take(header, ':'), true);
        spec.function = decode(header);
        if (spec.function.empty()) invalid();
        spec.table = next_table++;
        for (size_t i = 0; i < n; ++i) {
            auto line = take(payload, '\n');
            uint64_t tag = number(take(line, ':'));
            spec.names.emplace_back(decode(line));
            spec.tags.push_back(tag);
            spec.output.add(plan_type(m, tag), spec.table, i);
        }
        auto scan = std::make_unique<Scan>(spec.function, spec.output.types, spec.names);
        scan->table = spec.table;
        return Owned(scan.release());
    }

    Owned read_expression(Module &m, const Columns &inputs, View &row, uint64_t tag, const Text &name, unsigned depth) const {
        if (depth >= 64) invalid();
        auto type = plan_type(m, tag);
        auto token = take(row, ',');
        auto op = token.empty() ? '\0' : token.front();
        if (op == 'r') {
            size_t index = number(token.substr(1));
            if (index >= inputs.types.size() || !(inputs.types[index] == type)) invalid();
            auto [table, column] = inputs.bindings[index];
            auto ref = make_column_ref(m, type, column, name);
            at<uint64_t>(ref.get(), 72) = table;
            return ref;
        }
        if (token == "a" || token == "o") {
            if (tag != IB_BOOL) invalid();
            LogicalArgs args;
            for (int i = 0; i < 2; ++i) args.children.push_back(read_expression(m, inputs, row, tag, {}, depth + 1));
            return compound(m, op == 'a' ? 50 : 51, type, std::move(args), name);
        }
        if (op == 'u') {
            size_t i = number(token.substr(1));
            uint64_t child_tag = number(take(row, ','));
            if (i >= std::size(unary_names) || (i < 3 ? tag != IB_BOOL : tag != IB_VARCHAR || tag != child_tag) ||
                (i == 2 && child_tag != IB_BOOL)) invalid();
            auto child = read_expression(m, inputs, row, child_tag, {}, depth + 1);
            if (i < 3) {
                LogicalArgs args;
                args.children.push_back(std::move(child));
                return compound(m, unary_types[i], type, std::move(args), name);
            }
            ScalarCall args(unary_names[i], type, type, false, 1);
            args.children.push_back(std::move(child));
            return compound(m, 141, type, std::move(args), name);
        }
        if (op == 'c' || op == 'm') {
            size_t i = number(token.substr(1));
            bool cmp = op == 'c';
            if (cmp ? (tag != IB_BOOL || i >= std::size(comparison_types)) : i >= std::size(math_names)) invalid();
            uint64_t child_tag = cmp ? number(take(row, ',')) : tag;
            auto operand = plan_type(m, child_tag);
            ScalarCall args(cmp ? comparison_names[i] : math_names[i], operand, type, cmp && i >= 6);
            for (int k = 0; k < 2; ++k) args.children.push_back(read_expression(m, inputs, row, child_tag, {}, depth + 1));
            return compound(m, cmp ? comparison_types[i] : 141, type, std::move(args), name);
        }
        return make_constant_expression(m, literal(m, tag, token), name);
    }

    Owned read_slot(Module &m, const Columns &inputs, View slot, uint64_t tag, const Text &name) const {
        Text terminated(slot);
        terminated += ',';
        View row = terminated;
        auto expression = read_expression(m, inputs, row, tag, name, 0);
        if (!row.empty()) invalid();
        return expression;
    }

    Owned read_predicate(Module &m, const Columns &inputs, View &payload) const {
        auto row = take(payload, '\n');
        if (number(take(row, ':')) != IB_BOOL) invalid();
        return read_slot(m, inputs, row, IB_BOOL, {});
    }

    // Only split comparisons whose operands refer to their respective
    // inputs. Other predicates use JoinCondition's arbitrary expression.
    static bool within(const void *expr, const Columns &side) {
        auto kind = at<Node>(expr).kind;
        if (kind == 31) return true;
        if (kind == 28) {
            Binding ref{at<uint64_t>(expr, 72), at<uint64_t>(expr, 80)};
            return std::find(side.bindings.begin(), side.bindings.end(), ref) != side.bindings.end();
        }
        if (kind != 30 && kind != 33 && kind != 34) return false;
        auto &children = kind == 33 ? at<ScalarCall>(expr, 72).children : at<LogicalArgs>(expr, 72).children;
        for (auto &child : children) if (!child || !within(child.get(), side)) return false;
        return true;
    }

    Owned read_join(Module &m, Shape &spec, View header, View &payload, unsigned depth) {
        size_t kind = number(take(header, ':'));
        if (kind >= std::size(join_types)) invalid();
        spec.join = join_types[kind];
        spec.predicates = width(header, true);
        spec.children.resize(2);
        auto left = read_node(m, spec.children[0], payload, depth + 1);
        auto right = read_node(m, spec.children[1], payload, depth + 1);
        auto &lhs = spec.children[0].output;
        auto &rhs = spec.children[1].output;
        spec.join_input = lhs;
        spec.join_input.append(rhs);
        spec.output = kind < 3 ? spec.join_input : lhs;
        std::unique_ptr<Product> product;
        if (!kind && !spec.predicates) {
            product = std::make_unique<Product>();
        } else {
            auto join = std::make_unique<Join>(spec.join);
            for (size_t i = 0; i < spec.predicates; ++i) {
                auto expr = read_predicate(m, spec.join_input, payload);
                auto &condition = join->conditions.emplace_back();
                auto &node = at<Node>(expr.get());
                if (node.kind == 33 && node.type != 141) {
                    auto &args = at<ScalarCall>(expr.get(), 72).children;
                    if (within(args[0].get(), lhs) && within(args[1].get(), rhs)) {
                        condition.left = std::move(args[0]);
                        condition.right = std::move(args[1]);
                        condition.comparison = node.type;
                        continue;
                    }
                }
                condition.left = std::move(expr);
            }
            product = std::move(join);
        }
        product->estimated = false;
        product->cardinality = 0;
        product->children.push_back(std::move(left));
        product->children.push_back(std::move(right));
        product->resolve();
        return Owned(product.release());
    }

    Owned read_group(Module &m, Shape &spec, View header, View &payload, Owned child) {
        auto n = width(take(header, ':'), true);
        auto count = width(header, true);
        if ((!n && !count) || n + count > 4096) invalid();
        spec.table = next_table;
        next_table += 2;
        const auto &inputs = spec.children[0].output;
        auto group = std::make_unique<Group>(spec.table);
        group->estimated = n == 0;
        group->cardinality = n ? 0 : 1;
        group->children.push_back(std::move(child));
        for (size_t i = 0; i < n; ++i) {
            auto field = take(payload, '\n');
            uint64_t tag = number(take(field, ':'));
            group->keys.push_back(read_slot(m, inputs, field, tag, {}));
            spec.tags.push_back(tag);
            spec.output.add(plan_type(m, tag), group->group, i);
        }
        for (size_t i = 0; i < count; ++i) {
            auto field = take(payload, '\n');
            uint64_t tag = number(take(field, ':'));
            Text name(take(field, ':'));
            bool distinct = flag(take(field, ':'));
            uint64_t arg = number(take(field, ':'));
            if (name != "min" && name != "max" && name != "sum" && name != "avg" &&
                name != "count" && name != "count_star") invalid();
            if ((name == "count_star") != (arg == 0) || (!arg && (!field.empty() || distinct))) invalid();
            auto type = plan_type(m, tag);
            Types args;
            if (arg) args.push_back(plan_type(m, arg));
            AggregateCall call(name, args, type, distinct);
            if (arg) call.children.push_back(read_slot(m, inputs, field, arg, {}));
            group->expressions.push_back(compound(m, 101, type, std::move(call), {}));
            spec.measures.push_back({name, distinct, arg, args});
            spec.tags.push_back(tag);
            spec.output.add(type, group->aggregate, i);
        }
        group->types = spec.output.types;
        return Owned(group.release());
    }

    Owned read_sort(Module &m, Shape &spec, View header, View &payload, Owned child) {
        auto n = width(take(header, ':'), true);
        auto count = take(header, ':');
        auto rows = count == "n" ? 0 : number(count);
        auto offset = number(header);
        spec.has_limit = count != "n";
        spec.has_offset = offset != 0;
        if (rows < 0 || offset < 0 || (!n && !spec.has_limit && !offset)) invalid();
        spec.output = spec.children[0].output;
        if (n) {
            auto order = std::make_unique<Order>(std::move(child));
            for (size_t i = 0; i < n; ++i) {
                auto field = take(payload, '\n');
                auto &key = order->keys.emplace_back();
                key.direction = flag(take(field, ':')) ? 3 : 2;
                key.nulls = flag(take(field, ':')) ? 2 : 3;
                uint64_t tag = number(take(field, ':'));
                spec.tags.push_back(tag);
                key.expression = read_slot(m, spec.output, field, tag, {});
            }
            spec.order = order.get();
            child.reset(order.release());
        }
        if (spec.has_limit || spec.has_offset) {
            auto cut = std::make_unique<Limit>(std::move(child));
            cut->count.kind = spec.has_limit;
            cut->count.rows = rows;
            cut->offset.kind = spec.has_offset;
            cut->offset.rows = offset;
            child.reset(cut.release());
        }
        return child;
    }

    Owned read_unary(Module &m, Shape &spec, View header, View &payload, unsigned depth) {
        spec.children.resize(1);
        auto child = read_node(m, spec.children[0], payload, depth + 1);
        const auto &inputs = spec.children[0].output;
        if (spec.header[0] == 'S') return read_sort(m, spec, header, payload, std::move(child));
        if (spec.header[0] == 'G') return read_group(m, spec, header, payload, std::move(child));
        auto n = width(header);
        if (spec.header[0] == '?') {
            auto where = std::make_unique<Filter>(std::move(child));
            spec.output = inputs;
            spec.predicates = n;
            for (size_t i = 0; i < n; ++i) where->expressions.push_back(read_predicate(m, inputs, payload));
            return Owned(where.release());
        }
        if (spec.header[0] != 'P') invalid();
        spec.table = next_table++;
        auto project = std::make_unique<Indexed>(projection, spec.table);
        project->estimated = spec.children[0].estimated;
        project->cardinality = spec.children[0].cardinality;
        project->children.push_back(std::move(child));
        for (size_t i = 0; i < n; ++i) {
            auto field = take(payload, '\n');
            uint64_t tag = number(take(field, ':'));
            auto name = decode(take(field, ':'));
            project->expressions.push_back(read_slot(m, inputs, field, tag, name));
            spec.tags.push_back(tag);
            spec.names.push_back(std::move(name));
            spec.output.add(plan_type(m, tag), spec.table, i);
        }
        project->types = spec.output.types;
        return Owned(project.release());
    }

    Owned read_node(Module &m, Shape &spec, View &payload, unsigned depth) {
        if (depth >= 64) invalid();
        auto header = take(payload, '\n');
        if (header.empty()) invalid();
        spec.header = Text(header) + "\n";
        header.remove_prefix(1);
        Owned node;
        switch (spec.header[0]) {
        case '.':
            if (!header.empty()) invalid();
            spec.table = next_table;
            node = one();
            break;
        case '@': node = read_values(m, spec, header, payload); break;
        case '#': node = read_scan(m, spec, header, payload); break;
        case 'J': node = read_join(m, spec, header, payload, depth); break;
        default: node = read_unary(m, spec, header, payload, depth); break;
        }
        if (spec.output.types.size() > 4096) invalid();
        auto &op = at<Operator>(node.get());
        if (op.types != spec.output.types) spec.with_placeholders = op.types;
        spec.address = node.get();
        spec.kind = op.kind;
        spec.estimated = op.estimated;
        spec.cardinality = op.cardinality;
        return node;
    }

    Plan(Module &m, View payload) : dummy(make_type(m, IB_INTEGER)), boolean(make_type(m, IB_BOOL)) {
        if (payload.empty() || payload.front() != '!') invalid();
        payload.remove_prefix(1);
        auto n = width(take(payload, '\n'));
        for (size_t i = 0; i < n; ++i) {
            auto row = take(payload, '\n');
            uint64_t tag = number(take(row, ':'));
            tags.push_back(tag);
            statement.names.push_back(decode(row));
        }
        statement.plan = read_node(m, shape, payload, 0);
        if (!payload.empty() || shape.output.types.size() != tags.size()) invalid();
        for (size_t i = 0; i < tags.size(); ++i)
            if (!(shape.output.types[i] == plan_type(m, tags[i]))) invalid();
        // The bound statement and the root share the same type descriptors.
        statement.types = shape.output.types;
    }

    static void write_expression(Text &out, const void *expr, const LogicalType &type, uint64_t tag,
                                 const Columns &inputs, unsigned depth = 0) {
        if (depth >= 64 || !expr || !(expression_type(expr) == type) || at<void *>(expr, 64)) unsupported();
        auto op = at<uint8_t>(expr, 8);
        auto kind = at<uint8_t>(expr, 9);
        if (auto *value = constant_value(expr)) {
            if (op != 75 || !(value->type == type)) unsupported();
            write_literal(out, tag, *value);
        } else if (kind == 28) {
            if (op != 228 || at<uint64_t>(expr, 88)) unsupported();
            Binding binding{at<uint64_t>(expr, 72), at<uint64_t>(expr, 80)};
            auto it = std::find(inputs.bindings.begin(), inputs.bindings.end(), binding);
            size_t index = it - inputs.bindings.begin();
            if (index >= inputs.types.size() || !(inputs.types[index] == type)) unsupported();
            out += "r" + std::to_string(index);
        } else if (kind == 34 || (kind == 33 && at<ScalarCall>(expr, 72).children.size() == 1)) {
            auto &children = kind == 34 ? at<LogicalArgs>(expr, 72).children : at<ScalarCall>(expr, 72).children;
            if (children.size() != 1 || !children.front()) unsupported();
            auto operand = expression_type(children.front().get());
            Module schema;
            uint64_t child_tag = read_type(schema, &operand);
            if (!(plan_type(schema, child_tag) == operand)) unsupported();
            size_t i = 0;
            if (kind == 34) {
                while (i < 3 && unary_types[i] != op) ++i;
                if (i == 3 || tag != IB_BOOL || (i == 2 && child_tag != IB_BOOL)) unsupported();
            } else {
                auto &fn = at<ScalarCall>(expr, 72);
                if (op != 141 || tag != IB_VARCHAR || child_tag != tag || fn.signature.path.empty()) unsupported();
                i = fn.signature.path.back() == "upper" ? 3 : 4;
                fn.check(unary_names[i], type, type, false, 1);
            }
            out += "u" + std::to_string(i) + "," + std::to_string(child_tag) + ",";
            write_expression(out, children[0].get(), operand, child_tag, inputs, depth + 1);
        } else if (kind == 30 || kind == 33) {
            const auto &children = kind == 30 ? at<LogicalArgs>(expr, 72).children : at<ScalarCall>(expr, 72).children;
            if (children.size() != 2 || !children[0] || !children[1]) unsupported();
            uint64_t child_tag = tag;
            LogicalType operand = type;
            if (kind == 30) {
                if (tag != IB_BOOL || (op != 50 && op != 51)) unsupported();
                out += op == 50 ? "a" : "o";
            } else {
                auto &fn = at<ScalarCall>(expr, 72);
                if (op == 141) {
                    size_t i = 0;
                    while (i < std::size(math_names) && (fn.signature.path.empty() ||
                           fn.signature.path.back() != math_names[i])) ++i;
                    if (i == std::size(math_names)) unsupported();
                    fn.check(math_names[i], operand, type, false);
                    out += "m" + std::to_string(i);
                } else {
                    size_t i = 0;
                    while (i < std::size(comparison_types) && comparison_types[i] != op) ++i;
                    if (i == std::size(comparison_types) || tag != IB_BOOL) unsupported();
                    operand = expression_type(children[0].get());
                    fn.check(comparison_names[i], operand, type, i >= 6);
                    Module schema;
                    child_tag = read_type(schema, &operand);
                    if (!(plan_type(schema, child_tag) == operand)) unsupported();
                    out += "c" + std::to_string(i) + "," + std::to_string(child_tag);
                }
            }
            for (auto &child : children) {
                out += ',';
                write_expression(out, child.get(), operand, child_tag, inputs, depth + 1);
            }
        } else unsupported();
    }

    void check_dummy(const void *ptr, uint64_t index) const {
        auto &one = at<Indexed>(ptr);
        if (one.kind != dummy_scan || !one.children.empty() || !one.expressions.empty() ||
            one.table != index || one.types.size() != 1 || !(one.types[0] == dummy) ||
            !one.estimated || one.cardinality != 1) unsupported();
    }

    void write_values(Text &out, const Shape &spec, const Values &scan) const {
        if (scan.table != spec.table || scan.expr_types != spec.output.types || scan.rows.size() != spec.rows ||
            scan.children.size() != 1 || scan.children[0].get() != spec.dummy || !scan.expressions.empty()) unsupported();
        check_dummy(spec.dummy, spec.table + 1);
        for (auto &row : scan.rows) {
            if (row.size() != spec.tags.size()) unsupported();
            for (size_t i = 0; i < row.size(); ++i) {
                auto *expr = row[i].get();
                if (!expr || !constant_value(expr)) unsupported();
                out += std::to_string(spec.tags[i]) + ":";
                write_expression(out, expr, spec.output.types[i], spec.tags[i], {});
                out += '\n';
            }
        }
    }

    void write_join(Text &out, const Shape &spec, const Join &join) const {
        if (join.type != spec.join || join.mark != UINT64_MAX || !join.left_map.empty() || !join.right_map.empty() ||
            join.conditions.size() != spec.predicates || !join.marks.empty() || !join.duplicates.empty() ||
            join.flipped || !join.convert_mark || join.pushdown) unsupported();
        for (auto &cond : join.conditions) {
            if (!cond.left || cond.left_stats || cond.right_stats) unsupported();
            out += "1:";
            if (cond.comparison) {
                size_t i = 0;
                while (i < std::size(comparison_types) && comparison_types[i] != cond.comparison) ++i;
                if (i == std::size(comparison_types) || !cond.right) unsupported();
                auto type = expression_type(cond.left.get());
                Module schema;
                uint64_t tag = read_type(schema, &type);
                if (!(plan_type(schema, tag) == type)) unsupported();
                out += "c" + std::to_string(i) + "," + std::to_string(tag) + ",";
                write_expression(out, cond.left.get(), type, tag, spec.join_input);
                out += ',';
                write_expression(out, cond.right.get(), type, tag, spec.join_input);
                if (!within(cond.left.get(), spec.children[0].output) ||
                    !within(cond.right.get(), spec.children[1].output)) unsupported();
            } else {
                if (cond.right) unsupported();
                write_expression(out, cond.left.get(), boolean, IB_BOOL, spec.join_input);
            }
            out += '\n';
        }
    }

    void write_group(Text &out, const Shape &spec, const Group &group) const {
        if (group.group != spec.table || group.aggregate != spec.table + 1 || group.grouping != UINT64_MAX ||
            group.keys.size() != spec.tags.size() - spec.measures.size() || group.expressions.size() != spec.measures.size() ||
            !group.sets.empty() || !group.grouping_functions.empty() || !group.stats.empty() || group.validity) unsupported();
        const auto &inputs = spec.children[0].output;
        for (size_t i = 0; i < group.keys.size(); ++i) {
            out += std::to_string(spec.tags[i]) + ":";
            write_expression(out, group.keys[i].get(), spec.output.types[i], spec.tags[i], inputs);
            out += '\n';
        }
        for (size_t i = 0; i < spec.measures.size(); ++i) {
            auto &measure = spec.measures[i];
            auto k = group.keys.size() + i;
            auto &type = spec.output.types[k];
            auto *expr = group.expressions[i].get();
            if (!expr || at<Node>(expr).type != 101 || at<Node>(expr).kind != 25 || at<Node>(expr).stats ||
                !(expression_type(expr) == type)) unsupported();
            auto &call = at<AggregateCall>(expr, 72);
            call.check(measure.name, measure.arguments, type, measure.distinct);
            out += std::to_string(spec.tags[k]) + ":" + measure.name + (measure.distinct ? ":1:" : ":0:") +
                   std::to_string(measure.arg) + ":";
            if (measure.arg)
                write_expression(out, call.children[0].get(), measure.arguments[0], measure.arg, inputs);
            out += '\n';
        }
    }

    void write_sort(Text &out, const Shape &spec, const Operator &op) const {
        auto *parent = &op;
        Text count = "n", offset = "0";
        if (spec.has_limit || spec.has_offset) {
            auto &cut = static_cast<const Limit &>(op);
            if (cut.unpruned || cut.count.rows > INT64_MAX || cut.offset.rows > INT64_MAX) unsupported();
            cut.count.check(spec.has_limit);
            cut.offset.check(spec.has_offset);
            if (spec.has_limit) count = std::to_string(cut.count.rows);
            offset = std::to_string(cut.offset.rows);
            if (spec.order) {
                if (cut.children[0].get() != spec.order) unsupported();
                parent = &at<Operator>(spec.order);
            }
        }
        out += "S" + std::to_string(spec.tags.size()) + ":" + count + ":" + offset + "\n";
        if (spec.order && (parent != spec.order || parent->kind != order_by || parent->types != op.types ||
            parent->estimated != op.estimated || parent->cardinality != op.cardinality ||
            !parent->expressions.empty() || parent->children.size() != 1)) unsupported();
        write_node(out, spec.children[0], parent->children[0]);
        if (!spec.order) return;
        auto &order = static_cast<const Order &>(*parent);
        if (order.keys.size() != spec.tags.size() || !order.projection_map.empty()) unsupported();
        for (size_t i = 0; i < spec.tags.size(); ++i) {
            auto &key = order.keys[i];
            if ((key.direction != 2 && key.direction != 3) || (key.nulls != 2 && key.nulls != 3) || key.stats)
                unsupported();
            out += key.direction == 3 ? "1:" : "0:";
            out += key.nulls == 2 ? "1:" : "0:";
            out += std::to_string(spec.tags[i]) + ":";
            Module schema;
            write_expression(out, key.expression.get(), plan_type(schema, spec.tags[i]), spec.tags[i], spec.output);
            out += '\n';
        }
    }

    void write_node(Text &out, const Shape &spec, const Owned &ptr) const {
        if (!ptr || ptr.get() != spec.address) unsupported();
        auto &op = at<Operator>(ptr.get());
        if (op.kind != spec.kind || op.estimated != spec.estimated || op.cardinality != spec.cardinality) unsupported();
        if (op.kind == dummy_scan) {
            check_dummy(ptr.get(), spec.table);
            out += spec.header;
            return;
        }
        if (op.types != (spec.with_placeholders.empty() ? spec.output.types : spec.with_placeholders)) unsupported();
        if (op.kind != expression_get && op.children.size() != spec.children.size()) unsupported();
        if (op.kind != projection && op.kind != filter && op.kind != group_by && !op.expressions.empty()) unsupported();
        if (op.kind == limit || op.kind == order_by) {
            write_sort(out, spec, op);
            return;
        }
        out += spec.header;
        for (size_t i = 0; i < spec.children.size(); ++i) write_node(out, spec.children[i], op.children[i]);
        switch (op.kind) {
        case logical_get:
            static_cast<const Scan &>(op).check(spec.table, spec.function, spec.output.types, spec.names);
            for (size_t i = 0; i < spec.tags.size(); ++i) {
                out += std::to_string(spec.tags[i]) + ":";
                encode(out, spec.names[i]);
                out += '\n';
            }
            return;
        case expression_get: write_values(out, spec, static_cast<const Values &>(op)); return;
        case comparison_join: write_join(out, spec, static_cast<const Join &>(op)); return;
        case cross_product: return;
        case group_by: write_group(out, spec, static_cast<const Group &>(op)); return;
        case filter:
            if (!static_cast<const Filter &>(op).projection_map.empty() || op.expressions.size() != spec.predicates)
                unsupported();
            for (auto &expr : op.expressions) {
                out += "1:";
                write_expression(out, expr.get(), boolean, IB_BOOL, spec.children[0].output);
                out += '\n';
            }
            return;
        case projection:
            if (op.expressions.size() != spec.tags.size() || static_cast<const Indexed &>(op).table != spec.table)
                unsupported();
            for (size_t i = 0; i < spec.tags.size(); ++i) {
                auto *expr = op.expressions[i].get();
                if (!expr) unsupported();
                auto &alias = at<Node>(expr).alias;
                if (!alias.empty() && alias != spec.names[i] &&
                    (&spec != &shape || alias != statement.names[i])) unsupported();
                out += std::to_string(spec.tags[i]) + ":";
                encode(out, spec.names[i]);
                out += ':';
                write_expression(out, expr, spec.output.types[i], spec.tags[i], spec.children[0].output);
                out += '\n';
            }
            return;
        default: unsupported();
        }
    }

    Text result() const {
        auto &s = statement;
        if (!s.plan || s.set_operation || !s.binders.empty() || !s.children.empty() || !s.originals.empty() ||
            s.types != shape.output.types || s.names.size() != tags.size()) unsupported();
        Text result = "!" + std::to_string(tags.size()) + "\n";
        for (size_t i = 0; i < tags.size(); ++i) {
            result += std::to_string(tags[i]) + ":";
            encode(result, s.names[i]);
            result += '\n';
        }
        write_node(result, shape, s.plan);
        return result;
    }
};
}

std::shared_ptr<void> make_operator_binder(void *client) {
    // This borrowed binder cannot become the parent of a package-owned
    // binder with a lifetime or a private catalog outside this callback.
    struct Holder { Binder binder; explicit Holder(void *client) : binder(client) {} };
    auto holder = std::make_shared<Holder>(client);
    return {holder, &holder->binder};
}
void check_operator_binder(void *binder) {
    at<Binder>(binder).global->properties.check();
}

void capture_planner(Module &m, const PlanMethod *methods, size_t count, Shared info) {
    if (count != 2 && count != 3) invalid();
    if (count == 3 && methods[0]) planning(m).pre_bind.push_back({methods[0], info});
    if (auto value = methods[count - 1]) planning(m).sql_value.push_back({value, info});
    if (auto post = methods[count - 2]) planning(m).bound.push_back({post, std::move(info)});
}
void capture_optimizer(Module &m, PlanMethod optimize, PlanMethod pre, Shared info) {
    if (pre) planning(m).before.push_back({pre, info});
    if (optimize) planning(m).after.push_back({optimize, std::move(info)});
}

void publish_planning(Module &m) {
    if (!m.planning_state) return;
    auto state = std::static_pointer_cast<Planning>(m.planning_state);
    if (!state->pre_bind.empty() && !has_statement_parser(m))
        m.skip(m.name, "pre-bind observers require supported SELECT expressions");
    if (!state->bound.empty() || !state->before.empty() || !state->after.empty())
        m.skip(m.name, "planner and optimizer hooks support projections, filters, joins, aggregates and "
                       "ordering over scans, VALUES or dummy inputs with supported expressions");
    add_hook(m, "planning", [&m, state](const Text &action, const Text &key, const Text &payload) -> std::optional<Text> {
        if (action == "pre_bind" && key == "query") {
            pre_bind(m, *state, payload);
            return {};
        }
        if (action == "sql_value" && payload.empty()) return sql_value(m, *state, key);
        if (key != "projection") return {};
        bool post = action == "post_bind";
        if (!post && action != "pre_optimize" && action != "optimize") return {};
        auto &callbacks = post ? state->bound : action == "pre_optimize" ? state->before : state->after;
        if (callbacks.empty()) return {};
        std::optional<Context> local;
        auto observer = profile_context(m);
        auto &context = observer ? *observer : local.emplace(m, Context::Role::bind);
        auto binder = std::make_shared<Binder>(context.client());
        Optimizer optimizer{context.client(), binder.get()};
        // Destructors of replacement expressions may still borrow the client
        // and binder, including when a later callback rejects the statement.
        Plan plan(m, payload);
        binder->global->next_table = plan.next_table;
        for (auto &callback : callbacks) {
            Input input{context.client(), post ? static_cast<void *>(binder.get()) : &optimizer, callback.info.get()};
            if (post) reinterpret_cast<void (*)(Input &, Bound &)>(callback.call)(input, plan.statement);
            else reinterpret_cast<void (*)(Input &, Owned &)>(callback.call)(input, plan.statement.plan);
            if (!plan.statement.plan) unsupported();
        }
        binder->global->properties.check();
        auto result = plan.result();
        if (result == payload) return {};
        return result;
    });
}
}

// Imported registration methods receive a caller-owned nontrivial argument
// by address. Packages that carry these methods themselves instead populate
// the callback manager snapshot read by check_config_services.
namespace duckdb {
struct DBConfig;
struct ClientContext;
#define EXPORT __attribute__((visibility("default")))
struct Binder {
    EXPORT ibcpp::StatementProperties &GetStatementProperties();
    EXPORT uint64_t GenerateTableIndex();
};
ibcpp::StatementProperties &Binder::GetStatementProperties() {
    return ibcpp::at<ibcpp::Binder>(this).global->properties;
}
uint64_t Binder::GenerateTableIndex() {
    return ibcpp::at<ibcpp::Binder>(this).global->next_table++;
}
struct PlannerExtension {
    ibcpp::PlanMethod methods[3];
    std::shared_ptr<void> info;
    EXPORT static void Register(DBConfig &, PlannerExtension);
};
struct OptimizerExtension {
    ibcpp::PlanMethod optimize, pre;
    std::shared_ptr<void> info;
    EXPORT static void Register(DBConfig &, OptimizerExtension);
};
struct Optimizer {
    ClientContext *context;
    EXPORT ClientContext &GetContext();
};
ClientContext &Optimizer::GetContext() { return *context; }

static ibcpp::Module &owner(DBConfig &c) {
    return ibcpp::connection_module(reinterpret_cast<unsigned char *>(&c) - 16);
}
void PlannerExtension::Register(DBConfig &config, PlannerExtension entry) {
    auto &m = owner(config);
    size_t n = m.version == "v2.0.0" ? 2 : 3;
    ibcpp::capture_planner(m, entry.methods, n, ibcpp::at<std::shared_ptr<void>>(&entry, n * sizeof(void *)));
}
void OptimizerExtension::Register(DBConfig &config, OptimizerExtension entry) {
    ibcpp::capture_optimizer(owner(config), entry.optimize, entry.pre, entry.info);
}
#undef EXPORT
}
