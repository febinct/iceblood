#include "custom_cast.hpp"
#include "operator.hpp"
#include <cstdlib>
#include "planning.hpp"
#include "scan_filter_writer.hpp"
#include "planning_types.hpp"
#include "planning_lambda.hpp"
#include "profiling.hpp"
#include "catalog.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "expression_node.hpp"
#include "scalar.hpp"
#include "storage.hpp"
#include "table_callbacks.hpp"
#include "syntax.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include <algorithm>
#include <array>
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
constexpr uint8_t projection = 1, filter = 2, group_by = 3, window = 4, logical_unnest = 5, limit = 6, order_by = 7,
                  top_n = 8, logical_get = 25, expression_get = 28, dummy_scan = 29, empty_result = 30, cte_ref = 31,
                  comparison_join = 52, cross_product = 54, asof_join = 56,
                  set_union = 75, set_except = 76, set_intersect = 77, recursive_cte = 78, materialized_cte = 79;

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
        if (kind == dummy_scan || kind == logical_get || kind == cte_ref) {
            if (!children.empty() || !expressions.empty()) unsupported();
        } else if (kind == comparison_join || kind == cross_product || kind == asof_join ||
                   (kind >= set_union && kind <= materialized_cte)) {
            if (children.size() != 2 || !children[0] || !children[1]) unsupported();
        } else if (children.size() != 1 || !children[0]) unsupported();
        if (kind == projection && expressions.size() != types.size()) unsupported();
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

struct Window : Indexed {
    explicit Window(uint64_t table) : Indexed(window, table) {}
    Text name() const override { return "WINDOW"; }
    std::vector<Binding> bindings() override {
        auto columns = at<Operator>(children.at(0).get()).bindings();
        for (size_t i = 0; i < expressions.size(); ++i) columns.emplace_back(table, i);
        return columns;
    }
    void resolve() override {
        types = at<Operator>(children.at(0).get()).types;
        Operator::resolve();
    }
};

// Both operators append one column per expression to the input schema.
struct Unnest : Window {
    explicit Unnest(uint64_t table) : Window(table) { kind = logical_unnest; }
    Text name() const override { return "UNNEST"; }
};
static_assert(sizeof(Unnest) == 112);

struct SetOperation : Indexed {
    uint64_t count;
    bool all, unordered = false;
    SetOperation(uint8_t kind, uint64_t table, uint64_t count, bool all)
        : Indexed(kind, table), count(count), all(all) {}
    Text name() const override { return kind == set_union ? "UNION" : kind == set_except ? "EXCEPT" : "INTERSECT"; }
    void resolve() override { types = at<Operator>(children.at(0).get()).types; }
};

struct Correlated { Binding binding; LogicalType type; Text name; uint64_t depth; };
struct Materialized : Operator {
    Text label;
    uint64_t table, count;
    std::vector<Correlated> correlated;
    uint64_t delim = UINT64_C(1) << 63;
    uint8_t materialize = 2;
    std::unique_ptr<std::pair<uint64_t, uint64_t>> dependency;
    Materialized() : Operator(materialized_cte) {}
    Text name() const override { return "CTE"; }
    std::vector<uint64_t> table_indexes() const override { return {table}; }
    std::vector<Binding> bindings() override { return at<Operator>(children.at(1).get()).bindings(); }
    void resolve() override { types = at<Operator>(children.at(1).get()).types; }
};

struct Recursive : Operator {
    Text label;
    uint64_t table, count;
    std::vector<Correlated> correlated;
    bool all, recurring;
    std::vector<Owned> keys, aggregates;
    Types internal;

    Recursive() : Operator(recursive_cte) {}
    Text name() const override { return "REC_CTE"; }
    std::vector<uint64_t> table_indexes() const override { return {table}; }
    std::vector<Binding> bindings() override {
        std::vector<Binding> columns;
        for (size_t i = 0; i < count; ++i) columns.emplace_back(table, i);
        return columns;
    }
    void resolve() override { types = at<Operator>(children.at(0).get()).types; }
};
static_assert(sizeof(Recursive) == 256);

struct CTERef : Operator {
    std::vector<Text> names;
    uint64_t table, source;
    Types schema;
    uint64_t correlated = 0;
    bool recurring = false;
    CTERef() : Operator(cte_ref) {}
    Text name() const override { return "CTE_SCAN"; }
    std::vector<uint64_t> table_indexes() const override { return {table}; }
    std::vector<Binding> bindings() override {
        std::vector<Binding> columns;
        for (size_t i = 0; i < types.size(); ++i) columns.emplace_back(table, i);
        return columns;
    }
    void resolve() override { types = schema; }
};
static_assert(sizeof(Window) == 112 && sizeof(SetOperation) == 128 &&
              sizeof(Materialized) == 200 && sizeof(CTERef) == 184);

// A callback may set a projection map and immediately ask the same
// operator to resolve its schema before constructing a parent node.
template<class T>
std::vector<T> project_columns(const std::vector<T> &input, const std::vector<uint64_t> &map) {
    if (map.empty()) return input;
    if (map.size() > 4096) unsupported();
    std::vector<T> result;
    result.reserve(map.size());
    for (auto i : map) {
        if (i >= input.size()) unsupported();
        result.push_back(input[i]);
    }
    return result;
}

struct PassThrough : Operator {
    PassThrough(uint8_t kind, Owned child) : Operator(kind) {
        children.push_back(std::move(child));
        types = input().types;
        estimated = input().estimated;
        cardinality = input().cardinality;
    }
    Operator &input() {
        if (children.size() != 1 || !children[0]) unsupported();
        return at<Operator>(children[0].get());
    }
    void resolve() override { types = input().types; }
    std::vector<Binding> bindings() override { return input().bindings(); }
};
struct Filter : PassThrough {
    std::vector<uint64_t> projection_map;
    explicit Filter(Owned input) : PassThrough(filter, std::move(input)) {}
    Text name() const override { return "FILTER"; }
    void resolve() override { types = project_columns(input().types, projection_map); }
    std::vector<Binding> bindings() override { return project_columns(input().bindings(), projection_map); }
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

// BoundTableFunction::GetSignature reads the declaration through its
// shared owner even when no arguments were passed. A host scan exposes
// its name and an empty signature, without native catalog or scan hooks.
struct HostScanDefinition {
    virtual ~HostScanDefinition() = default;
    Text name, extra;
    std::vector<Text> path;
    Text empty;
    std::vector<std::array<uint8_t, 64>> parameters;
    Shared kwargs;
    LogicalType result;
    tables::Behavior callbacks{};
    explicit HostScanDefinition(const Text &fn) : name(fn), path{"system", "main", fn} {}
};
static_assert(sizeof(HostScanDefinition) == 496);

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
    void check(uint64_t index, const Text &fn, const Types &schema, const std::vector<Text> &labels,
               const std::shared_ptr<const HostScanDefinition> &declared) const {
        // Check every pushdown field before retaining the original scan.
        if (table != index || !children.empty() || !expressions.empty() || types != schema || returned != schema ||
            names != labels || estimated || cardinality || columns.size() != schema.size() ||
            signature.path != std::vector<Text>{"system", "main", fn} || !signature.empty.empty() ||
            !signature.extra.empty() || !signature.args.empty() || signature.positional || !signature.named.empty() ||
            signature.result.id() || definition != declared || !declared || declared->name != fn ||
            declared->path != signature.path || !declared->empty.empty() || !declared->extra.empty() ||
            !declared->parameters.empty() || declared->kwargs || declared->result.id() ||
            bind || info || !virtual_columns.empty() || !projections.empty() ||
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
    void resolve() override { types = project_columns(input().types, projection_map); }
    std::vector<Binding> bindings() override { return project_columns(input().bindings(), projection_map); }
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

// Additional logical operators that can be returned by a package.
struct TopN : Operator {
    std::vector<OrderKey> keys;
    uint64_t count, offset;
    std::optional<uint64_t> unpruned;
    Shared dynamic;
};
struct EmptyResult : Operator {
    Types schema;
    std::vector<Binding> columns;
};
static_assert(sizeof(TopN) == 176 && sizeof(EmptyResult) == 152);

struct Group : Operator {
    uint64_t group, aggregate, grouping = UINT64_MAX;
    std::vector<Owned> keys;
    std::vector<std::set<uint64_t>> sets;
    std::vector<std::vector<uint64_t>> grouping_functions;
    std::vector<Owned> stats;
    uint8_t validity = 0;

    explicit Group(uint64_t table) : Operator(group_by), group(table), aggregate(table + 1) {}
    Text name() const override { return "AGGREGATE"; }
    std::vector<uint64_t> table_indexes() const override {
        if (grouping != UINT64_MAX) return {group, aggregate, grouping};
        return {group, aggregate};
    }
    std::vector<Binding> bindings() override {
        std::vector<Binding> result;
        for (size_t i = 0; i < keys.size(); ++i) result.emplace_back(group, i);
        for (size_t i = 0; i < expressions.size(); ++i) result.emplace_back(aggregate, i);
        for (size_t i = 0; i < grouping_functions.size(); ++i) result.emplace_back(grouping, i);
        return result;
    }
    void resolve() override {
        for (auto &key : keys) types.push_back(expression_type(key.get()));
        Operator::resolve();
        for (size_t i = 0; i < grouping_functions.size(); ++i) types.push_back(make_type(Module{}, IB_BIGINT));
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
// INNER, LEFT, OUTER, SEMI, ANTI, MARK (IN), SINGLE, ASOF INNER/LEFT, MARK (EXISTS), ASOF RIGHT/FULL.
constexpr uint8_t join_types[] = {3, 1, 4, 5, 6, 7, 8, 3, 1, 7, 2, 4};
struct Join : Product {
    uint8_t type; // Reuses the tail padding after Operator::estimated.
    uint64_t mark = UINT64_MAX;
    std::vector<uint64_t> left_map, right_map;
    std::vector<Condition> conditions;
    Types marks;
    std::vector<Owned> duplicates;
    bool flipped = false, convert_mark = true;
    Owned pushdown;

    Join(uint8_t type, bool asof) : Product(asof ? asof_join : comparison_join), type(type) {}
    Text name() const override { return kind == asof_join ? "ASOF_JOIN" : Product::name(); }
    std::vector<uint64_t> table_indexes() const override {
        if (type == 7) return {mark};
        return {};
    }
    bool both_sides() const override { return type < 5 || type == 8; }
    template<class T, class Get>
    std::vector<T> projected(Get get) {
        if (children.size() != 2 || !children[0] || !children[1] || !type || type > 10) unsupported();
        std::vector<T> result;
        if (type != 9 && type != 10) result = project_columns(get(at<Operator>(children[0].get())), left_map);
        if (both_sides() || type == 9 || type == 10) {
            auto right = project_columns(get(at<Operator>(children[1].get())), right_map);
            result.insert(result.end(), right.begin(), right.end());
        }
        return result;
    }
    std::vector<Binding> bindings() override {
        auto columns = projected<Binding>([](Operator &op) { return op.bindings(); });
        if (type == 7) columns.emplace_back(mark, 0);
        return columns;
    }
    void resolve() override {
        types = projected<LogicalType>([](Operator &op) -> const Types & { return op.types; });
        if (type == 7) types.push_back(make_type(Module{}, IB_BOOL));
    }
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

// Opt in per process. Record invocation before entering a package, so an
// exception or a veto cannot look like an unsupported plan. No SQL or values.
void trace(const Module &m, const Text &phase, const char *event, const Text &detail) {
    const auto *enabled = std::getenv("ICEBLOOD_TRACE_PLANNING");
    if (!enabled || View(enabled) != "1") return;
    std::fprintf(stderr, "DuckDB planning: %.200s %s %s %.128s\n", m.name.c_str(), phase.c_str(), event, detail.c_str());
}

// Use the package parser or the host SELECT adapter for a pre-bind AST. An
// extension can reject a statement or prepare catalog state. A changed
// AST cannot be replaced with a query string after parameter extraction.
void pre_bind(Module &m, const Planning &hooks, const Text &sql) {
    if (hooks.pre_bind.empty()) return;
    Context context(m, Context::Role::bind);
    auto stmt = parse_statement(m, context.client(), sql);
    if (!stmt || at<uint8_t>(stmt.get(), 8) != 1) {
        trace(m, "pre_bind", "unsupported", "statement");
        return;
    }
    using Render = Text (*)(void *);
    auto render = at<Render>(at<void *>(stmt.get()), 16);
    auto original = render(stmt.get());
    auto binder = std::make_shared<Binder>(context.client());
    size_t index = 0;
    for (auto &callback : hooks.pre_bind) {
        trace(m, "pre_bind", "callback", std::to_string(index++));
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
    size_t index = 0;
    for (auto &callback : hooks.sql_value) {
        trace(m, "sql_value", "callback", std::to_string(index++));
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
LogicalType plan_leaf(Module &m, uint64_t tag) {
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
    return make_value(plan_leaf(m, tag), v);
}

void write_literal(Text &out, uint64_t tag, const Value &v) {
    if (v.is_null) {
        out += 'n';
        return;
    }
    if (tag >= IB_NESTED(0)) unsupported();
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
// Logical cast expressions carry binding information for planner inspection.
// Actual conversion is performed by Iceblood after validating the rewrite.
template<class Bound> struct CastData {
    LogicalType source, target;
    Bound bound{};
    bool trying, default_cast = true;
    CastData(LogicalType source, LogicalType target, bool trying)
        : source(source), target(target), trying(trying) {}
    virtual ~CastData() = default;
    virtual Owned copy() const { return Owned(new CastData(source, target, trying)); }
    virtual bool equals(const CastData &other) const {
        return trying == other.trying && source == other.source && target == other.target;
    }
    virtual bool cacheable() const { return true; }
};

template<class Bound> bool cast_mode(const Owned &ptr, LogicalType from, LogicalType to) {
    CastData<Bound> sample(from, to, false);
    if (!ptr || at<void *>(ptr.get()) != at<void *>(&sample)) unsupported();
    auto &data = at<CastData<Bound>>(ptr.get());
    auto &b = data.bound;
    if (!data.default_cast || !(data.source == from) || !(data.target == to) ||
        b.function || b.init || b.data || b.statistics) unsupported();
    if constexpr (std::is_same_v<Bound, cast_abi::Current>) if (b.stability) unsupported();
    return data.trying;
}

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
        : ScalarCall(op, Types(arity, operand), type, distinct, arity == 2) {}
    ScalarCall(const Text &op, Types args, const LogicalType &type, bool distinct, bool infix)
        : arguments(std::move(args)), result(type), is_operator(infix) {
        flags[1] = distinct;
        signature.path = {"system", "main", op};
        signature.args = arguments;
        signature.positional = arguments.size();
        signature.result = type;
    }
    void check(const Text &op, const LogicalType &operand, const LogicalType &type, bool distinct, size_t arity = 2) const {
        check(op, Types(arity, operand), type, distinct, arity == 2, false);
    }
    void check(const Text &op, const Types &inputs, const LogicalType &type, bool distinct, bool infix, bool cast, bool bound = false, size_t captures = 0) const {
        for (size_t i = 0; i < sizeof(flags); ++i) if (flags[i] != (i == 1 && distinct)) unsupported();
        for (auto callback : callbacks) if (callback) unsupported();
        if (bool(bind) != cast || definition || is_operator != infix || execute || bool(info) != bound || !properties.empty() ||
            signature.path != std::vector<Text>{"system", "main", op} || !signature.extra.empty() ||
            !signature.empty.empty() || signature.positional != inputs.size() || !signature.named.empty() ||
            signature.args != arguments || !(signature.result == type) || !(result == type) ||
            arguments != inputs || children.size() != inputs.size() + captures) unsupported();
    }
};
static_assert(sizeof(ScalarCall) == 440);

// BoundAggregateFunction occupies the first 416 bytes. Keep the callback
// table empty: execution and any aggregate-specific state stay with the host.
struct AggregateFunction {
    uint8_t properties[16]{};
    uint8_t callbacks[184]{};
    Shared info;
    BoundSimple signature{};
    std::shared_ptr<const void> definition;
    Types arguments;
    LogicalType result;
    static bool special(const Text &name) {
        return name == "count" || name == "count_star" || name == "first" || name == "approx_count_distinct";
    }
    AggregateFunction(const Text &name, Types args, const LogicalType &type)
        : arguments(std::move(args)), result(type) {
        properties[1] = special(name);
        signature.path = {"system", "main", name};
        signature.args = arguments;
        signature.positional = arguments.size();
        signature.result = type;
    }
    void check(const Text &name, const Types &args, const LogicalType &type) const {
        for (size_t i = 0; i < sizeof(properties); ++i)
            if (properties[i] != (i == 1 && special(name))) unsupported();
        for (auto b : callbacks) if (b) unsupported();
        if (info || definition ||
            signature.path != std::vector<Text>{"system", "main", name} || !signature.extra.empty() ||
            !signature.empty.empty() || signature.positional != args.size() || !signature.named.empty() ||
            signature.args != args || !(signature.result == type) || !(result == type) || arguments != args) unsupported();
    }
};
struct AggregateCall : AggregateFunction {
    std::vector<Owned> children;
    Owned bind;
    uint8_t mode, state_export = 1;
    Owned filter, orders;

    AggregateCall(const Text &name, Types args, const LogicalType &type, bool distinct)
        : AggregateFunction(name, std::move(args), type), mode(distinct ? 2 : 1) {}
    void check(const Text &name, const Types &args, const LogicalType &type, bool distinct, bool filtered) const {
        AggregateFunction::check(name, args, type);
        if (bind || bool(filter) != filtered || orders || state_export != 1 || mode != (distinct ? 2 : 1) ||
            children.size() != args.size()) unsupported();
    }
};
static_assert(sizeof(AggregateCall) == 472 && sizeof(AggregateFunction) == 416);

template<class Base, class Data> struct Compound : Copyable<Base> {
    Data data;
    Compound(uint8_t op, LogicalType type, Data args)
        : Copyable<Base>(op, std::is_same_v<Data, LogicalArgs> ? (op == 50 || op == 51 ? 30 : 34) :
                             std::is_same_v<Data, AggregateCall> ? 25 : 33, type), data(std::move(args)) {}
    Text render() const override {
        Text op;
        if constexpr (std::is_same_v<Data, LogicalArgs>) {
            if (this->type == 35) op = "IN";
            else if (this->type == 152) op = "COALESCE";
            else if (this->type >= 50) op = this->type == 50 ? "AND" : "OR";
            else op = this->type == 13 ? "NOT" : this->type == 14 ? "IS NULL" : "IS NOT NULL";
        } else if constexpr (std::is_same_v<Data, AggregateCall>) {
            op = data.signature.path.back();
            Text result = op + (data.mode == 2 ? "(DISTINCT " : "(");
            if (!data.children.empty()) result += at<Node>(data.children.at(0).get()).render();
            if (data.filter) result += ") FILTER (WHERE " + at<Node>(data.filter.get()).render();
            return result + ")";
        } else op = data.signature.path.back();
        bool function = this->type == 152 || this->type == 35;
        if constexpr (std::is_same_v<Data, ScalarCall>) function = !data.is_operator;
        if (function) {
            Text result = op + "(";
            for (size_t i = 0; i < data.children.size(); ++i) {
                if (!data.children[i]) unsupported();
                if (i) result += ", ";
                result += at<Node>(data.children[i].get()).render();
            }
            return result + ")";
        }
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
            if (data.mode != rhs.mode || bool(data.filter) != bool(rhs.filter)) return false;
            if (data.filter && !at<Node>(data.filter.get()).equals(at<Node>(rhs.filter.get()))) return false;
        }
        if constexpr (std::is_same_v<Data, ScalarCall>) {
            if (data.info != rhs.info || bool(data.bind) != bool(rhs.bind)) return false;
            if (data.bind && this->type == 141) {
                using Bind = list_planning::Binding<Base>;
                if (!Bind::checked(data.bind).equals(Bind::checked(rhs.bind))) return false;
            } else if (data.bind) {
                using Cast = CastData<std::conditional_t<std::is_same_v<Base, Node>, cast_abi::Bound, cast_abi::Current>>;
                if (!at<Cast>(data.bind.get()).equals(at<Cast>(rhs.bind.get()))) return false;
            }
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
    bool parameter() const override {
        if constexpr (std::is_same_v<Data, AggregateCall>)
            if (data.filter && at<Node>(data.filter.get()).parameter()) return true;
        for (auto &child : data.children) if (child && at<Node>(child.get()).parameter()) return true;
        return false;
    }
    bool foldable() const override { return scalar() && !parameter() && !this->unstable(); }
    bool propagates_nulls() const override {
        if (this->kind == 30 || this->type == 152 || this->type == 37 || this->type == 40 || this->type == 14 || this->type == 15)
            return false;
        if constexpr (std::is_same_v<Data, AggregateCall>) if (data.properties[1]) return false;
        if constexpr (std::is_same_v<Data, ScalarCall>) if (data.flags[1]) return false;
        for (auto &child : data.children) if (!child || !at<Node>(child.get()).propagates_nulls()) return false;
        return true;
    }
    bool can_throw() const override {
        if (this->type == 141 || this->type == 12) return true;
        for (auto &child : data.children) if (!child || at<Node>(child.get()).can_throw()) return true;
        return false;
    }
    std::unique_ptr<Node> copy() const override {
        auto copied = [&]() -> Data {
            if constexpr (std::is_same_v<Data, LogicalArgs>) return {};
            else if constexpr (std::is_same_v<Data, AggregateCall>)
                return AggregateCall(data.signature.path.back(), data.arguments, this->result, data.mode == 2);
            else return ScalarCall(data.signature.path.back(), data.arguments, this->result,
                                   data.flags[1], data.is_operator);
        }();
        if constexpr (std::is_same_v<Data, AggregateCall>)
            if (data.filter) copied.filter.reset(at<Copyable<Base>>(data.filter.get()).copy().release());
        if constexpr (std::is_same_v<Data, ScalarCall>) {
            using Cast = CastData<std::conditional_t<std::is_same_v<Base, Node>, cast_abi::Bound, cast_abi::Current>>;
            copied.info = data.info;
            if (data.bind && this->type == 141) copied.bind = list_planning::Binding<Base>::checked(data.bind).copy();
            else if (data.bind) copied.bind = at<Cast>(data.bind.get()).copy();
        }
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

template<class Base> Owned clone_expr(const Owned &expr) {
    if (!expr) unsupported();
    return Owned(at<Copyable<Base>>(expr.get()).copy().release());
}
bool same_expr(const Owned &left, const Owned &right) {
    if (!left || !right) return !left && !right;
    return at<Node>(left.get()).equals(at<Node>(right.get()));
}

template<class Base> struct UnnestExpression final : Copyable<Base> {
    Owned child;

    UnnestExpression(LogicalType type, Owned child) : Copyable<Base>(229, 40, type), child(std::move(child)) {}
    Text render() const override {
        if (!child) unsupported();
        return "UNNEST(" + at<Node>(child.get()).render() + ")";
    }
    bool parameter() const override { return child && at<Node>(child.get()).parameter(); }
    bool foldable() const override { return false; }
    bool can_throw() const override { return !child || at<Node>(child.get()).can_throw(); }
    bool equals(const Node &other) const override {
        return other.kind == 40 && other.type == 229 && other.result == this->result &&
               same_expr(child, at<Owned>(&other, sizeof(Node)));
    }
    std::unique_ptr<Node> copy() const override {
        auto result = std::make_unique<UnnestExpression>(this->result, clone_expr<Base>(child));
        result->alias = this->alias;
        return result;
    }
};
static_assert(sizeof(UnnestExpression<Node>) == 80 && sizeof(UnnestExpression<CurrentNode>) == 80);

struct Cases {
    std::vector<std::pair<Owned, Owned>> alternatives;
    Owned fallback;
};
template<class Base> struct CaseExpression final : Copyable<Base> {
    Cases data;
    CaseExpression(LogicalType type, Cases data) : Copyable<Base>(150, 26, type), data(std::move(data)) {}
    Text render() const override {
        Text result = "CASE";
        for (auto &test : data.alternatives) {
            if (!test.first || !test.second) unsupported();
            result += " WHEN " + at<Node>(test.first.get()).render() + " THEN " + at<Node>(test.second.get()).render();
        }
        if (!data.fallback) unsupported();
        return result + " ELSE " + at<Node>(data.fallback.get()).render() + " END";
    }
    bool equals(const Node &other) const override {
        if (other.kind != 26 || other.type != 150 || !(other.result == this->result)) return false;
        auto &rhs = at<Cases>(&other, sizeof(Node));
        if (data.alternatives.size() != rhs.alternatives.size() || !same_expr(data.fallback, rhs.fallback)) return false;
        for (size_t i = 0; i < data.alternatives.size(); ++i)
            if (!same_expr(data.alternatives[i].first, rhs.alternatives[i].first) ||
                !same_expr(data.alternatives[i].second, rhs.alternatives[i].second)) return false;
        return true;
    }
    bool any(bool (Node::*method)() const, bool value = true) const {
        auto test = [&](const Owned &p) { return p && (at<Node>(p.get()).*method)() == value; };
        for (auto &pair : data.alternatives) if (test(pair.first) || test(pair.second)) return true;
        return test(data.fallback);
    }
    bool parameter() const override { return any(&Node::parameter); }
    bool scalar() const override { return !any(&Node::scalar, false); }
    bool foldable() const override { return !any(&Node::foldable, false); }
    bool can_throw() const override { return any(&Node::can_throw); }
    bool propagates_nulls() const override { return false; }
    std::unique_ptr<Node> copy() const override {
        Cases copied;
        for (auto &test : data.alternatives)
            copied.alternatives.emplace_back(clone_expr<Base>(test.first), clone_expr<Base>(test.second));
        copied.fallback = clone_expr<Base>(data.fallback);
        auto result = std::make_unique<CaseExpression>(this->result, std::move(copied));
        result->alias = this->alias;
        return result;
    }
};

// Scalar subqueries run once and supply a parameter to their consumers.
// Preserve the shared, typed binding across expression copies without
// exposing a foldable value before the subquery has run.
struct Parameter {
    Value value;
    LogicalType type;
};
struct ParameterRef {
    Text name;
    std::shared_ptr<Parameter> data;
};
template<class Base> struct ParameterExpression final : Copyable<Base> {
    ParameterRef ref;
    ParameterExpression(LogicalType type, ParameterRef ref) : Copyable<Base>(76, 35, type), ref(std::move(ref)) {}
    Text render() const override { return "$" + ref.name; }
    bool scalar() const override { return true; }
    bool parameter() const override { return true; }
    bool foldable() const override { return false; }
    bool equals(const Node &other) const override {
        return other.kind == 35 && other.type == 76 && other.result == this->result &&
               at<ParameterRef>(&other, sizeof(Node)).name == ref.name;
    }
    std::unique_ptr<Node> copy() const override {
        auto result = std::make_unique<ParameterExpression>(this->result, ref);
        result->alias = this->alias;
        return result;
    }
};

template<template<class> class Expr, class Data>
Owned make_expr(const Module &m, const LogicalType &type, Data data, const Text &name) {
    Owned result;
    if (m.version == "v2.0.0") result.reset(new Expr<Node>(type, std::move(data)));
    else result.reset(new Expr<CurrentNode>(type, std::move(data)));
    at<Node>(result.get()).alias = name;
    return result;
}

// The first 416 bytes of an aggregate call hold the bound function.
// Window expressions keep this descriptor separately from their inputs.
struct WindowFunction {
    uint8_t properties[16]{};
    void *callbacks[13]{};
    Shared info;
    BoundSimple signature{};
    uint8_t op;
    std::shared_ptr<const void> definition;
    Types arguments;
    LogicalType result;

    WindowFunction(uint8_t op, const Text &name, Types args, LogicalType type)
        : op(op), arguments(std::move(args)), result(type) {
        properties[9] = properties[11] = 1; // ORDER BY arguments, IGNORE NULLS
        signature.path = {"system", "main", name};
        signature.positional = arguments.size();
        signature.args = arguments;
        signature.result = type;
    }
    void check(const Text &name, uint8_t kind, const Types &args, LogicalType type) const {
        for (size_t i = 0; i < sizeof(properties); ++i)
            if (properties[i] != (i == 9 || i == 11)) unsupported();
        for (auto callback : callbacks) if (callback) unsupported();
        if (op != kind || info || definition || arguments != args || !(result == type) ||
            signature.path != std::vector<Text>{"system", "main", name} || !signature.extra.empty() ||
            !signature.empty.empty() || signature.positional != args.size() || !signature.named.empty() ||
            signature.args != args || !(signature.result == type)) unsupported();
    }
};
static_assert(sizeof(WindowFunction) == 344 && offsetof(WindowFunction, signature) == 136);

struct WindowData {
    std::unique_ptr<AggregateFunction> aggregate;
    std::unique_ptr<WindowFunction> function;
    Owned bind;
    std::vector<Owned> children, partitions, partition_stats;
    std::vector<OrderKey> order;
    Owned filter;
    bool skip = false, distinct = false;
    uint8_t start = 0, end = 0, exclude = 0;
    Owned from, to, range_start, range_end;
    LogicalType range_type;
    struct RangeCast { LogicalType source, target; bool trying, default_cast; };
    struct Boundary {
        uint8_t boundary, direction;
        std::vector<Text> path;
        Text empty;
        Types arguments;
        LogicalType result, order, offset;
        std::vector<RangeCast> order_casts, result_casts;
    };
    std::unique_ptr<Boundary> start_boundary, end_boundary;
    std::vector<RangeCast> casts;
    std::vector<OrderKey> argument_order;
    std::vector<Owned> stats;

    const Text &name() const {
        if (bool(aggregate) == bool(function)) unsupported();
        auto &path = aggregate ? aggregate->signature.path : function->signature.path;
        if (path.empty()) unsupported();
        return path.back();
    }
    void check_metadata() const {
        if (bind || !partition_stats.empty() || exclude > 3 || range_start || range_end ||
            range_type.id() || start_boundary || end_boundary || !casts.empty() ||
            !argument_order.empty() || !stats.empty()) unsupported();
    }
};
static_assert(sizeof(WindowData) == 264 && offsetof(WindowData, order) == 96);

template<class Base> struct WindowExpression final : Copyable<Base> {
    WindowData data;
    WindowExpression(LogicalType type, WindowData input)
        : Copyable<Base>(input.function ? input.function->op : 110, 38, type), data(std::move(input)) {}
    bool window() const override { return true; }
    bool propagates_nulls() const override { return false; }
    Text render() const override {
        Text text = data.name() + "(";
        if (data.distinct) text += "DISTINCT ";
        auto append = [&](const Owned &expr) {
            if (!expr) unsupported();
            text += at<Node>(expr.get()).render();
        };
        for (size_t i = 0; i < data.children.size(); ++i) {
            if (i) text += ", ";
            append(data.children[i]);
        }
        text += ") OVER (";
        for (size_t i = 0; i < data.partitions.size(); ++i) {
            text += i ? ", " : "PARTITION BY ";
            append(data.partitions[i]);
        }
        if (!data.partitions.empty() && !data.order.empty()) text += " ";
        for (size_t i = 0; i < data.order.size(); ++i) {
            text += i ? ", " : "ORDER BY ";
            append(data.order[i].expression);
            text += data.order[i].direction == 3 ? " DESC" : " ASC";
            text += data.order[i].nulls == 2 ? " NULLS FIRST" : " NULLS LAST";
        }
        return text + ")";
    }
    bool equals(const Node &other) const override {
        if (other.kind != 38 || other.type != this->type || !(other.result == this->result)) return false;
        auto &rhs = at<WindowData>(&other, sizeof(Node));
        if (rhs.name() != data.name() || data.skip != rhs.skip || data.distinct != rhs.distinct ||
            data.start != rhs.start || data.end != rhs.end || data.exclude != rhs.exclude ||
            !same_expr(data.from, rhs.from) || !same_expr(data.to, rhs.to) || !same_expr(data.filter, rhs.filter) ||
            data.order.size() != rhs.order.size() || data.children.size() != rhs.children.size() ||
            data.partitions.size() != rhs.partitions.size()) return false;
        for (size_t i = 0; i < data.children.size(); ++i)
            if (!same_expr(data.children[i], rhs.children[i])) return false;
        for (size_t i = 0; i < data.partitions.size(); ++i)
            if (!same_expr(data.partitions[i], rhs.partitions[i])) return false;
        for (size_t i = 0; i < data.order.size(); ++i) {
            auto &a = data.order[i];
            auto &b = rhs.order[i];
            if (a.direction != b.direction || a.nulls != b.nulls || !same_expr(a.expression, b.expression)) return false;
        }
        return true;
    }
    std::unique_ptr<Node> copy() const override {
        data.check_metadata();
        WindowData out;
        if (data.function) out.function = std::make_unique<WindowFunction>(*data.function);
        else if (data.aggregate) {
            out.aggregate = std::make_unique<AggregateFunction>(*data.aggregate);
        } else unsupported();
        for (auto &expr : data.children) out.children.push_back(clone_expr<Base>(expr));
        for (auto &expr : data.partitions) out.partitions.push_back(clone_expr<Base>(expr));
        for (auto &key : data.order) {
            if (key.stats) unsupported();
            out.order.push_back({key.direction, key.nulls, clone_expr<Base>(key.expression), {}});
        }
        out.skip = data.skip;
        out.distinct = data.distinct;
        out.exclude = data.exclude;
        if (data.filter) out.filter = clone_expr<Base>(data.filter);
        out.start = data.start;
        out.end = data.end;
        if (data.from) out.from = clone_expr<Base>(data.from);
        if (data.to) out.to = clone_expr<Base>(data.to);
        auto result = std::make_unique<WindowExpression>(this->result, std::move(out));
        result->alias = this->alias;
        return result;
    }
};

bool flag(View value);

struct Frame {
    Text name, tail;
    uint8_t op, start, end;
    bool skip, varies = false, fallback = false, second = false, filtered = false, distinct = false;
    uint8_t exclude = 0;
    uint64_t start_tag = 0, end_tag = 0;
    std::vector<uint64_t> extra;
    uint64_t result, arg;
    int64_t n;
    std::optional<int64_t> from, to;
    std::vector<uint64_t> partitions, order;
    Types arguments;

    static uint8_t function(View name) {
        constexpr View names[] = {"rank", "dense_rank", "ntile", "percent_rank", "cume_dist", "row_number",
                                  "first_value", "last_value", "lead", "lag", "nth_value", "fill"};
        for (size_t i = 0; i < std::size(names); ++i) if (name == names[i]) return i < 6 ? i + 120 : i + 124;
        return 110;
    }
    static uint8_t edge(View token, std::optional<int64_t> &offset) {
        if (token == "s") return 1;
        if (token == "e") return 2;
        if (token == "p") return 3;
        if (token == "R-" || token == "R+") return token.back() == '-' ? 5 : 6;
        if (token == "G-" || token == "G+") return token.back() == '-' ? 10 : 11;
        if (token.empty() || (token.front() != 'r' && token.front() != 'g')) invalid();
        bool groups = token.front() == 'g';
        auto value = number(token.substr(1));
        if (!value) return groups ? 9 : 4;
        if (value == INT64_MIN) invalid();
        offset = value < 0 ? -value : value;
        if (groups) return value < 0 ? 10 : 11;
        return value < 0 ? 5 : 6;
    }
    static bool dynamic(uint8_t edge, std::optional<int64_t> n) {
        return !n && (edge == 5 || edge == 6 || edge == 10 || edge == 11);
    }
    bool has_offset() const { return op == 122 || op == 132 || op == 133 || op == 134; }
    void options(View row) {
        if (row.find(':') == View::npos) { n = number(row); return; }
        n = number(take(row, ':'));
        auto hole = number(take(row, ':'));
        if (hole < 0 || hole > 3) invalid();
        exclude = uint8_t(hole);
        varies = flag(take(row, ':'));
        fallback = flag(take(row, ':'));
        second = flag(take(row, ':'));
        if (row.find(':') != View::npos) {
            filtered = flag(take(row, ':'));
            distinct = flag(row);
            if (!distinct || (name != "list" && name != "string_agg")) invalid();
        } else filtered = flag(row);
        if ((varies && !has_offset()) || (fallback && op != 132 && op != 133) ||
            ((second || filtered) && op != 110)) invalid();
    }
};

// Column ordinals on the wire are local to one operator. The package
// addresses a column by the table that produced it, even across joins.
struct Columns {
    Types types;
    std::vector<Binding> bindings;
    // Dummy scans have a visible INTEGER in the package and no column
    // on the wire. Projection maps index the former, even above joins.
    std::vector<size_t> placeholders{};
    bool local = false;

    size_t width() const { return types.size() + placeholders.size(); }
    size_t host_slot(uint64_t ordinal) const {
        if (ordinal >= width()) unsupported();
        auto it = std::lower_bound(placeholders.begin(), placeholders.end(), ordinal);
        if (it != placeholders.end() && *it == ordinal) unsupported();
        return ordinal - (it - placeholders.begin());
    }
    void add(const LogicalType &type, uint64_t table, uint64_t index) {
        types.push_back(type);
        bindings.emplace_back(table, index);
    }
    void append(const Columns &other) {
        auto offset = width();
        for (auto slot : other.placeholders) placeholders.push_back(offset + slot);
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
    bool distinct, filtered;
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
    uint64_t table = 0, source = 0, cardinality = 0, rows = 0;
    bool estimated = false, has_limit = false, has_offset = false, all = false;
    std::vector<Shape> children;
    Columns output, join_input;
    // A package dummy scan has a placeholder INTEGER. It is absent from
    // the host schema and cannot be addressed by expressions on the wire.
    Types with_placeholders;
    std::vector<uint64_t> tags;
    Text function;
    std::shared_ptr<const HostScanDefinition> declaration;
    std::vector<Text> names;
    std::vector<Frame> windows;
    std::vector<Measure> measures;
    Types lists;
    std::vector<std::set<uint64_t>> grouping_sets;
    std::vector<std::vector<uint64_t>> grouping_functions;
    bool recurring = false, repeated_reader = false;
    size_t predicates = 0;
};

struct Plan : PlanningTypes {
    Bound statement;
    Shape shape;
    std::vector<uint64_t> tags;
    uint64_t next_table = 0;
    LogicalType dummy, boolean;
    std::map<int64_t, const Shape *> definitions;
    std::map<Text, std::shared_ptr<Parameter>> parameters;
    bool legacy;

    mutable std::map<Shared, std::shared_ptr<PlanningScalarInfo>, std::owner_less<>> scalars;

    LogicalType plan_type(Module &m, uint64_t tag) const {
        return tag >= IB_NESTED(0) ? lookup(tag) : plan_leaf(m, tag);
    }

    uint64_t type_tag(const LogicalType &type) const {
        if (auto tag = find(type)) return tag;
        Module schema;
        auto tag = read_type(schema, &type);
        if (tag >= IB_NESTED(0) || !(plan_leaf(schema, tag) == type)) unsupported();
        return tag;
    }

    void planning_schema(View &payload) {
        if (payload.empty() || payload.front() != '^') return;
        auto start = payload;
        payload.remove_prefix(1);
        auto roots = take(payload, '\n');
        auto count = width(take(roots, ':'));
        if (count > 1024) invalid();
        Module graph;
        for (size_t i = 0; i < count; ++i) {
            auto row = take(payload, '\n');
            auto kind = number(take(row, ':'));
            std::vector<std::pair<Text, uint64_t>> fields;
            while (true) {
                if (fields.size() >= 4095) invalid();
                auto type = number(take(row, ':'));
                auto end = row.find(':');
                fields.emplace_back(decode(row.substr(0, end)), type);
                if (end == View::npos) break;
                row.remove_prefix(end + 1);
            }
            if (graph.shape(kind, fields) != ib_nested_type_id(i)) invalid();
        }
        while (true) {
            auto end = roots.find(',');
            add_root(graph, number(roots.substr(0, end)));
            if (end == View::npos) break;
            roots.remove_prefix(end + 1);
        }
        schema_text = start.substr(0, start.size() - payload.size());
    }

    Value plan_literal(Module &m, uint64_t tag, View value) const {
        if (tag < IB_NESTED(0)) return literal(m, tag, value);
        if (value != "n") invalid();
        return Value{lookup(tag)};
    }

    Owned one() {
        auto result = std::make_unique<Indexed>(dummy_scan, next_table++);
        result->types.push_back(dummy);
        return Owned(result.release());
    }

    Owned read_values(Module &m, Shape &spec, View header, View &payload) {
        spec.rows = number(take(header, ':'));
        // Pruning the last column retains every row, including duplicate
        // empty tuples. Charge each row at least one slot against the cap.
        size_t n = width(header, true);
        if (!spec.rows || spec.rows > 65536 / std::max<size_t>(n, 1)) invalid();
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
                auto value = plan_literal(m, tag, field);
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
        spec.declaration = std::make_shared<const HostScanDefinition>(spec.function);
        scan->definition = spec.declaration;
        scan->table = spec.table;
        return Owned(scan.release());
    }

    static Columns lambda_columns(size_t arity, bool fold, LogicalType item, LogicalType result, LogicalType index) {
        Columns slots;
        slots.local = true;
        if (arity == (fold ? 3u : 2u)) slots.types.push_back(index);
        slots.types.push_back(item);
        if (fold) slots.types.push_back(result);
        if (slots.types.size() != arity) invalid();
        return slots;
    }

    Owned read_lambda(Module &m, const Columns &inputs, View &row, View token, LogicalType result,
                      const Text &name, unsigned depth) const {
        if (inputs.local || (token != "l0" && token != "l1" && token != "l2" && token != "l3")) invalid();
        bool initial = token == "l3", fold = initial || token == "l2", filter = token == "l1";
        size_t arity = width(take(row, ','));
        uint64_t source_tag = number(take(row, ','));
        auto source = plan_type(m, source_tag);
        auto item = plan_type(m, number(take(row, ',')));
        uint64_t body_tag = number(take(row, ','));
        auto body_type = plan_type(m, body_tag);
        auto count = width(take(row, ','), true);
        if (arity + count > 4096 || source.id() != 101 || !(source.child() == item)) invalid();
        auto labels = take(row, ',');
        std::vector<Text> names;
        for (size_t i = 0; i < arity; ++i) {
            auto label = decode(i + 1 < arity ? take(labels, '.') : labels);
            if (label.empty() || label.find('\0') != Text::npos) invalid();
            names.push_back(std::move(label));
        }
        if (fold ? (!(body_type == result) || (!initial && !(item == result)))
                 : filter ? (!(result == source) || body_tag != IB_BOOL)
                          : (result.id() != 101 || !(result.child() == body_type))) invalid();
        auto slots = lambda_columns(arity, fold, item, result, plan_type(m, IB_BIGINT));
        Types arguments{source, lambda_type()};
        if (initial) arguments.push_back(result);
        ScalarCall call(fold ? "list_reduce" : filter ? "list_filter" : "list_transform",
                        arguments, result, true, false);
        call.children.push_back(read_expression(m, inputs, row, source_tag, {}, depth + 1));
        call.children.emplace_back();
        if (initial) call.children.push_back(read_expression(m, inputs, row, body_tag, {}, depth + 1));
        for (size_t i = 0; i < count; ++i) {
            uint64_t tag = number(take(row, ','));
            slots.types.push_back(plan_type(m, tag));
            auto capture = read_expression(m, inputs, row, tag, {}, depth + 1);
            auto kind = at<Node>(capture.get()).kind;
            if (kind != 28 && kind != 35) invalid();
            call.children.push_back(std::move(capture));
        }
        auto body = read_expression(m, slots, row, body_tag, {}, depth + 1);
        bool indexed = arity == (fold ? 3u : 2u);
        if (legacy) call.bind.reset(new list_planning::Binding<Node>(result, clone_expr<Node>(body), indexed, initial));
        else call.bind.reset(new list_planning::Binding<CurrentNode>(result, clone_expr<CurrentNode>(body), indexed, initial));
        call.children[1] = make_expr<list_planning::Lambda>(m, arguments[1],
            list_planning::Body{std::move(body), {}, arity, std::move(names)}, {});
        return compound(m, 141, result, std::move(call), name);
    }

    Owned read_expression(Module &m, const Columns &inputs, View &row, uint64_t tag, const Text &name, unsigned depth) const {
        if (depth >= 64) invalid();
        auto type = plan_type(m, tag);
        auto token = take(row, ',');
        auto op = token.empty() ? '\0' : token.front();
        if (op == 'l') return read_lambda(m, inputs, row, token, type, name, depth);
        if (op == 'b') {
            auto it = parameters.find(Text(token.substr(1)));
            if (it == parameters.end() || !(it->second->type == type)) invalid();
            return make_expr<ParameterExpression>(m, type, ParameterRef{it->first, it->second}, name);
        }
        if (op == 'k') {
            auto n = width(token.substr(1));
            Cases cases;
            for (size_t i = 0; i < n; ++i) {
                auto condition = read_expression(m, inputs, row, IB_BOOL, {}, depth + 1);
                auto value = read_expression(m, inputs, row, tag, {}, depth + 1);
                cases.alternatives.emplace_back(std::move(condition), std::move(value));
            }
            cases.fallback = read_expression(m, inputs, row, tag, {}, depth + 1);
            return make_expr<CaseExpression>(m, type, std::move(cases), name);
        }
        if (op == 'z' || op == 'i') {
            auto n = width(token.substr(1));
            if (op == 'i' && (tag != IB_BOOL || n < 2)) invalid();
            uint64_t child_tag = op == 'i' ? number(take(row, ',')) : tag;
            LogicalArgs args;
            for (size_t i = 0; i < n; ++i)
                args.children.push_back(read_expression(m, inputs, row, child_tag, {}, depth + 1));
            return compound(m, op == 'i' ? 35 : 152, type, std::move(args), name);
        }
        if (op == 't' || op == 'f') {
            bool cast = op == 't';
            auto sep = token.find('.');
            Text fn = cast ? "__cast" : decode(token.substr(1, sep - 1));
            if (fn.empty() || fn.find('\0') != Text::npos) invalid();
            size_t n = cast ? 1 : width(take(row, ','), true);
            Types types;
            std::vector<Owned> children;
            for (size_t i = 0; i < n; ++i) {
                uint64_t t = number(take(row, ','));
                types.push_back(plan_type(m, t));
                children.push_back(read_expression(m, inputs, row, t, {}, depth + 1));
            }
            bool special = fn == "struct_pack" || fn == "list_value";
            std::shared_ptr<PlanningScalarInfo> bound;
            if (sep != View::npos) {
                if (cast) invalid();
                auto suffix = token.substr(sep + 1);
                width(take(suffix, '.'), true);
                special = flag(suffix);
                bound = std::make_shared<PlanningScalarInfo>();
                bound->name = fn;
                bound->suffix = token.substr(sep);
                bound->special = special;
                scalars.emplace(bound, bound);
            }
            ScalarCall args(fn, types, type, special, cast);
            args.info = std::move(bound);
            args.children = std::move(children);
            if (cast) {
                bool trying = flag(token.substr(1));
                if (legacy) args.bind.reset(new CastData<cast_abi::Bound>(types.front(), type, trying));
                else args.bind.reset(new CastData<cast_abi::Current>(types.front(), type, trying));
            }
            return compound(m, cast ? 12 : 141, type, std::move(args), name);
        }
        if (op == 'r') {
            size_t index = number(token.substr(1));
            if (index >= inputs.types.size() || !(inputs.types[index] == type)) invalid();
            if (inputs.local) return make_expr<list_planning::Reference>(m, type, index, name);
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
        return make_constant_expression(m, plan_literal(m, tag, token), name);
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
        spec.output = spec.join < 5 || spec.join == 8 ? spec.join_input : lhs;
        std::unique_ptr<Product> product;
        if (!kind && !spec.predicates) {
            product = std::make_unique<Product>();
        } else {
            auto join = std::make_unique<Join>(spec.join, kind == 7 || kind == 8 || kind >= 10);
            if (spec.join == 7) {
                join->mark = spec.table = next_table++;
                spec.output.add(boolean, spec.table, 0);
            }
            for (size_t i = 0; i < spec.predicates; ++i) {
                auto expr = read_predicate(m, spec.join_input, payload);
                auto &condition = join->conditions.emplace_back();
                auto &node = at<Node>(expr.get());
                if (node.kind == 33 && node.type >= 25 && node.type <= 40) {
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
        const bool subtotal = header.find(':') != View::npos;
        auto count = width(subtotal ? take(header, ':') : header, true);
        size_t sets = 0, functions = 0;
        if (subtotal) {
            sets = width(take(header, ':'));
            functions = width(header, true);
        }
        if ((!n && !count) || n + count + functions > 4096) invalid();
        spec.table = next_table;
        next_table += 2;
        const auto &inputs = spec.children[0].output;
        auto group = std::make_unique<Group>(spec.table);
        group->estimated = n == 0;
        group->cardinality = n ? 0 : std::max<size_t>(1, sets);
        for (size_t i = 0; i < sets; ++i) {
            auto field = take(payload, '\n');
            auto &set = spec.grouping_sets.emplace_back();
            while (!field.empty()) {
                auto key = width(take(field, ':'), true);
                if (key >= n || (!set.empty() && key <= *set.rbegin())) invalid();
                set.insert(key);
            }
        }
        if (functions) group->grouping = next_table++;
        for (size_t i = 0; i < functions; ++i) {
            auto key = width(take(payload, '\n'), true);
            if (key >= n) invalid();
            spec.grouping_functions.push_back({key});
        }
        group->sets = spec.grouping_sets;
        group->grouping_functions = spec.grouping_functions;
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
            bool filtered = !name.empty() && name.front() == '+';
            if (filtered) name.erase(0, 1);
            if (name.empty() || name.find('\0') != Text::npos) invalid();
            if ((name == "count_star") != (arg == 0) || (!arg && (!field.empty() || distinct))) invalid();
            auto type = plan_type(m, tag);
            Types args;
            if (arg) args.push_back(plan_type(m, arg));
            AggregateCall call(name, args, type, distinct);
            if (arg) call.children.push_back(read_slot(m, inputs, field, arg, {}));
            if (filtered) call.filter = read_predicate(m, inputs, payload);
            group->expressions.push_back(compound(m, 101, type, std::move(call), {}));
            spec.measures.push_back({name, distinct, filtered, arg, args});
            spec.tags.push_back(tag);
            spec.output.add(type, group->aggregate, i);
        }
        for (size_t i = 0; i < functions; ++i)
            spec.output.add(plan_type(m, IB_BIGINT), group->grouping, i);
        group->types = spec.output.types;
        return Owned(group.release());
    }

    static Owned offset_expr(Module &m, int64_t n) {
        return make_constant_expression(m, literal(m, IB_BIGINT, std::to_string(n)), {});
    }

    Owned read_window(Module &m, Shape &spec, View header, View &payload, Owned child) {
        auto count = width(header);
        const auto &inputs = spec.children[0].output;
        spec.table = next_table++;
        spec.output = inputs;
        auto op = std::make_unique<Window>(spec.table);
        op->estimated = spec.children[0].estimated;
        op->cardinality = spec.children[0].cardinality;
        op->children.push_back(std::move(child));
        for (size_t i = 0; i < count; ++i) {
            Frame &frame = spec.windows.emplace_back();
            auto row = take(payload, '\n');
            frame.result = number(take(row, ':'));
            auto type = plan_type(m, frame.result);
            frame.name = Text(take(row, ':'));
            frame.op = Frame::function(frame.name);
            frame.arg = number(take(row, ':'));
            auto slot = take(row, ':');
            frame.tail = Text(row);
            size_t partitions = width(take(row, ':'), true);
            size_t keys = width(take(row, ':'), true);
            frame.start = Frame::edge(take(row, ':'), frame.from);
            frame.end = Frame::edge(take(row, ':'), frame.to);
            frame.skip = flag(take(row, ':'));
            frame.options(row);
            WindowData data;
            if (frame.arg) {
                frame.arguments.push_back(plan_type(m, frame.arg));
                data.children.push_back(read_slot(m, inputs, slot, frame.arg, {}));
            } else if (!slot.empty()) invalid();
            auto column = [&](uint64_t &tag) {
                auto field = take(payload, '\n');
                tag = number(take(field, ':'));
                return read_slot(m, inputs, field, tag, {});
            };
            auto argument = [&]() {
                uint64_t tag;
                data.children.push_back(column(tag));
                frame.arguments.push_back(plan_type(m, tag));
                frame.extra.push_back(tag);
            };
            if (frame.second) argument();
            if (frame.varies) argument();
            else if (frame.has_offset()) {
                frame.arguments.push_back(plan_type(m, IB_BIGINT));
                data.children.push_back(offset_expr(m, frame.n));
            }
            if (frame.fallback) argument();
            if (frame.filtered) data.filter = read_predicate(m, inputs, payload);
            if (Frame::dynamic(frame.start, frame.from)) data.from = column(frame.start_tag);
            if (Frame::dynamic(frame.end, frame.to)) data.to = column(frame.end_tag);
            data.exclude = frame.exclude;
            if (frame.op == 110)
                data.aggregate = std::make_unique<AggregateFunction>(frame.name, frame.arguments, type);
            else data.function = std::make_unique<WindowFunction>(frame.op, frame.name, frame.arguments, type);
            data.start = frame.start;
            data.end = frame.end;
            data.skip = frame.skip;
            data.distinct = frame.distinct;
            if (frame.from) data.from = offset_expr(m, *frame.from);
            if (frame.to) data.to = offset_expr(m, *frame.to);
            for (size_t k = 0; k < partitions; ++k) {
                auto field = take(payload, '\n');
                uint64_t tag = number(take(field, ':'));
                frame.partitions.push_back(tag);
                data.partitions.push_back(read_slot(m, inputs, field, tag, {}));
            }
            for (size_t k = 0; k < keys; ++k) {
                auto field = take(payload, '\n');
                auto &key = data.order.emplace_back();
                key.direction = flag(take(field, ':')) ? 3 : 2;
                key.nulls = flag(take(field, ':')) ? 2 : 3;
                uint64_t tag = number(take(field, ':'));
                frame.order.push_back(tag);
                key.expression = read_slot(m, inputs, field, tag, {});
            }
            op->expressions.push_back(make_expr<WindowExpression>(m, type, std::move(data), {}));
            spec.output.add(type, spec.table, i);
        }
        op->resolve();
        return Owned(op.release());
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

    Owned read_unnest(Module &m, Shape &spec, View header, View &payload, Owned child) {
        const auto count = width(header);
        const auto &inputs = spec.children[0].output;
        if (inputs.types.size() + count > 4096) invalid();
        spec.table = next_table++;
        spec.output = inputs;
        auto op = std::make_unique<Unnest>(spec.table);
        op->children.push_back(std::move(child));
        op->estimated = false;
        op->cardinality = 0;
        for (size_t i = 0; i < count; ++i) {
            auto field = take(payload, '\n');
            uint64_t element = number(take(field, ':'));
            uint64_t tag = number(take(field, ':'));
            auto type = plan_type(m, element);
            auto list = plan_type(m, tag);
            if (list.id() != 101 || !(list.child() == type)) invalid();
            auto arg = read_slot(m, inputs, field, tag, {});
            op->expressions.push_back(make_expr<UnnestExpression>(m, type, std::move(arg), {}));
            spec.tags.push_back(element);
            spec.tags.push_back(tag);
            spec.lists.push_back(list);
            spec.output.add(type, spec.table, i);
        }
        op->resolve();
        return Owned(op.release());
    }

    // A subset read of a CTE is encoded as a projection. A rewrite
    // duplicating a field needs real output columns, not reader aliases.
    static bool repeated_reader(const Operator &project) {
        std::set<Binding> seen;
        for (auto &expr : project.expressions) {
            if (expr && at<uint8_t>(expr.get(), 8) == 228 && at<uint8_t>(expr.get(), 9) == 28 &&
                !seen.emplace(at<uint64_t>(expr.get(), 72), at<uint64_t>(expr.get(), 80)).second) return true;
        }
        return false;
    }

    Owned read_unary(Module &m, Shape &spec, View header, View &payload, unsigned depth) {
        spec.children.resize(1);
        auto child = read_node(m, spec.children[0], payload, depth + 1);
        const auto &inputs = spec.children[0].output;
        if (spec.header[0] == 'N') return read_unnest(m, spec, header, payload, std::move(child));
        if (spec.header[0] == 'W') return read_window(m, spec, header, payload, std::move(child));
        if (spec.header[0] == 'S') return read_sort(m, spec, header, payload, std::move(child));
        if (spec.header[0] == 'G') return read_group(m, spec, header, payload, std::move(child));
        auto n = width(header, spec.header[0] == 'P');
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
        if (spec.children[0].kind == cte_ref) spec.repeated_reader = repeated_reader(*project);
        return Owned(project.release());
    }

    Owned read_set(Module &m, Shape &spec, View header, View &payload, unsigned depth) {
        constexpr uint8_t kinds[] = {set_union, set_union, set_intersect, set_except, set_intersect, set_except};
        size_t code = number(header);
        if (code >= std::size(kinds)) invalid();
        spec.children.resize(2);
        auto left = read_node(m, spec.children[0], payload, depth + 1);
        auto right = read_node(m, spec.children[1], payload, depth + 1);
        auto &schema = spec.children[0].output.types;
        if ((schema.empty() && code != 0) || schema != spec.children[1].output.types) invalid();
        spec.table = next_table++;
        spec.all = code == 0 || code >= 4;
        auto result = std::make_unique<SetOperation>(kinds[code], spec.table, schema.size(), spec.all);
        result->estimated = false;
        result->cardinality = 0;
        result->children.push_back(std::move(left));
        result->children.push_back(std::move(right));
        result->types = schema;
        for (size_t i = 0; i < schema.size(); ++i) spec.output.add(schema[i], spec.table, i);
        return Owned(result.release());
    }

    Owned read_definition(Module &m, Shape &spec, View header, View &payload, unsigned depth) {
        auto index = number(take(header, ':'));
        if (index < 0) invalid();
        auto result = std::make_unique<Materialized>();
        spec.children.resize(2);
        result->table = spec.table = next_table++;
        result->children.push_back(read_node(m, spec.children[0], payload, depth + 1));
        auto &columns = spec.children[0].output.types;
        result->count = columns.size();
        if (spec.header.front() == 'B') {
            auto type = plan_type(m, number(take(header, ':')));
            bool exists = flag(header);
            if (exists ? !(type == boolean) : (columns.size() != 1 || !(columns[0] == type))) invalid();
            auto binding = std::make_shared<Parameter>();
            binding->value.type = binding->type = type;
            if (!parameters.emplace(std::to_string(index), binding).second) invalid();
            result->label = (exists ? "exists" : "scalar") + std::to_string(index);
        } else {
            result->label = decode(header);
            if (result->label.empty() || !definitions.emplace(index, &spec).second) invalid();
        }
        spec.function = result->label;
        result->children.push_back(read_node(m, spec.children[1], payload, depth + 1));
        result->cardinality = spec.children[1].cardinality;
        result->estimated = spec.children[1].estimated;
        spec.output = spec.children[1].output;
        result->resolve();
        return Owned(result.release());
    }

    // The working table is visible only to the step. Both the working and
    // recurring references bind to the same CTE table index in the adapter.
    Owned read_recursive(Module &m, Shape &spec, View header, View &payload, unsigned depth) {
        const auto index = number(take(header, ':'));
        if (index < 0) invalid();
        auto result = std::make_unique<Recursive>();
        result->table = spec.table = next_table++;
        result->label = spec.function = "cte" + std::to_string(index);
        result->all = spec.all = flag(take(header, ':'));
        result->recurring = spec.recurring = header != "n";
        spec.children.resize(2);
        result->children.push_back(read_node(m, spec.children[0], payload, depth + 1));
        const auto &base = spec.children[0].output.types;
        if (base.empty()) invalid();
        result->count = base.size();
        auto outer = definitions;
        if (!definitions.emplace(index, &spec).second) invalid();
        if (result->recurring) {
            auto whole = number(header);
            if (whole < 0 || !definitions.emplace(whole, &spec).second) invalid();
            spec.source = whole;
        }
        result->children.push_back(read_node(m, spec.children[1], payload, depth + 1));
        definitions = std::move(outer);
        if (base != spec.children[1].output.types) invalid();
        for (size_t i = 0; i < base.size(); ++i) spec.output.add(base[i], spec.table, i);
        result->estimated = false;
        result->cardinality = 0;
        result->resolve();
        return Owned(result.release());
    }

    Owned read_reference(Shape &spec, View header) {
        auto it = definitions.find(number(header));
        if (it == definitions.end()) invalid();
        auto &producer = it->second->children[0];
        auto ref = std::make_unique<CTERef>();
        ref->table = spec.table = next_table++;
        ref->source = spec.source = it->second->table;
        ref->recurring = spec.recurring = it->second->recurring && it->second->source == uint64_t(it->first);
        ref->schema = ref->types = producer.output.types;
        ref->estimated = producer.estimated;
        ref->cardinality = producer.cardinality;
        spec.names = producer.names;
        spec.names.resize(ref->schema.size());
        ref->names = spec.names;
        for (size_t i = 0; i < ref->schema.size(); ++i) spec.output.add(ref->schema[i], spec.table, i);
        return Owned(ref.release());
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
        case 'U': node = read_set(m, spec, header, payload, depth); break;
        case 'B': case 'C': node = read_definition(m, spec, header, payload, depth); break;
        case 'T': node = read_recursive(m, spec, header, payload, depth); break;
        case 'R': node = read_reference(spec, header); break;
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

    Plan(Module &m, View payload) : dummy(make_type(m, IB_INTEGER)), boolean(make_type(m, IB_BOOL)), legacy(m.version == "v2.0.0") {
        if (payload.empty() || payload.front() != '!') invalid();
        payload.remove_prefix(1);
        auto n = width(take(payload, '\n'));
        for (size_t i = 0; i < n; ++i) {
            auto row = take(payload, '\n');
            uint64_t tag = number(take(row, ':'));
            tags.push_back(tag);
            statement.names.push_back(decode(row));
        }
        planning_schema(payload);
        statement.plan = read_node(m, shape, payload, 0);
        if (!payload.empty() || shape.output.types.size() != tags.size()) invalid();
        for (size_t i = 0; i < tags.size(); ++i)
            if (!(shape.output.types[i] == plan_type(m, tags[i]))) invalid();
        // The bound statement and the root share the same type descriptors.
        statement.types = shape.output.types;
    }

    template<class Base>
    void write_lambda(Text &out, const ScalarCall &call, LogicalType result, const Columns &inputs, unsigned depth) const {
        if (inputs.local || call.signature.path.empty()) unsupported();
        auto &name = call.signature.path.back();
        auto &binding = list_planning::Binding<Base>::checked(call.bind);
        bool fold = name == "list_reduce", filter = name == "list_filter";
        if ((!fold && !filter && name != "list_transform") || (!fold && binding.initial)) unsupported();
        size_t args = binding.initial ? 3 : 2;
        size_t arity = (fold ? 2 : 1) + binding.indexed;
        if (call.arguments.size() != args || call.children.size() < args ||
            call.children.size() - args + arity > 4096 || !(binding.result == result) ||
            !binding.body || !is_lambda(call.arguments[1]) || call.arguments[0].id() != 101 ||
            (binding.initial && !(call.arguments[2] == result))) unsupported();
        size_t captures = call.children.size() - args;
        call.check(name, call.arguments, result, true, false, true, false, captures);
        auto *child = call.children[1].get();
        if (!child || at<Node>(child).kind != 41 || at<Node>(child).type != 231 ||
            !is_lambda(expression_type(child)) || at<Node>(child).stats) unsupported();
        auto &lambda = at<list_planning::Body>(child, sizeof(Node));
        if (!lambda.expression || lambda.count != arity || !lambda.captures.empty() || lambda.names.size() != arity) unsupported();
        auto source = call.arguments[0];
        auto item = source.child();
        auto body = expression_type(lambda.expression.get());
        if (fold ? (!(body == result) || (!binding.initial && !(item == result)))
                 : filter ? (!(result == source) || !(body == boolean))
                          : (result.id() != 101 || !(result.child() == body))) unsupported();
        auto list_tag = type_tag(source), body_tag = type_tag(body);
        Module schema;
        auto slots = lambda_columns(arity, fold, item, result, plan_type(schema, IB_BIGINT));
        out += fold ? (binding.initial ? "l3," : "l2,") : (filter ? "l1," : "l0,");
        out += std::to_string(arity) + "," + std::to_string(list_tag) + "," + std::to_string(type_tag(item)) +
               "," + std::to_string(body_tag) + "," + std::to_string(captures) + ",";
        for (size_t i = 0; i < arity; ++i) {
            if (i) out += '.';
            encode(out, lambda.names[i]);
        }
        out += ',';
        write_expression(out, call.children[0].get(), source, list_tag, inputs, depth + 1);
        if (binding.initial) {
            out += ',';
            write_expression(out, call.children[2].get(), result, body_tag, inputs, depth + 1);
        }
        for (size_t i = args; i < call.children.size(); ++i) {
            auto *capture = call.children[i].get();
            if (!capture || (at<Node>(capture).kind != 28 && at<Node>(capture).kind != 35)) unsupported();
            auto type = expression_type(capture);
            auto tag = type_tag(type);
            slots.types.push_back(type);
            out += "," + std::to_string(tag) + ",";
            write_expression(out, capture, type, tag, inputs, depth + 1);
        }
        // Compare canonical typed expressions, including every local slot.
        Text bound, visible;
        write_expression(bound, binding.body.get(), body, body_tag, slots, depth + 1);
        write_expression(visible, lambda.expression.get(), body, body_tag, slots, depth + 1);
        if (bound != visible) unsupported();
        out += "," + visible;
    }

    void write_expression(Text &out, const void *expr, const LogicalType &type, uint64_t tag,
                                 const Columns &inputs, unsigned depth = 0) const {
        if (depth >= 64 || !expr || !(expression_type(expr) == type) || at<void *>(expr, 64)) unsupported();
        auto op = at<uint8_t>(expr, 8);
        auto kind = at<uint8_t>(expr, 9);
        if (auto *value = constant_value(expr)) {
            if (op != 75 || !(value->type == type)) unsupported();
            write_literal(out, tag, *value);
        } else if (kind == 35) {
            auto &ref = at<ParameterRef>(expr, sizeof(Node));
            auto it = parameters.find(ref.name);
            if (op != 76 || it == parameters.end() || it->second != ref.data || !(ref.data->type == type) ||
                !(ref.data->value.type == type) || !ref.data->value.is_null) unsupported();
            out += "b" + ref.name;
        } else if (kind == 26) {
            auto &cases = at<Cases>(expr, sizeof(Node));
            if (op != 150 || cases.alternatives.empty() || cases.alternatives.size() > 4096) unsupported();
            out += "k" + std::to_string(cases.alternatives.size());
            for (auto &test : cases.alternatives) {
                out += ',';
                write_expression(out, test.first.get(), boolean, IB_BOOL, inputs, depth + 1);
                out += ',';
                write_expression(out, test.second.get(), type, tag, inputs, depth + 1);
            }
            out += ',';
            write_expression(out, cases.fallback.get(), type, tag, inputs, depth + 1);
        } else if (kind == 34 && (op == 152 || op == 35)) {
            auto &children = at<LogicalArgs>(expr, sizeof(Node)).children;
            if (children.empty() || children.size() > 4096 || !children[0]) unsupported();
            auto operand = type;
            auto child_tag = tag;
            if (op == 35) {
                if (tag != IB_BOOL || children.size() < 2) unsupported();
                Module schema;
                operand = expression_type(children[0].get());
                child_tag = type_tag(operand);
                if (!(plan_type(schema, child_tag) == operand)) unsupported();
                out += "i" + std::to_string(children.size()) + "," + std::to_string(child_tag);
            } else out += "z" + std::to_string(children.size());
            for (auto &child : children) {
                out += ',';
                write_expression(out, child.get(), operand, child_tag, inputs, depth + 1);
            }
        } else if (kind == 36) {
            auto slot = at<uint64_t>(expr, sizeof(Node));
            if (op != 227 || !inputs.local || slot >= inputs.types.size() || !(inputs.types[slot] == type)) unsupported();
            out += "r" + std::to_string(slot);
        } else if (kind == 28) {
            if (inputs.local || op != 228 || at<uint64_t>(expr, 88)) unsupported();
            Binding binding{at<uint64_t>(expr, 72), at<uint64_t>(expr, 80)};
            auto it = std::find(inputs.bindings.begin(), inputs.bindings.end(), binding);
            size_t index = it - inputs.bindings.begin();
            if (index >= inputs.types.size() || !(inputs.types[index] == type)) unsupported();
            out += "r" + std::to_string(index);
        } else if (kind == 33 && (op == 12 || (op == 141 && !at<ScalarCall>(expr, 72).is_operator))) {
            auto &fn = at<ScalarCall>(expr, 72);
            if (fn.signature.path.empty() || fn.arguments.size() > 4096) unsupported();
            auto &name = fn.signature.path.back();
            if (name.empty() || name.find('\0') != Text::npos) unsupported();
            if (op == 141 && fn.bind) {
                if (legacy) write_lambda<Node>(out, fn, type, inputs, depth);
                else write_lambda<CurrentNode>(out, fn, type, inputs, depth);
                return;
            }
            bool special = name == "struct_pack" || name == "list_value";
            Text suffix;
            if (fn.info) {
                auto it = scalars.find(fn.info);
                if (op != 141 || it == scalars.end() || it->second.get() != fn.info.get() || it->second->name != name)
                    unsupported();
                suffix = it->second->suffix;
                special = it->second->special;
            }
            fn.check(name, fn.arguments, type, special, op == 12, op == 12, bool(fn.info));
            bool unary = !fn.info && (name == "upper" || name == "lower") && fn.arguments.size() == 1;
            if (op == 12) {
                if (name != "__cast" || fn.arguments.size() != 1) unsupported();
                auto from = fn.arguments.front();
                bool trying = legacy ? cast_mode<cast_abi::Bound>(fn.bind, from, type)
                                     : cast_mode<cast_abi::Current>(fn.bind, from, type);
                out += trying ? "t1" : "t0";
            } else if (unary) {
                if (tag != IB_VARCHAR || !(fn.arguments.front() == type)) unsupported();
                out += name == "upper" ? "u3" : "u4";
            } else {
                out += 'f';
                encode(out, name);
                out += suffix + "," + std::to_string(fn.arguments.size());
            }
            for (size_t i = 0; i < fn.arguments.size(); ++i) {
                Module schema;
                auto &operand = fn.arguments[i];
                auto child_tag = type_tag(operand);
                if (!(plan_type(schema, child_tag) == operand)) unsupported();
                out += "," + std::to_string(child_tag) + ",";
                write_expression(out, fn.children[i].get(), operand, child_tag, inputs, depth + 1);
            }
        } else if (kind == 34) {
            auto &children = at<LogicalArgs>(expr, 72).children;
            if (children.size() != 1 || !children.front()) unsupported();
            auto operand = expression_type(children.front().get());
            Module schema;
            uint64_t child_tag = type_tag(operand);
            if (!(plan_type(schema, child_tag) == operand)) unsupported();
            size_t i = 0;
            while (i < 3 && unary_types[i] != op) ++i;
            if (i == 3 || tag != IB_BOOL || (i == 2 && child_tag != IB_BOOL)) unsupported();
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
                    child_tag = type_tag(operand);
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
        write_rows(out, spec, scan);
    }

    void write_rows(Text &out, const Shape &spec, const Values &scan) const {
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

    void write_join(Text &out, const Shape &spec, const Join &join, bool mapped = false) const {
        if (join.type != spec.join || join.mark != (spec.join == 7 ? spec.table : UINT64_MAX) ||
            (!mapped && (!join.left_map.empty() || !join.right_map.empty())) ||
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
                uint64_t tag = type_tag(type);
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

    void write_group(Text &out, const Shape &spec, const Group &group, const Columns &inputs) const {
        const auto grouping = spec.grouping_functions.empty() ? UINT64_MAX : spec.table + 2;
        if (group.group != spec.table || group.aggregate != spec.table + 1 || group.grouping != grouping ||
            group.keys.size() != spec.tags.size() - spec.measures.size() || group.expressions.size() != spec.measures.size() ||
            group.sets != spec.grouping_sets || group.grouping_functions != spec.grouping_functions ||
            !group.stats.empty() || group.validity) unsupported();
        for (auto &set : group.sets) {
            for (auto key : set) out += std::to_string(key) + ":";
            out += '\n';
        }
        for (auto &function : group.grouping_functions) out += std::to_string(function.front()) + "\n";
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
            call.check(measure.name, measure.arguments, type, measure.distinct, measure.filtered);
            out += std::to_string(spec.tags[k]) + (measure.filtered ? ":+" : ":") + measure.name + (measure.distinct ? ":1:" : ":0:") +
                   std::to_string(measure.arg) + ":";
            if (measure.arg)
                write_expression(out, call.children[0].get(), measure.arguments[0], measure.arg, inputs);
            if (measure.filtered) {
                out += "\n1:";
                write_expression(out, call.filter.get(), boolean, IB_BOOL, inputs);
            }
            out += '\n';
        }
    }

    void write_unnest(Text &out, const Shape &spec, const Unnest &op, const Columns &inputs) const {
        if (op.table != spec.table || op.expressions.size() != spec.lists.size()) unsupported();
        for (size_t i = 0; i < spec.lists.size(); ++i) {
            auto *expr = op.expressions[i].get();
            auto &list = spec.lists[i];
            if (!expr || at<Node>(expr).type != 229 || at<Node>(expr).kind != 40 || at<Node>(expr).stats ||
                !(expression_type(expr) == list.child())) unsupported();
            auto &arg = at<Owned>(expr, sizeof(Node));
            out += std::to_string(spec.tags[2 * i]) + ":" + std::to_string(spec.tags[2 * i + 1]) + ":";
            write_expression(out, arg.get(), list, spec.tags[2 * i + 1], inputs);
            out += '\n';
        }
    }

    void check_offset(const Owned &expr, std::optional<int64_t> value) const {
        if (bool(expr) != bool(value)) unsupported();
        if (!value) return;
        Text result;
        Module schema;
        write_expression(result, expr.get(), plan_type(schema, IB_BIGINT), IB_BIGINT, {});
        if (result != std::to_string(*value)) unsupported();
    }

    void write_order(Text &out, const OrderKey &key, uint64_t tag, const Columns &inputs) const {
        if ((key.direction != 2 && key.direction != 3) || (key.nulls != 2 && key.nulls != 3) || key.stats)
            unsupported();
        out += key.direction == 3 ? "1:" : "0:";
        out += key.nulls == 2 ? "1:" : "0:";
        out += std::to_string(tag) + ":";
        Module schema;
        write_expression(out, key.expression.get(), plan_type(schema, tag), tag, inputs);
        out += '\n';
    }

    void write_window(Text &out, const Shape &spec, const Window &op, const Columns &inputs) const {
        if (op.table != spec.table || op.expressions.size() != spec.windows.size()) unsupported();
        Module schema;
        for (size_t i = 0; i < spec.windows.size(); ++i) {
            auto &frame = spec.windows[i];
            auto *expr = op.expressions[i].get();
            auto type = plan_type(schema, frame.result);
            if (!expr || at<Node>(expr).kind != 38 || at<Node>(expr).type != frame.op ||
                !(expression_type(expr) == type) || at<Node>(expr).stats) unsupported();
            auto &data = at<WindowData>(expr, sizeof(Node));
            data.check_metadata();
            if (data.start != frame.start || data.end != frame.end || data.skip != frame.skip ||
                data.children.size() != frame.arguments.size() || data.partitions.size() != frame.partitions.size() ||
                data.order.size() != frame.order.size() || bool(data.aggregate) != (frame.op == 110) ||
                bool(data.function) == bool(data.aggregate)) unsupported();
            if (data.aggregate) data.aggregate->check(frame.name, frame.arguments, type);
            else data.function->check(frame.name, frame.op, frame.arguments, type);
            if (data.exclude != frame.exclude || data.distinct != frame.distinct ||
                bool(data.filter) != frame.filtered) unsupported();
            if (!frame.start_tag) check_offset(data.from, frame.from);
            if (!frame.end_tag) check_offset(data.to, frame.to);
            out += std::to_string(frame.result) + ":" + frame.name + ":" + std::to_string(frame.arg) + ":";
            if (frame.arg) write_expression(out, data.children[0].get(), frame.arguments[0], frame.arg, inputs);
            out += ":" + frame.tail + "\n";
            auto column = [&](const Owned &x, uint64_t tag) {
                out += std::to_string(tag) + ":";
                write_expression(out, x.get(), plan_type(schema, tag), tag, inputs);
                out += '\n';
            };
            size_t extra = 0, index = frame.arg ? 1 : 0;
            if (frame.second) column(data.children.at(index++), frame.extra.at(extra++));
            if (frame.varies) column(data.children.at(index++), frame.extra.at(extra++));
            else if (frame.has_offset()) check_offset(data.children.at(index++), frame.n);
            if (frame.fallback) column(data.children.at(index++), frame.extra.at(extra++));
            if (frame.filtered) column(data.filter, IB_BOOL);
            if (frame.start_tag) column(data.from, frame.start_tag);
            if (frame.end_tag) column(data.to, frame.end_tag);
            for (size_t k = 0; k < frame.partitions.size(); ++k) {
                auto tag = frame.partitions[k];
                out += std::to_string(tag) + ":";
                write_expression(out, data.partitions[k].get(), plan_type(schema, tag), tag, inputs);
                out += '\n';
            }
            for (size_t k = 0; k < frame.order.size(); ++k)
                write_order(out, data.order[k], frame.order[k], inputs);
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
        for (size_t i = 0; i < spec.tags.size(); ++i)
            write_order(out, order.keys[i], spec.tags[i], spec.output);
    }

    void write_node(Text &out, const Shape &spec, const Owned &ptr) const {
        if (ptr && ptr.get() != spec.address) reject_nested_operator(ptr.get());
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
        if (op.kind != projection && op.kind != filter && op.kind != group_by && op.kind != window && op.kind != logical_unnest && !op.expressions.empty()) unsupported();
        if (op.kind == limit || op.kind == order_by) {
            write_sort(out, spec, op);
            return;
        }
        out += spec.header;
        for (size_t i = 0; i < spec.children.size(); ++i) write_node(out, spec.children[i], op.children[i]);
        switch (op.kind) {
        case set_union: case set_except: case set_intersect: {
            auto &set = static_cast<const SetOperation &>(op);
            if (set.table != spec.table || set.count != spec.output.types.size() || set.all != spec.all ||
                set.unordered) unsupported();
            return;
        }
        case recursive_cte: {
            auto &cte = static_cast<const Recursive &>(op);
            if (cte.label != spec.function || cte.table != spec.table || cte.count != spec.output.types.size() ||
                cte.all != spec.all || cte.recurring != spec.recurring || !cte.correlated.empty() ||
                !cte.keys.empty() || !cte.aggregates.empty() || !cte.internal.empty()) unsupported();
            return;
        }
        case materialized_cte: {
            auto &cte = static_cast<const Materialized &>(op);
            if (cte.label != spec.function || cte.table != spec.table || cte.count != spec.children[0].output.types.size() ||
                !cte.correlated.empty() || cte.delim != (UINT64_C(1) << 63) || cte.materialize != 2 ||
                cte.dependency) unsupported();
            return;
        }
        case cte_ref: {
            auto &ref = static_cast<const CTERef &>(op);
            if (ref.table != spec.table || ref.source != spec.source || ref.names != spec.names ||
                ref.schema != spec.output.types || ref.correlated || ref.recurring != spec.recurring) unsupported();
            return;
        }
        case logical_get:
            static_cast<const Scan &>(op).check(spec.table, spec.function, spec.output.types, spec.names, spec.declaration);
            for (size_t i = 0; i < spec.tags.size(); ++i) {
                out += std::to_string(spec.tags[i]) + ":";
                encode(out, spec.names[i]);
                out += '\n';
            }
            return;
        case expression_get: write_values(out, spec, static_cast<const Values &>(op)); return;
        case asof_join: case comparison_join: write_join(out, spec, static_cast<const Join &>(op)); return;
        case logical_unnest: write_unnest(out, spec, static_cast<const Unnest &>(op), spec.children[0].output); return;
        case cross_product: return;
        case window: write_window(out, spec, static_cast<const Window &>(op), spec.children[0].output); return;
        case group_by: write_group(out, spec, static_cast<const Group &>(op), spec.children[0].output); return;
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

    // Most callbacks inspect a plan or replace expressions. Keep the
    // compact positional reply for them. A different tree needs a fresh
    // binding pass, including when only its projection maps changed.
    static bool changed(const Shape &spec, const Owned &ptr) {
        if (!ptr || ptr.get() != spec.address) return true;
        const auto *node = &at<Operator>(ptr.get());
        if (node->kind != spec.kind) unsupported();
        if (node->kind == projection && (node->expressions.size() != spec.tags.size() ||
            at<Indexed>(node).table != spec.table || node->types != spec.output.types)) return true;
        if (node->kind == projection && spec.children[0].kind == cte_ref && !spec.repeated_reader &&
            repeated_reader(*node)) return true;
        if (node->kind == filter && (!at<Filter>(node).projection_map.empty() ||
            node->expressions.size() != spec.predicates)) return true;
        if (node->kind == asof_join || node->kind == comparison_join) {
            auto &join = at<Join>(node);
            if (join.type != spec.join || join.conditions.size() != spec.predicates ||
                !join.left_map.empty() || !join.right_map.empty()) return true;
        }
        if (node->kind == expression_get) {
            auto &scan = at<Values>(node);
            return scan.rows.size() != spec.rows || scan.expr_types != spec.output.types ||
                   scan.children.size() != 1 || scan.children[0].get() != spec.dummy;
        }
        if (node->kind == limit) {
            auto &cut = at<Limit>(node);
            if (cut.count.kind != spec.has_limit || cut.offset.kind != spec.has_offset) return true;
            if (spec.order) {
                if (node->children.size() != 1 || node->children[0].get() != spec.order) return true;
                node = &at<Operator>(spec.order);
                if (node->kind != order_by) unsupported();
            }
        }
        if (node->kind == order_by) {
            auto &order = at<Order>(node);
            if (!order.projection_map.empty() || order.keys.size() != spec.tags.size()) return true;
            for (auto &key : order.keys)
                if (key.expression && at<Node>(key.expression.get()).kind != 28) return true;
        }
        if (node->kind >= set_union && node->kind <= set_intersect) {
            auto &set = at<SetOperation>(node);
            if (set.all != spec.all || set.unordered) return true;
        }
        if (node->children.size() != spec.children.size()) return true;
        for (size_t i = 0; i < spec.children.size(); ++i)
            if (changed(spec.children[i], node->children[i])) return true;
        return false;
    }

    struct Rewrite {
        struct Origin {
            uint8_t kind;
            const Shape *shape;
            size_t ordinal;
        };
        std::map<const void *, Origin> originals;
        std::map<uint8_t, size_t> counts;
        std::set<uint64_t> tables;

        void index(const Shape &spec) {
            originals.emplace(spec.address, Origin{spec.kind, &spec, counts[spec.kind]++});
            if (spec.dummy) originals.emplace(spec.dummy, Origin{dummy_scan, nullptr, 0});
            if (spec.order) originals.emplace(spec.order, Origin{order_by, nullptr, 0});
            for (auto &child : spec.children) index(child);
        }
        void bind(uint64_t table) {
            if (table == UINT64_MAX || !tables.insert(table).second) unsupported();
        }
        Origin lookup(const Operator &op) const {
            auto it = originals.find(&op);
            if (it == originals.end()) return {op.kind, nullptr, 0};
            if (op.kind != it->second.kind) unsupported();
            return it->second;
        }
    };

    static void arity(const Operator &op, size_t n) {
        if (op.children.size() != n || op.expressions.size() > 4096 || op.types.size() > 4096) unsupported();
        for (const auto &child : op.children) if (!child) unsupported();
        if (op.kind != projection && op.kind != filter && op.kind != group_by && op.kind != window &&
            op.kind != logical_unnest && !op.expressions.empty()) unsupported();
    }

    // A DuckDB projection map keeps the input bindings. Materialize it
    // as a host projection, resolving references above it in mapped order.
    Columns mapped(Text &out, size_t start, Columns input, const std::vector<uint64_t> &map) const {
        if (map.empty()) return input;
        if (map.size() > 4096) unsupported();
        Columns result;
        out.insert(start, "P" + std::to_string(map.size()) + "\n");
        for (auto ordinal : map) {
            auto slot = input.host_slot(ordinal);
            result.types.push_back(input.types[slot]);
            result.bindings.push_back(input.bindings[slot]);
            out += std::to_string(type_tag(input.types[slot])) + "::r" + std::to_string(slot) + "\n";
        }
        return result;
    }

    Columns rewrite_join(Text &out, const Operator &op, Rewrite &state, unsigned depth,
                         const Shape *original) const {
        arity(op, 2);
        size_t start = out.size();
        Shape spec;
        spec.children.resize(2);
        const Join *join = nullptr;
        size_t code = 0;
        if (op.kind != cross_product) {
            join = &at<Join>(&op);
            spec.join = join->type;
            spec.predicates = join->conditions.size();
            if (spec.predicates > 4096) unsupported();
            if (spec.join == 7) {
                // An IN marker and an EXISTS marker have different NULL semantics.
                if (!original || original->join != 7) unsupported();
                code = number(View(original->header).substr(1, original->header.find(':') - 1));
                state.bind(spec.table = original->table);
            } else {
                for (; code < std::size(join_types); ++code) {
                    bool asof = code == 7 || code == 8 || code == 10 || code == 11;
                    if (join_types[code] == spec.join && asof == (op.kind == asof_join)) break;
                }
                if (code == std::size(join_types)) unsupported();
            }
        }
        out += "J" + std::to_string(code) + ":" + std::to_string(spec.predicates) + "\n";
        auto &left = spec.children[0].output;
        auto &right = spec.children[1].output;
        left = rewrite(out, op.children[0], state, depth + 1);
        right = rewrite(out, op.children[1], state, depth + 1);
        if (left.types.size() + right.types.size() > 4096) unsupported();
        spec.join_input = left;
        spec.join_input.append(right);
        if (!join) return std::move(spec.join_input);
        write_join(out, spec, *join, true);
        bool both = spec.join < 5 || spec.join == 8;
        Columns result = both ? std::move(spec.join_input) : left;
        if (spec.join == 7) result.add(boolean, spec.table, 0);
        if (join->left_map.empty() && join->right_map.empty()) return result;
        std::vector<uint64_t> slots;
        auto add = [&](size_t from, size_t width, const std::vector<uint64_t> &map) {
            if (map.size() > 4096) unsupported();
            if (map.empty()) for (size_t i = 0; i < width; ++i) slots.push_back(from + i);
            for (auto i : map) {
                if (i >= width) unsupported();
                slots.push_back(from + i);
            }
        };
        add(0, left.width(), join->left_map);
        if (both) add(left.width(), right.width(), join->right_map);
        else if (!join->right_map.empty()) unsupported();
        if (spec.join == 7) slots.push_back(left.width());
        return mapped(out, start, std::move(result), slots);
    }

    Columns rewrite_sort(Text &out, const Operator &op, Rewrite &state, unsigned depth) const {
        arity(op, 1);
        size_t start = out.size();
        const std::vector<OrderKey> *keys = nullptr;
        Text count = "n";
        uint64_t offset = 0;
        if (op.kind == limit) {
            auto &cut = at<Limit>(&op);
            if (cut.unpruned || cut.count.rows > INT64_MAX) unsupported();
            cut.count.check(cut.count.kind != 0);
            cut.offset.check(cut.offset.kind != 0);
            if (cut.count.kind) count = std::to_string(cut.count.rows);
            offset = cut.offset.rows;
        } else if (op.kind == top_n) {
            auto &top = at<TopN>(&op);
            if (top.dynamic || top.unpruned || top.count > INT64_MAX) unsupported();
            count = std::to_string(top.count);
            offset = top.offset;
            keys = &top.keys;
        } else keys = &at<Order>(&op).keys;
        if (offset > INT64_MAX || (keys && (keys->empty() || keys->size() > 4096))) unsupported();
        if (keys || count != "n" || offset)
            out += "S" + std::to_string(keys ? keys->size() : 0) + ":" + count + ":" + std::to_string(offset) + "\n";
        auto inputs = rewrite(out, op.children[0], state, depth + 1);
        if (keys) {
            for (auto &key : *keys) {
                if (!key.expression) unsupported();
                write_order(out, key, type_tag(expression_type(key.expression.get())), inputs);
            }
        }
        if (op.kind != order_by) return inputs;
        return mapped(out, start, std::move(inputs), at<Order>(&op).projection_map);
    }

    Columns rewrite_rows(Text &out, const Values &scan, Rewrite &state) const {
        arity(scan, 1);
        auto &one = at<Operator>(scan.children[0].get());
        if (state.lookup(one).kind != dummy_scan || scan.expr_types.size() > 4096 ||
            scan.rows.empty() || scan.rows.size() > 65536 / std::max<size_t>(scan.expr_types.size(), 1)) unsupported();
        arity(one, 0);
        if (!one.types.empty() && one.types != Types{dummy}) unsupported();
        state.bind(at<Indexed>(&one).table);
        state.bind(scan.table);
        Shape spec;
        out += "@" + std::to_string(scan.rows.size()) + ":" + std::to_string(scan.expr_types.size()) + "\n";
        for (size_t i = 0; i < scan.expr_types.size(); ++i) {
            spec.tags.push_back(type_tag(scan.expr_types[i]));
            spec.output.add(scan.expr_types[i], scan.table, i);
        }
        write_rows(out, spec, scan);
        return std::move(spec.output);
    }

    Columns rewrite_empty(Text &out, const EmptyResult &empty, Rewrite &state) const {
        arity(empty, 0);
        if (empty.columns.size() != empty.schema.size() || empty.schema.size() > 4096) unsupported();
        std::set<uint64_t> seen;
        std::set<Binding> fields;
        out += "S0:0:0\nP" + std::to_string(empty.columns.size()) + "\n.\n";
        for (size_t i = 0; i < empty.schema.size(); ++i) {
            auto binding = empty.columns[i];
            if (binding.second == UINT64_MAX || !fields.insert(binding).second) unsupported();
            if (seen.insert(binding.first).second) state.bind(binding.first);
            out += std::to_string(type_tag(empty.schema[i])) + "::n\n";
        }
        return {empty.schema, empty.columns};
    }

    Columns rebuild(Text &out, const Owned &ptr, Rewrite &state, unsigned depth) const {
        auto &op = at<Operator>(ptr.get());
        auto origin = state.lookup(op);
        auto *spec = origin.shape;
        switch (op.kind) {
        case dummy_scan:
            arity(op, 0);
            state.bind(at<Indexed>(&op).table);
            out += ".\n";
            return {{}, {}, {0}};
        case empty_result:
            return rewrite_empty(out, at<EmptyResult>(&op), state);
        case expression_get:
            return rewrite_rows(out, at<Values>(&op), state);
        case logical_get: case cte_ref: {
            // Only the original, fully checked scan can refer to host data.
            if (!spec) unsupported();
            state.bind(spec->table);
            auto start = out.size();
            write_node(out, *spec, ptr);
            if (op.kind == logical_get) out.insert(start + 1, std::to_string(origin.ordinal) + ":");
            return spec->output;
        }
        case projection: {
            arity(op, 1);
            uint64_t table = at<Indexed>(&op).table;
            state.bind(table);
            out += "P" + std::to_string(op.expressions.size()) + "\n";
            auto input = rewrite(out, op.children[0], state, depth + 1);
            Columns result;
            for (auto &expr : op.expressions) {
                if (!expr) unsupported();
                auto &type = expression_type(expr.get());
                auto tag = type_tag(type);
                auto &name = at<Node>(expr.get()).alias;
                if (name.find('\0') != name.npos) unsupported();
                out += std::to_string(tag) + ":";
                encode(out, name);
                out += ":";
                write_expression(out, expr.get(), type, tag, input);
                out += "\n";
                result.add(type, table, result.types.size());
            }
            return result;
        }
        case filter: {
            arity(op, 1);
            auto start = out.size();
            if (!op.expressions.empty()) out += "?" + std::to_string(op.expressions.size()) + "\n";
            auto inputs = rewrite(out, op.children[0], state, depth + 1);
            for (auto &expr : op.expressions) {
                out += "1:";
                write_expression(out, expr.get(), boolean, IB_BOOL, inputs);
                out += "\n";
            }
            return mapped(out, start, std::move(inputs), at<Filter>(&op).projection_map);
        }
        case limit: case order_by: case top_n:
            return rewrite_sort(out, op, state, depth);
        case cross_product: case comparison_join: case asof_join:
            return rewrite_join(out, op, state, depth, spec);
        case set_union: case set_except: case set_intersect: {
            arity(op, 2);
            auto &set = at<SetOperation>(&op);
            state.bind(set.table);
            unsigned code = op.kind == set_union ? !set.all : (op.kind == set_intersect ? 2 : 3) + (set.all ? 2 : 0);
            out += "U" + std::to_string(code) + "\n";
            auto left = rewrite(out, op.children[0], state, depth + 1);
            auto right = rewrite(out, op.children[1], state, depth + 1);
            if (set.count != left.types.size() || (!set.count && code) || left.types != right.types ||
                !left.placeholders.empty() || !right.placeholders.empty()) unsupported();
            for (size_t i = 0; i < left.types.size(); ++i) left.bindings[i] = {set.table, i};
            return left;
        }
        case group_by: case window: case logical_unnest: {
            arity(op, 1);
            if (!spec) unsupported();
            state.bind(spec->table);
            out += spec->header.substr(0, spec->header.size() - 1) + ":" + std::to_string(origin.ordinal) + "\n";
            auto input = rewrite(out, op.children[0], state, depth + 1);
            if (op.kind == group_by) {
                state.bind(spec->table + 1);
                if (!spec->grouping_functions.empty()) state.bind(spec->table + 2);
                write_group(out, *spec, at<Group>(&op), input);
                return spec->output;
            }
            if (op.kind == window) write_window(out, *spec, at<Window>(&op), input);
            else write_unnest(out, *spec, at<Unnest>(&op), input);
            size_t first = spec->children[0].output.types.size();
            for (size_t i = first; i < spec->output.types.size(); ++i)
                input.add(spec->output.types[i], spec->table, i - first);
            return input;
        }
        case materialized_cte: {
            arity(op, 2);
            if (!spec) unsupported();
            auto &cte = at<Materialized>(&op);
            if (cte.label != spec->function || cte.table != spec->table || !cte.correlated.empty() ||
                cte.delim != (UINT64_C(1) << 63) || cte.materialize != 2 || cte.dependency) unsupported();
            state.bind(spec->table);
            out += spec->header;
            auto producer = rewrite(out, op.children[0], state, depth + 1);
            if (producer.types != spec->children[0].output.types || cte.count != producer.types.size()) unsupported();
            return rewrite(out, op.children[1], state, depth + 1);
        }
        default: unsupported();
        }
    }

    Columns rewrite(Text &out, const Owned &ptr, Rewrite &state, unsigned depth) const {
        if (!ptr || depth >= 64) unsupported();
        auto result = rebuild(out, ptr, state, depth);
        auto &op = at<Operator>(ptr.get());
        if (result.width() > 4096) unsupported();
        // Newly bound nodes may not have run ResolveOperatorTypes yet.
        // Reconstruct the package schema from the new children, including
        // placeholders that may have moved to a different position.
        if (!op.types.empty() && (!result.placeholders.empty() || op.types != result.types)) {
            if (op.types.size() != result.width()) unsupported();
            auto expected = result.types;
            for (auto i : result.placeholders) expected.insert(expected.begin() + i, dummy);
            if (expected != op.types) unsupported();
        }
        return result;
    }

    Text result(Module &m, void *client) {
        auto &s = statement;
        if (!s.plan || s.set_operation || !s.binders.empty() || !s.children.empty() || !s.originals.empty() ||
            s.types != shape.output.types || s.names.size() != tags.size()) unsupported();
        Text result = "!" + std::to_string(tags.size()) + "\n";
        for (size_t i = 0; i < tags.size(); ++i) {
            result += std::to_string(tags[i]) + ":";
            encode(result, s.names[i]);
            result += '\n';
        }
        result += schema_text;
        auto &root = physical_root(m, client, result, s.plan, shape.address);
        if (!changed(shape, root)) {
            write_node(result, shape, root);
        } else {
            if (result.front() == '^') unsupported();
            Rewrite state;
            state.index(shape);
            if (state.counts.count(recursive_cte)) unsupported();
            result += "~\n";
            auto rebuilt = rewrite(result, root, state, 0);
            if (rebuilt.types != s.types) unsupported();
        }
        return result;
    }
};
}

// DuckDB 2.0 uses ExpressionFilter with a single local slot (#0) for
// predicates grouped by scan column. A complex filter callback instead
// takes bound column references in a LogicalGet.
namespace {
struct ExpressionFilter {
    virtual ~ExpressionFilter() = default;
    virtual Owned expression(const Node &) const { unsupported(); }
    virtual void serialize(void *) const { unsupported(); }
    uint8_t kind = 9;
    Owned expr;
    std::vector<uint64_t> columns;
};
struct ScanFilters {
    std::map<uint64_t, std::unique_ptr<ExpressionFilter>> filters;
    std::vector<Owned> multi;
};
static_assert(sizeof(ExpressionFilter) == 48 && sizeof(ScanFilters) == 72);

// Airport converts comparisons to its own legacy comparison objects, but
// forwards null checks unchanged. Both paths serialize the bound leaves.
template<class Base> struct FlightNullTest final : Compound<Base, LogicalArgs> {
    using Compound<Base, LogicalArgs>::Compound;
    std::unique_ptr<Node> copy() const override {
        LogicalArgs args;
        args.children.push_back(clone_expr<Base>(this->data.children.at(0)));
        return std::make_unique<FlightNullTest>(this->type, this->result, std::move(args));
    }
    void serialize(void *writer) const override {
        const auto &column = at<Copyable<Base>>(this->data.children.at(0).get());
        ScanFilterWriter(writer).null_test(this->type == 15, column);
    }
};

Owned scan_test(Module &m, LogicalType type, uint64_t tag, View op, View raw, Owned column, bool flight) {
    auto boolean = plan_leaf(m, IB_BOOL);
    if (op == "null" || op == "valid") {
        if (!raw.empty()) invalid();
        LogicalArgs args;
        args.children.push_back(std::move(column));
        auto kind = op == "null" ? 14 : 15;
        if (!flight) return compound(m, kind, boolean, std::move(args), {});
        if (m.version == "v2.0.0") return Owned(new FlightNullTest<Node>(kind, boolean, std::move(args)));
        return Owned(new FlightNullTest<CurrentNode>(kind, boolean, std::move(args)));
    }
    constexpr View ops[] = {"eq", "ne", "lt", "gt", "le", "ge"};
    auto i = std::find(std::begin(ops), std::end(ops), op) - std::begin(ops);
    if (i == 6 || raw.empty() || raw == "n") invalid();
    ScalarCall cmp(comparison_names[i], type, boolean, false);
    cmp.children.push_back(std::move(column));
    auto value = literal(m, tag, raw);
    cmp.children.push_back(flight ? filter_constant(m, value, tag) : make_constant_expression(m, value, {}));
    return compound(m, comparison_types[i], boolean, std::move(cmp), {});
}
}

std::shared_ptr<void> push_scan_filters(Module &m, void *client, const tables::Bound &bound, tables::Owned &bind,
                                        const Types &types, const std::vector<Text> &names, ib_string filters) {
    if (bound.path.empty()) return {};
    const auto &name = bound.path.back();
    if (name != "airport_take_flight" && name != "vgi_table_scan") return {};
    using Push = void (*)(void *, Scan &, void *, std::vector<Owned> &);
    auto push = at<Push>(&bound.callbacks, 104);
    const bool simple = at<uint8_t>(&bound.callbacks, 274) != 0;
    trace(m, "filters", name.c_str(), push ? "complex" : simple ? "simple" : "disabled");
    if (name == "airport_take_flight" ? !push : (push || !simple)) return {};
    std::vector<Owned> predicates;
    auto result = std::make_shared<ScanFilters>();
    View payload(filters.data, filters.size);
    size_t count = 0;
    while (!payload.empty()) {
        if (++count > 256) invalid();
        auto line = take(payload, '\n');
        size_t index = number(take(line, ':'));
        auto field = decode(take(line, ':'));
        uint64_t tag = number(take(line, ':'));
        auto op = take(line, ':');
        if (index >= types.size() || field != names[index] || !(plan_leaf(m, tag) == types[index]))
            throw std::runtime_error("scan predicate schema changed");
        auto column = push ? filter_column(m, types[index], index, field, tag)
                           : make_expr<list_planning::Reference>(m, types[index], 0, field);
        auto test = scan_test(m, types[index], tag, op, line, std::move(column), push != nullptr);
        if (push) {
            predicates.push_back(std::move(test));
        } else {
            auto &filter = result->filters[index];
            if (!filter) filter = std::make_unique<ExpressionFilter>();
            if (filter->expr) {
                LogicalArgs args;
                args.children.push_back(std::move(filter->expr));
                args.children.push_back(std::move(test));
                test = compound(m, 50, plan_leaf(m, IB_BOOL), std::move(args), {});
            }
            filter->expr = std::move(test);
        }
    }
    if (!push) return result;
    Scan get(name, types, names);
    get.callbacks = bound.callbacks;
    get.definition = bound.definition;
    get.signature.args = bound.arguments;
    get.signature.positional = bound.positional;
    get.signature.named = bound.keywords;
    get.signature.extra = bound.extra;
    get.bind.reset(bind.release());
    push(client, get, get.bind.get(), predicates);
    if (!get.bind) unsupported();
    bind.reset(static_cast<tables::State *>(get.bind.release()));
    return {};
}

// A VGI storage entry supplies the bound native-delegation marker. Only
// this cursor has the attachment snapshot and bind object. A name-only
// scan in an ordinary planning request must never stand in for them.
Owned optimize_storage_marker(Module &m, void *client, StorageScan &storage) {
    const auto &name = at<Text>(storage.function, 8);
    if (name != "vgi_native_delegation_marker") return {};
    if (!storage.bind || !m.planning_state) throw std::runtime_error("unbound native delegation marker");
    auto &callbacks = planning(m);
    auto binder = std::make_shared<Binder>(client);
    binder->global->next_table = 1;
    Optimizer optimizer{client, binder.get()};
    auto marker = std::make_unique<Scan>(name, storage.types, storage.names);
    marker->signature.extra = at<Text>(storage.function, 40);
    marker->callbacks = at<tables::Behavior>(storage.function, tables::behavior_offset);
    auto original = marker->callbacks.scan;
    marker->bind = std::move(storage.bind);
    marker->definition = {storage.owner, storage.function};
    Owned plan(marker.release());
    for (auto *pass : {&callbacks.before, &callbacks.after}) {
        for (auto &callback : *pass) {
            Input input{client, &optimizer, callback.info.get()};
            trace(m, "storage", "callback", name);
            reinterpret_cast<void (*)(Input &, Owned &)>(callback.call)(input, plan);
            if (!plan) unsupported();
        }
    }
    binder->global->properties.check();
    auto &node = at<Operator>(plan.get());
    if (node.kind != logical_get) throw std::runtime_error("native delegation requires a single table scan");
    auto &scan = at<Scan>(plan.get());
    if (scan.callbacks.scan == original)
        throw std::runtime_error("optimizer left a native delegation marker unresolved");
    if (scan.names != storage.names || scan.returned != storage.types)
        throw std::runtime_error("native delegation changed the storage schema");
    return plan;
}

Value physical_literal(Module &m, uint64_t tag, std::string_view raw) {
    return literal(m, tag, raw);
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
    add_hook(m, "planning", [&m, state](const Text &action, const Text &key, const Text &payload) -> std::optional<Text> {
        if (action == "pre_bind" && key == "query") {
            remember_operator_query(m, payload);
            pre_bind(m, *state, payload);
            return {};
        }
        if (action == "sql_value" && payload.empty()) return sql_value(m, *state, key);
        if (action == "physical") return run_physical(m, key, payload);
        bool post = action == "post_bind";
        if (!post && action != "pre_optimize" && action != "optimize") return {};
        auto &callbacks = post ? state->bound : action == "pre_optimize" ? state->before : state->after;
        if (callbacks.empty()) return {};
        if (key == "unsupported") {
            // Registration succeeded. Only an actual gap in this phase
            // skips a callback. The host supplies a plan category, never SQL.
            m.skip(action, "skipped planning callbacks for unsupported " + payload);
            trace(m, action, "unsupported", payload);
            return {};
        }
        if (key != "projection") return {};
        std::optional<Context> local;
        auto observer = profile_context(m);
        auto &context = observer ? *observer : local.emplace(m, Context::Role::bind);
        auto binder = std::make_shared<Binder>(context.client());
        Optimizer optimizer{context.client(), binder.get()};
        // Destructors of replacement expressions may still borrow the client
        // and binder, including when a later callback rejects the statement.
        auto scope = operator_query_scope(m, context.client(), action);
        Plan plan(m, payload);
        binder->global->next_table = plan.next_table;
        size_t index = 0;
        for (auto &callback : callbacks) {
            trace(m, action, "callback", std::to_string(index++));
            Input input{context.client(), post ? static_cast<void *>(binder.get()) : &optimizer, callback.info.get()};
            if (post) reinterpret_cast<void (*)(Input &, Bound &)>(callback.call)(input, plan.statement);
            else reinterpret_cast<void (*)(Input &, Owned &)>(callback.call)(input, plan.statement.plan);
            if (!plan.statement.plan) unsupported();
        }
        binder->global->properties.check();
        try {
            auto result = plan.result(m, context.client());
            if (result == payload) return {};
            trace(m, action, "rewrite", "accepted");
            return result;
        } catch (...) {
            trace(m, action, "rewrite", "rejected");
            throw;
        }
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
