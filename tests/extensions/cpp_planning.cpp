// Unlinked package exercising planner callbacks on both supported releases.
#include "cpp_fixture.cpp"
#include <array>
#include <optional>
#include <unordered_map>

namespace {
constexpr bool legacy = IB_DUCKDB_PATCH == 0;

struct Expression {
    virtual ~Expression() = default;
    uint8_t type, kind;
    std::string alias;
    uint32_t offset = UINT32_MAX, length = 0;
    Type result;
    void *stats = nullptr;
};
using Expr = std::unique_ptr<Expression>;
struct Constant : Expression {
    Value value;
    explicit Constant(Number n) : value{&bigint, false, n, {}} {
        type = 75;
        kind = 31;
        result = &bigint;
        ++counts.live;
    }
    ~Constant() override { --counts.live; }
};

struct BoundScalar {
    char properties[8];
    Callback execute;
    char reserved[248];
    std::vector<Type> arguments;
    Index positional;
    Names named;
    Type result;
};
struct RewriteData : State {
    using State::State;
    bool checked = false;
};
struct ModifiedDatabases {
    struct Properties {
        char read_databases[56];
        std::unordered_map<std::string, std::array<Index, 4>> modified;
    };
    RewriteData *data;
    Properties *properties;
};
struct Rewrite {
    void *client;
    BoundScalar *bound;
    RewriteData *data;
    std::vector<Expr> *children;
};
static_assert(sizeof(Expression) == 72 && sizeof(Constant) == 120);
static_assert(sizeof(Rewrite) == 32 && sizeof(BoundScalar) == 352);
}

namespace duckdb {
// Imported methods return owning objects. The package releases type references
// from GetArgumentTypes and the previous argument of the resolved signature.
struct LogicalType {
    Type info;
    ~LogicalType() {
        if (!info->immortal && !__atomic_sub_fetch(&info->refs, 1, __ATOMIC_ACQ_REL)) {
            using Delete = void (*)(Type);
            reinterpret_cast<Delete>(pointer(info->vptr, sizeof(void *)))(info);
        }
    }
};
struct Identifier { std::string text; };
struct Value {
    Type type;
    bool is_null;
    Number number;
    char reserved[24];
    ~Value();
};
struct BindFunctionInput {
    void *client, *simple;
    std::vector<Expr> *arguments;
    Names *names;
    Value GetConstant(Index, bool) const;
    Value GetConstant(const Identifier &, bool) const;
    std::optional<Value> TryGetConstant(Index) const;
    std::optional<Value> TryGetConstant(const Identifier &) const;
};
struct Expression;
struct ResolveScalarFunctionTypesInput : BindFunctionInput {
    BoundScalar *bound;
    const std::vector<Expr> *children;
    const Expression &GetArgument(Index) const;
    const LogicalType &GetArgumentType(Index) const;
    std::vector<LogicalType> GetArgumentTypes() const;
};
static_assert(sizeof(ResolveScalarFunctionTypesInput) == 48 && sizeof(Value) == 48);
}

namespace {
void resolve(void *raw) {
    auto &in = *static_cast<duckdb::ResolveScalarFunctionTypesInput *>(raw);
    if (!in.client || !in.bound || !in.children || in.arguments != in.children ||
        in.children->size() != 1 || !in.names || *in.names != Names{"col0"})
        throw std::runtime_error("invalid resolver arguments");
    auto &child = reinterpret_cast<const Expression &>(in.GetArgument(0));
    auto types = in.GetArgumentTypes();
    if (&child != in.children->at(0).get() || child.result->id != 13 ||
        in.GetArgumentType(0).info->id != 13 || types.size() != 1 || types.at(0).info->id != 13)
        throw std::runtime_error("expected INTEGER before resolution");
    duckdb::LogicalType old{std::exchange(in.bound->arguments.at(0), &bigint)};
    in.bound->execute = [delta = std::make_shared<State>(5)](Chunk &chunk, ExpressionState &, Vector &out) {
        auto &x = chunk.columns.at(0);
        if (x.type->id != bigint.id) throw std::runtime_error("expected BIGINT after resolution");
        for (Index i = 0; i < chunk.count; ++i)
            if (x.valid(i)) out.get<Number>(i) = x.get<Number>(i) + delta->n;
    };
}

struct Quotient : Expression {
    BoundScalar function{};
    std::shared_ptr<const void> definition;
    std::vector<Type> arguments;
    Type logical_result;
    std::vector<Expr> children;
    void *bind_data = nullptr;
    explicit Quotient(std::shared_ptr<const void> source, std::vector<Expr> operands)
        : definition(std::move(source)), children(std::move(operands)) {
        type = 141;
        kind = 33;
        result = function.result = logical_result = &bigint;
    }
};
static_assert(sizeof(Quotient) == 504);

void scalar_plans(Schema &schema) {
    auto cast = std::make_shared<Scalar>();
    cast->signature.parameters[0].type = &any;
    cast->resolve = resolve;
    schema.add(26, "cpp_resolve", std::move(cast));

    auto identity = std::make_shared<Scalar>();
    identity->signature.parameters[0].type = identity->signature.result = &any;
    identity->resolve = [](void *raw) {
        auto &in = *static_cast<duckdb::ResolveScalarFunctionTypesInput *>(raw);
        Type type = in.GetArgumentType(0).info;
        if (!type->immortal) __atomic_add_fetch(&type->refs, 1, __ATOMIC_RELAXED);
        duckdb::LogicalType old{std::exchange(in.bound->result, type)};
    };
    identity->bind_expression = [](Rewrite &in) { return std::move(in.children->at(0)); };
    auto inferred = std::make_shared<Scalar>(*identity);
    inferred->resolve = nullptr;
    schema.add(26, "cpp_inferred", std::move(inferred));
    schema.add(26, "cpp_identity", std::move(identity));

    using Find = void *(*)(void *, Transaction, const Lookup &);
    auto find = reinterpret_cast<Find>(pointer(pointer(schema.entry, 0), (legacy ? 31 : 32) * sizeof(void *)));
    auto entry = static_cast<char *>(find(schema.entry, {}, Lookup{26, {"//"}}));
    if (!entry) throw std::runtime_error("missing division operator");
    using Definitions = std::vector<std::shared_ptr<const void>>;
    auto division = std::make_shared<Scalar>();
    division->signature.parameters = {{"x", &bigint, {}}, {"y", &bigint, {}}};
    division->signature.result = &any;
    division->info = std::const_pointer_cast<void>(reinterpret_cast<const Definitions *>(entry + 416)->at(0));
    division->bind_expression = [](Rewrite &in) -> Expr {
        auto &source = *reinterpret_cast<std::shared_ptr<void> *>(reinterpret_cast<char *>(in.bound) + 160);
        return std::make_unique<Quotient>(source, std::move(*in.children));
    };
    schema.add(26, "cpp_quotient", std::make_shared<Scalar>(*division));
    division->bind_expression = [](Rewrite &in) -> Expr {
        std::swap(in.children->at(0), in.children->at(1));
        auto &source = *reinterpret_cast<std::shared_ptr<void> *>(reinterpret_cast<char *>(in.bound) + 160);
        return std::make_unique<Quotient>(source, std::move(*in.children));
    };
    schema.add(26, "cpp_reordered", std::move(division));

    auto bad = std::make_shared<Scalar>();
    bad->resolve = [](void *raw) {
        static_cast<duckdb::ResolveScalarFunctionTypesInput *>(raw)->bound->result = &varchar;
    };
    schema.add(26, "cpp_bad_resolve", std::move(bad));

    auto rewrite = std::make_shared<Scalar>();
    rewrite->signature.parameters = {{"mode", &bigint, {}}, {"x", &bigint, {}}, {"ignored", &varchar, {}}};
    rewrite->bind = [](void *raw) -> Owner {
        auto &input = *static_cast<duckdb::BindFunctionInput *>(raw);
        auto mode = input.GetConstant(0, false);
        auto named = input.GetConstant({"mode"}, false);
        if (mode.type->id != bigint.id || named.number != mode.number ||
            input.TryGetConstant(3) || input.TryGetConstant({"missing"}) ||
            (mode.number == 1 && input.TryGetConstant({"x"})))
            throw std::runtime_error("incorrect constant lookup");
        return std::make_unique<RewriteData>(mode.number);
    };
    rewrite->modified_databases = [](void *client, ModifiedDatabases &input) {
        if (!client || !input.properties || !input.data || input.data->checked)
            throw std::runtime_error("invalid modified databases input");
        input.data->checked = true;
        if (input.data->n == 6) input.properties->modified["main"] = {0, 0, 0, 1}; // INSERT_DATA
    };
    rewrite->bind_expression = [](Rewrite &in) -> Expr {
        if (!in.client || !in.data || !in.data->checked || !in.bound ||
            in.bound->result->id != bigint.id || in.children->size() != 3)
            throw std::runtime_error("invalid expression rewrite input");
        auto &x = in.children->at(1);
        switch (in.data->n) {
        case 1: {
            // 2.0.1 inserted RequiresRebind immediately before Expression::Copy.
            using Copy = Expr (*)(const Expression *);
            auto copy = reinterpret_cast<Copy>(pointer(pointer(x.get(), 0), (legacy ? 18 : 19) * sizeof(void *)));
            return copy(x.get());
        }
        case 2: return std::move(x);
        case 3: return {};
        case 4: return std::move(in.children->at(2)); // wrong result type
        case 5: {
            auto consumed = std::move(x);
            throw std::runtime_error("rewrite rejected argument");
        }
        default: return std::make_unique<Constant>(in.data->n);
        }
    };
    rewrite->init = [](void *, const void *, State *data) {
        if (data->n != 3) throw std::runtime_error("initialized replaced scalar");
        return std::make_unique<State>(7);
    };
    rewrite->execute = [](Chunk &input, ExpressionState &state, Vector &out) {
        auto *local = static_cast<State *>(pointer(&state, 176));
        auto &x = input.columns.at(1);
        for (Index i = 0; i < input.count; ++i) {
            if (!x.valid(i) || !input.columns.at(2).valid(i)) throw std::runtime_error("strict callback saw NULL");
            out.get<Number>(i) = x.get<Number>(i) + local->n;
        }
    };
    schema.add(26, "cpp_rewrite", std::move(rewrite));
}

struct TableRef {
    uint8_t kind = 2; // subquery
    std::string sql;
    void *sample = nullptr;
    Index location = 0;
    std::shared_ptr<void> dependency;
    Names columns;
    void *subquery = nullptr; // This fixture supplies its own SQL without a SELECT tree.
    explicit TableRef(std::string sql) : sql(std::move(sql)) { ++counts.live; }
    virtual ~TableRef() { --counts.live; }
    virtual std::string render() const { return sql; }
};

static_assert(sizeof(TableRef) == 112);

struct LogicalOperator {
    uint8_t kind;
    std::vector<std::unique_ptr<LogicalOperator>> children;
    std::vector<Expr> expressions;
    std::vector<Type> types;
    Index cardinality = 0;
    bool estimated = false;
    explicit LogicalOperator(uint8_t kind) : kind(kind) { ++counts.live; }
    virtual ~LogicalOperator() { --counts.live; }
};
struct IndexedOperator : LogicalOperator {
    Index table_index;
    IndexedOperator(uint8_t kind, Index index) : LogicalOperator(kind), table_index(index) {}
};

void table_plans(Schema &schema) {
    auto fn = std::make_shared<Table>();
    fn->signature.result = &table;
    fn->replace = [](void *context, BindInput &in) -> std::unique_ptr<TableRef> {
        auto &arg = in.arguments->at(0);
        if (!context || arg.type->id != bigint.id) throw std::runtime_error("invalid table replacement input");
        if (arg.is_null) return {};
        if (arg.number == -1) return std::make_unique<TableRef>("(select missing_column)");
        if (arg.number == -2) return std::make_unique<TableRef>("(select 1 as a); select 2 as b");
        if (arg.number == -3) return std::make_unique<TableRef>("(select * from cpp_replace(1))");
        return std::make_unique<TableRef>(
            "(select i as id, nullif(i, 1) as n, [i, i+1] as pair, "
            "'replacement text' as label from range(" + std::to_string(arg.number) + ") t(i) order by i) src");
    };
    schema.add(25, "cpp_replace", std::make_shared<Table>(*fn));

    // A null replacement delegates to the ordinary table cursor.
    fn->bind = [](void *, BindInput &, std::vector<Type> &types, Names &names) -> Owner {
        names = {"fallback"};
        types = {&bigint};
        return std::make_unique<State>(1);
    };
    fn->scan = [](void *, ScanInput &in, Chunk &out) {
        out.count = std::exchange(in.bind->n, 0);
        if (out.count) out.columns.at(0).get<Number>(0) = 29;
        out.columns.at(0).buffer->set_size(out.count);
    };
    fn->bind_operator = [](void *context, BindInput &in, Index index, Names &names) -> std::unique_ptr<LogicalOperator> {
        if (!context) throw std::runtime_error("missing operator context");
        auto &arg = in.arguments->at(0);
        if (arg.is_null || arg.number == 0) return {};
        names = {"projected"};
        auto plan = std::make_unique<IndexedOperator>(arg.number < 0 ? 2 : 1, index); // filter or projection
        plan->children.push_back(std::make_unique<IndexedOperator>(29, index + 1)); // dummy scan
        plan->expressions.push_back(std::make_unique<Constant>(arg.number));
        return plan;
    };
    schema.add(25, "cpp_operator", std::move(fn));
}
}

namespace {
struct PlanningInput {
    void *client;
    void *owner;
    State *info;
};

struct InputRows : IndexedOperator {
    std::vector<Type> input_types;
    std::vector<std::vector<Expr>> rows;
};

using Plan = std::unique_ptr<LogicalOperator>;
struct Statement {
    Plan plan;
    std::vector<Type> types;
    Names names;
};

void check_input(PlanningInput &in, const Plan &plan) {
    if (!in.owner || !in.client || !in.info || !plan) throw std::runtime_error("invalid planning context");
    size_t arity;
    switch (plan->kind) {
    case 25: case 29: case 31: arity = 0; break;
    case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 28: arity = 1; break;
    case 52: case 54: case 56: case 75: case 76: case 77: case 78: case 79: arity = 2; break;
    default: throw std::runtime_error("unexpected logical operator");
    }
    using Bindings = std::vector<std::pair<Index, Index>> (*)(LogicalOperator *);
    auto get = reinterpret_cast<Bindings>(pointer(pointer(plan.get(), 0), 3 * sizeof(void *)));
    if (plan->children.size() != arity || get(plan.get()).size() != plan->types.size() ||
        (plan->kind == 1 && plan->types.size() != plan->expressions.size()))
        throw std::runtime_error("incorrect logical operator arity");
    for (auto &child : plan->children) check_input(in, child);
}

struct Scan : IndexedOperator {
    char callbacks[320];
    Names path;
    char other[168];
    std::vector<Type> returned;
    Names names;
};
static_assert(sizeof(Scan) == 672);

struct BinaryCall : Expression {
    char callbacks[200];
    Names path;
    char signature[176];
    std::vector<Expr> children;
};
struct BooleanPair : Expression { std::vector<Expr> children; };
static_assert(sizeof(BinaryCall) == 496 && sizeof(BooleanPair) == 96);

void expect_scan(LogicalOperator &input, const std::string &function) {
    if (input.kind != 25) throw std::runtime_error("expected table scan");
    auto &scan = static_cast<Scan &>(input);
    if (scan.table_index || !scan.children.empty() || scan.path.back() != function || scan.returned != scan.types ||
        scan.types.size() != 1 || scan.types.front()->id != 14 || scan.names.size() != 1 || scan.names.front().empty())
        throw std::runtime_error("invalid table scan");
}

void change_right(Expr &expr, uint8_t type, const std::string &name, Number n) {
    if (expr->kind != 33 || expr->type != type) throw std::runtime_error("expected binary function");
    auto &call = static_cast<BinaryCall &>(*expr);
    if (call.path.back() != name || call.children.size() != 2 || call.children.front()->kind != 28 ||
        call.children.back()->kind != 31 || call.children.back()->result->id != 14)
        throw std::runtime_error("incorrect binary function arguments");
    call.children.back() = std::make_unique<Constant>(n);
}

struct BorrowedClientConstant : Constant {
    std::weak_ptr<void> client;
    explicit BorrowedClientConstant(void *ptr) : Constant(42), client(*static_cast<std::weak_ptr<void> *>(ptr)) {
        if (client.lock().get() != ptr) throw std::runtime_error("invalid planner client");
    }
    ~BorrowedClientConstant() override {
        std::fprintf(stderr, "planning release: client %s\n", client.expired() ? "expired" : "alive");
    }
};

template<class Method> Method expression_method(const Expr &expr, size_t slot) {
    return reinterpret_cast<Method>(pointer(pointer(expr.get(), 0), slot * sizeof(void *)));
}
bool equal_expr(const Expr &a, const Expr &b) {
    using Equal = bool (*)(const Expression *, const Expression &);
    return expression_method<Equal>(a, 10)(a.get(), *b);
}
bool propagates_nulls(const Expr &expr) {
    using Propagates = bool (*)(const Expression *);
    return expression_method<Propagates>(expr, 15)(expr.get());
}
Expr checked_copy(const Expr &expr) {
    using Copy = Expr (*)(const Expression *);
    using Hash = uint64_t (*)(const Expression *);
    auto copy = expression_method<Copy>(expr, legacy ? 18 : 19)(expr.get());
    if (!copy || !equal_expr(expr, copy) || !equal_expr(copy, expr) ||
        expression_method<Hash>(expr, 9)(expr.get()) != expression_method<Hash>(copy, 9)(copy.get()))
        throw std::runtime_error("unequal expression copy");
    return copy;
}

template<class T> T &field(void *object, size_t offset) {
    return *reinterpret_cast<T *>(static_cast<char *>(object) + offset);
}
LogicalOperator *find_node(LogicalOperator &plan, uint8_t kind) {
    if (plan.kind == kind) return &plan;
    for (auto &child : plan.children) if (auto match = find_node(*child, kind)) return match;
    return nullptr;
}
// A UNION aligns the branch types with another projection. ORDER BY
// can also project away its hidden sort column above the expression.
Expr &projected(LogicalOperator &plan, uint8_t type) {
    auto *node = &plan;
    while (node) {
        if (node->kind == 1 && !node->expressions.empty() && node->expressions.front()->type == type)
            return node->expressions.front();
        if (node->children.size() != 1) break;
        node = node->children[0].get();
    }
    throw std::runtime_error("missing projected expression");
}

struct JoinCondition {
    Expr left, right;
    uint8_t comparison;
    void *left_stats, *right_stats;
};
struct OrderKey {
    uint8_t direction, nulls;
    Expr expression;
    void *stats;
};
static_assert(sizeof(JoinCondition) == 40 && sizeof(OrderKey) == 24);

struct TopN : LogicalOperator {
    std::vector<OrderKey> keys;
    Index count = 3, offset = 1;
    std::optional<Index> unpruned;
    std::shared_ptr<void> dynamic;
    TopN() : LogicalOperator(8) {}
};
struct EmptyResult : LogicalOperator {
    std::vector<Type> schema{&bigint};
    std::vector<std::pair<Index, Index>> bindings{{0, 0}};
    EmptyResult() : LogicalOperator(30) {}
};
static_assert(sizeof(TopN) == 176 && sizeof(EmptyResult) == 152);

Plan &find_slot(Plan &plan, uint8_t kind) {
    if (plan->kind == kind) return plan;
    for (auto &child : plan->children) if (find_node(*child, kind)) return find_slot(child, kind);
    throw std::runtime_error("missing operator to replace");
}

// Exercise the package-facing virtual methods immediately after changing
// a map, while parent expressions still need their binding information.
using BoundColumns = std::vector<std::pair<Index, Index>>;
BoundColumns columns_of(LogicalOperator *node) {
    using Get = BoundColumns (*)(LogicalOperator *);
    return reinterpret_cast<Get>(pointer(pointer(node, 0), 3 * sizeof(void *)))(node);
}
BoundColumns project_map(LogicalOperator *node, size_t offset, std::vector<Index> map) {
    field<std::vector<Index>>(node, offset) = std::move(map);
    using Resolve = void (*)(LogicalOperator *);
    reinterpret_cast<Resolve>(pointer(pointer(node, 0), 16 * sizeof(void *)))(node);
    auto result = columns_of(node);
    if (result.size() != node->types.size()) throw std::runtime_error("projection map changed binding width");
    return result;
}

// New package operators can arrive before their types have been resolved.
bool replace_tree(Statement &s, Index &next_table) {
    const auto &name = s.names.at(0);
    if (name == "replace_root") {
        auto project = std::make_unique<IndexedOperator>(1, next_table++);
        project->children.push_back(std::make_unique<IndexedOperator>(29, next_table++));
        project->expressions.push_back(std::make_unique<Constant>(47));
        s.plan = std::move(project);
    } else if (name == "empty_result") {
        s.plan = std::make_unique<EmptyResult>();
    } else if (name == "erase_filter") {
        auto &filter = find_slot(s.plan, 2);
        Plan input = std::move(filter->children.at(0));
        filter = std::move(input);
    } else if (name == "swap_scans" || name == "lost_binding") {
        auto &cross = find_slot(s.plan, 54);
        if (name == "swap_scans") std::swap(cross->children.at(0), cross->children.at(1));
        else {
            Plan input = std::move(cross->children.at(1));
            cross = std::move(input);
        }
    } else if (name == "project_map" || name == "invalid_map") {
        auto &filter = find_slot(s.plan, 2);
        if (filter->types.size() != 2) throw std::runtime_error("expected two input columns");
        if (name == "invalid_map") {
            field<std::vector<Index>>(filter.get(), 104).push_back(2);
            filter->types.clear();
        } else {
            auto original = columns_of(filter.get());
            auto mapped = project_map(filter.get(), 104, {1});
            if (mapped != BoundColumns{original.at(1)} || filter->types.at(0)->id != bigint.id)
                throw std::runtime_error("filter projection map ignored");
        }
    } else if (name == "join_map") {
        auto &join = find_slot(s.plan, 52);
        auto original = columns_of(join.get());
        auto mapped = project_map(join.get(), 112, {1, 0});
        if (mapped != BoundColumns{original.at(1), original.at(0), original.at(2)})
            throw std::runtime_error("join projection map ignored");
        auto &column = projected(*s.plan, 228);
        field<Index>(column.get(), 72) = mapped.at(0).first;
        field<Index>(column.get(), 80) = mapped.at(0).second;
    } else if (name == "order_map") {
        auto &order = find_slot(s.plan, 7);
        auto original = columns_of(order.get());
        auto mapped = project_map(order.get(), 128, {1, 0});
        if (mapped != BoundColumns{original.at(1), original.at(0)} ||
            order->types.at(0)->id != bigint.id || order->types.at(1)->id != varchar.id)
            throw std::runtime_error("order projection map ignored");
        project_map(order.get(), 128, {});
    } else if (name == "dummy_map" || name == "placeholder_map") {
        auto &filter = find_slot(s.plan, 2);
        auto product = std::make_unique<LogicalOperator>(54);
        product->children.push_back(std::make_unique<IndexedOperator>(29, next_table++));
        product->children.push_back(std::move(filter->children.at(0)));
        filter->children.at(0) = std::move(product);
        field<std::vector<Index>>(filter.get(), 104).push_back(name == "dummy_map" ? 1 : 0);
        filter->types.clear();
        Plan root = std::move(filter);
        s.plan = std::move(root);
    } else if (name == "repeat_cte") {
        auto &cte = find_slot(s.plan, 79);
        auto &project = find_slot(cte->children.at(1), 1);
        auto &first = project->expressions.at(0);
        auto &second = project->expressions.at(1);
        if (first->kind != 28 || second->kind != 28) throw std::runtime_error("expected CTE references");
        field<Index>(second.get(), 80) = field<Index>(first.get(), 80);
    } else if (name == "make_top_n") {
        auto &limit = find_slot(s.plan, 6);
        auto &order = limit->children.at(0);
        if (order->kind != 7) throw std::runtime_error("expected sorted input");
        auto top = std::make_unique<TopN>();
        top->keys = std::move(field<std::vector<OrderKey>>(order.get(), 104));
        top->keys.at(0).direction = 3;
        top->children.push_back(std::move(order->children.at(0)));
        limit = std::move(top);
    } else if (name == "insert_project" || name == "duplicate_index" || name == "wrong_schema") {
        auto &root = find_slot(s.plan, 1);
        auto &child = root->children.at(0);
        if (child->kind != 25) throw std::runtime_error("expected projected scan");
        Index index = name == "duplicate_index" ? field<Index>(child.get(), 104) : next_table++;
        auto project = std::make_unique<IndexedOperator>(1, index);
        project->children.push_back(std::move(child));
        project->expressions.push_back(std::make_unique<Constant>(19));
        if (name == "wrong_schema") project->types.push_back(&varchar);
        auto &column = root->expressions.at(0);
        if (column->kind != 28) throw std::runtime_error("expected column reference");
        field<Index>(column.get(), 72) = index;
        child = std::move(project);
    } else return false;
    return true;
}

bool rewrite_tree(Statement &s) {
    auto &name = s.names.at(0);
    if (name == "copy_gather" || name == "bad_gather") {
        auto *window = find_node(*s.plan, 4);
        if (!window || window->expressions.size() != 1) throw std::runtime_error("expected one gather");
        auto &expr = window->expressions.at(0);
        auto copy = checked_copy(expr);
        if (!field<bool>(copy.get(), 201) || field<std::vector<Expr>>(copy.get(), 96).size() != 2)
            throw std::runtime_error("expected DISTINCT and a separator");
        if (name == "bad_gather") field<std::vector<OrderKey>>(copy.get(), 168).at(0).direction = 3;
        expr = std::move(copy);
        return true;
    }
    if (name == "change_window" || name == "bad_window") {
        auto *window = find_node(*s.plan, 4);
        if (!window || window->expressions.size() != 1) throw std::runtime_error("expected one window");
        auto &expr = window->expressions.at(0);
        if (expr->kind != 38 || expr->type != 125 || !pointer(expr.get(), 80) ||
            field<Names>(pointer(expr.get(), 80), 136).back() != "row_number")
            throw std::runtime_error("expected row_number");
        auto copy = checked_copy(expr);
        auto &key = field<std::vector<OrderKey>>(copy.get(), 168).at(0);
        if (!key.expression || key.direction != 2) throw std::runtime_error("expected ascending window order");
        if (name == "bad_window") field<bool>(copy.get(), 201) = true; // DISTINCT
        else key.direction = 3;
        expr = std::move(copy);
        return true;
    }
    if (name == "change_filtered") {
        auto *aggregate = find_node(*s.plan, 3);
        if (!aggregate) throw std::runtime_error("expected a filtered aggregate");
        auto &expr = aggregate->expressions.at(0);
        auto copy = checked_copy(expr);
        auto &filter = field<Expr>(copy.get(), 528);
        if (!filter) throw std::runtime_error("missing aggregate filter");
        change_right(filter, 27, "<", 3);
        expr = std::move(copy);
        return true;
    }
    if (name == "change_set" || name == "change_cte" || name == "bad_cte" || name == "change_subquery") {
        auto *root = find_node(*s.plan, name == "change_set" ? 75 : 79);
        if (!root || root->children.size() != 2) throw std::runtime_error("expected two branches");
        if (name == "change_cte" || name == "bad_cte") {
            auto *ref = find_node(*root->children[1], 31);
            if (!ref || field<Index>(ref, 136) != field<Index>(root, 136))
                throw std::runtime_error("expected a materialized CTE reference");
            if (name == "bad_cte") ++field<Index>(ref, 136);
        }
        if (name == "change_subquery") {
            auto *consumer = find_node(*root->children[1], 1);
            if (!consumer || consumer->expressions.at(0)->kind != 35)
                throw std::runtime_error("expected a scalar subquery parameter");
            consumer->expressions[0] = checked_copy(consumer->expressions[0]);
        }
        change_right(projected(*root->children[0], 141), 141, "+", 10);
        return true;
    }
    if (name == "change_capture" || name == "bad_lambda_body" || name == "bad_lambda_slot") {
        auto &expr = projected(*s.plan, 141);
        auto copy = checked_copy(expr);
        auto &extract = static_cast<BinaryCall &>(*copy);
        if (extract.path.back() != "list_extract" || extract.children.at(0)->kind != 33)
            throw std::runtime_error("expected extraction from a scalar");
        auto &call = static_cast<BinaryCall &>(*extract.children.at(0));
        if (call.path.back() != "list_transform" || call.children.size() != 3 || propagates_nulls(extract.children[0]))
            throw std::runtime_error("expected transform with capture");
        auto &lambda = call.children[1];
        if (lambda->kind != 41 || lambda->type != 231 || lambda->result->id != 106 || call.children[2]->kind != 28 ||
            !field<std::vector<Expr>>(lambda.get(), 80).empty() || field<Index>(lambda.get(), 104) != 1 ||
            field<Names>(lambda.get(), 112) != Names{"x"})
            throw std::runtime_error("expected bound lambda and column");
        auto &visible = field<Expr>(lambda.get(), 72);
        auto *bind = pointer(&call, 496);
        if (!bind || !visible || visible->kind != 33) throw std::runtime_error("missing lambda body");
        auto &bound = field<Expr>(bind, 16);
        if (!bound || visible.get() == bound.get() || !equal_expr(visible, bound))
            throw std::runtime_error("lambda bind expression differs");
        auto &sum = static_cast<BinaryCall &>(*visible);
        if (sum.path.back() != "+" || sum.children.size() != 2) throw std::runtime_error("expected addition");
        for (Index i = 0; i < 2; ++i) {
            auto &slot = sum.children[i];
            if (slot->type != 227 || slot->kind != 36 || field<Index>(slot.get(), 72) != i)
                throw std::runtime_error("incorrect local lambda slot");
        }
        if (name == "change_capture") {
            auto &second = find_node(*s.plan, 1)->expressions.at(1);
            if (second->kind != 28) throw std::runtime_error("expected second column");
            call.children[2] = checked_copy(second);
        } else if (name == "bad_lambda_body") {
            field<Index>(sum.children[1].get(), 72) = 0;
        } else {
            field<Index>(sum.children[1].get(), 72) = 2;
            field<Index>(static_cast<BinaryCall &>(*bound).children[1].get(), 72) = 2;
        }
        expr = std::move(copy);
        return true;
    }
    if (name == "change_case" || name == "change_cast" || name == "change_coalesce") {
        auto &expr = projected(*s.plan, name == "change_case" ? 150 : name == "change_cast" ? 12 : 152);
        auto copy = checked_copy(expr);
        if (name == "change_case") {
            if (copy->type != 150 || copy->kind != 26) throw std::runtime_error("expected CASE");
            auto &pair = field<std::vector<std::pair<Expr, Expr>>>(copy.get(), 72).at(0);
            change_right(pair.first, 27, "<", 2);
        } else if (name == "change_cast") {
            if (copy->type != 12 || copy->kind != 33) throw std::runtime_error("expected a cast");
            change_right(static_cast<BinaryCall &>(*copy).children.at(0), 141, "+", 10);
        } else {
            if (copy->type != 152 || copy->kind != 34 || propagates_nulls(copy))
                throw std::runtime_error("expected COALESCE");
            static_cast<BooleanPair &>(*copy).children.at(1) = std::make_unique<Constant>(42);
        }
        expr = std::move(copy);
        return true;
    }
    if (name == "change_join" || name == "bad_join") {
        auto *join = find_node(*s.plan, 52);
        if (!join || join->children.size() != 2 || field<uint8_t>(join, 97) != 3)
            throw std::runtime_error("expected an inner comparison join");
        auto &conditions = field<std::vector<JoinCondition>>(join, 160);
        auto &eq = conditions.at(0);
        if (conditions.size() != 1 || eq.comparison != 25 || !eq.left || !eq.right ||
            eq.left->kind != 28 || eq.right->kind != 28 ||
            field<Index>(eq.left.get(), 72) == field<Index>(eq.right.get(), 72))
            throw std::runtime_error("expected different join bindings");
        if (name == "bad_join") field<Index>(eq.left.get(), 72) = field<Index>(eq.right.get(), 72);
        else eq.comparison = 27;
        return true;
    }
    if (name == "change_aggregate" || name == "bad_aggregate") {
        auto *aggregate = find_node(*s.plan, 3);
        if (!aggregate || aggregate->expressions.size() != 1)
            throw std::runtime_error("expected one aggregate");
        auto &expr = aggregate->expressions.at(0);
        if (expr->type != 101 || expr->kind != 25 || field<Names>(expr.get(), 288).back() != "max")
            throw std::runtime_error("expected bound max");
        auto copy = checked_copy(expr);
        if (name == "bad_aggregate") field<uint8_t>(copy.get(), 520) = 2;
        else change_right(field<std::vector<Expr>>(copy.get(), 488).at(0), 141, "+", 10);
        expr = std::move(copy);
        return true;
    }
    if (name == "change_sort" || name == "bad_sort") {
        auto *order = find_node(*s.plan, 7);
        auto *limit = find_node(*s.plan, 6);
        if (!order || !limit || field<Index>(limit, 112) != 2 || field<Index>(limit, 144) != 1)
            throw std::runtime_error("expected LIMIT 2 OFFSET 1");
        auto &key = field<std::vector<OrderKey>>(order, 104).at(0);
        if (!key.expression || key.direction != 2) throw std::runtime_error("expected ascending sort");
        key.direction = name == "bad_sort" ? 0 : 3;
        field<Index>(limit, 112) = 3;
        field<Index>(limit, 144) = 2;
        return true;
    }
    if (name == "change_null_test" || name == "change_upper") {
        auto *projection = find_node(*s.plan, 1);
        if (!projection) throw std::runtime_error("missing unary projection");
        auto &expr = projection->expressions.at(0);
        auto copy = checked_copy(expr);
        if (name == "change_null_test") {
            if (copy->kind != 34 || copy->type != 14 || propagates_nulls(copy))
                throw std::runtime_error("expected IS NULL");
            copy->type = 15;
        } else {
            if (copy->kind != 33 || static_cast<BinaryCall &>(*copy).path.back() != "upper")
                throw std::runtime_error("expected upper");
            static_cast<BinaryCall &>(*copy).path.back() = "lower";
        }
        expr = std::move(copy);
        return true;
    }
    return false;
}

void post_bind(PlanningInput &in, Statement &s) {
    check_input(in, s.plan);
    if (s.types != s.plan->types || s.types.size() != s.names.size() || pointer(in.owner, 16) != in.client)
        throw std::runtime_error("invalid bound statement");
    // A statically linked package obtains the properties through its own
    // Binder implementation, saves the return type and writes it back.
    auto global = static_cast<uint8_t *>(pointer(in.owner, 296));
    if (!global || !global[8 + 112] || !global[8 + 113] || global[8 + 114])
        throw std::runtime_error("invalid binder statement properties");
    global[8 + 114] = s.names[0] == "change_return_type" ? 1 : 0;
    if (s.names[0] == "reject_bind") throw std::runtime_error("statement rejected by post-bind");
    if (s.names[0] == "change_type") {
        duckdb::LogicalType old{std::exchange(s.types[0], &varchar)};
        return;
    }
    if (replace_tree(s, field<Index>(global, 0)) || rewrite_tree(s) || s.plan->kind != 1) return;
    auto &input = *s.plan->children.front();
    auto &expr = s.plan->expressions.front();
    if (s.names[0] == "borrow_client" || s.names[0] == "reject_borrow") {
        expr = std::make_unique<BorrowedClientConstant>(in.client);
        if (s.names[0] == "reject_borrow") throw std::runtime_error("rejected after replacement");
        return;
    }
    if (s.names[0] == "inspect_nulls") {
        if (expr->type != 25 || propagates_nulls(expr) || !propagates_nulls(s.plan->expressions.at(1)) ||
            propagates_nulls(s.plan->expressions.at(2))) throw std::runtime_error("invalid null propagation");
        s.names[0] = "checked_nulls";
        return;
    }
    if (s.names[0] == "change_math" || s.names[0] == "test_filter" || s.names[0] == "bad_filter") {
        if (input.kind != 2 || input.children.size() != 1 || input.expressions.size() != 1 ||
            input.types != input.children[0]->types) throw std::runtime_error("expected typed filter");
        if (s.names[0] == "bad_filter") {
            input.expressions.front() = std::make_unique<Constant>(1);
        } else if (s.names[0] == "test_filter") {
            if (input.children[0]->kind != 28) throw std::runtime_error("expected filtered VALUES");
            change_right(input.expressions.front(), 27, "<", 3);
        } else {
            expect_scan(*input.children[0], "range");
            change_right(input.expressions.front(), 27, "<", 2);
            auto copy = checked_copy(expr);
            change_right(copy, 141, "+", 10);
            if (equal_expr(expr, copy)) throw std::runtime_error("equal after replacing operand");
            expr = std::move(copy);
        }
        return;
    }
    if (s.names[0] == "test_bool") {
        expect_scan(input, "generate_series");
        change_right(expr, 25, "=", 2);
        return;
    }
    if (s.names[0] == "test_or") {
        if (expr->kind != 30 || expr->type != 51) throw std::runtime_error("expected OR");
        auto copy = checked_copy(expr);
        if (propagates_nulls(copy)) throw std::runtime_error("OR propagates nulls");
        change_right(static_cast<BooleanPair &>(*copy).children.at(1), 25, "=", 1);
        if (equal_expr(expr, copy)) throw std::runtime_error("equal after replacing nested operand");
        expr = std::move(copy);
        return;
    }
    if (s.names[0] == "bad_scan") {
        expect_scan(input, "range");
        static_cast<Scan &>(input).names[0] = "changed";
        return;
    }
    if (s.names[0] == "rewrite_values") {
        auto &child = *s.plan->children.front();
        if (child.kind != 28 || child.children.size() != 1 || child.children.front()->kind != 29 ||
            s.plan->expressions.at(0)->kind != 28) throw std::runtime_error("expected a VALUES scan");
        auto &scan = static_cast<InputRows &>(child);
        if (scan.input_types.size() != 2 || scan.rows.size() != 2 ||
            scan.input_types[0]->id != 14 || scan.input_types[1]->id != 14)
            throw std::runtime_error("bad VALUES types or cardinality");
        scan.rows.at(1).at(1) = std::make_unique<Constant>(42);
        return;
    }
    if (s.names[0] == "lost_column") { s.plan->expressions.clear(); return; }
    if (s.names[0] != "rewrite_me") return;
    auto &x = s.plan->expressions.at(0);
    if (x->kind != 31 || x->result->id != bigint.id || x->alias != s.names[0] || in.info->n != 11)
        throw std::runtime_error("incorrect projected expression");
    auto &v = static_cast<Constant &>(*x).value;
    x = std::make_unique<Constant>(v.number + in.info->n);
    s.names[0] = "rewritten";
}

void optimize(PlanningInput &in, Plan &p, bool before) {
    check_input(in, p);
    if (pointer(in.owner, 0) != in.client || !pointer(in.owner, 8))
        throw std::runtime_error("invalid optimizer input");
    if (p->kind != 1) return;
    auto &x = p->expressions.at(0);
    if (x->alias == "rewrite_values" && !before) {
        auto &column = *reinterpret_cast<Index *>(reinterpret_cast<char *>(x.get()) + 80);
        if (x->kind != 28 || column) throw std::runtime_error("wrong VALUES projection");
        column = 1;
        return;
    }
    if (x->alias == "replace_optimizer") {
        if (!before && (x->kind != 31 || static_cast<Constant &>(*x).value.number != 17))
            throw std::runtime_error("pre-optimizer replacement did not survive");
        auto project = std::make_unique<IndexedOperator>(1, field<Index>(p.get(), 104));
        project->children.push_back(std::move(p->children.at(0)));
        auto value = std::make_unique<Constant>(before ? 17 : 23);
        value->alias = x->alias;
        project->expressions.push_back(std::move(value));
        p = std::move(project);
        return;
    }
    if (x->alias == "reject_optimize" && !before) throw std::runtime_error("optimizer rejected the plan");
    if (x->alias == "consume" && before) { p.reset(); return; }
    if (x->alias != "rewritten") return;
    auto &v = static_cast<Constant &>(*x).value;
    if (before) v.number *= in.info->n;
    else v.number -= in.info->n;
}
}

namespace duckdb {
struct DBConfig;
#if IB_DUCKDB_PATCH != 0
// Package-owned syntax tree and parser, retrieved through the loader.
struct ParsedQuery {
    uint8_t kind = 1;
    std::string text;
    explicit ParsedQuery(std::string sql) : text(std::move(sql)) { ++counts.live; }
    virtual ~ParsedQuery() { --counts.live; }
    virtual std::string render() const { return text; }
};
struct Parser {
    std::vector<std::unique_ptr<ParsedQuery>> statements;
    __attribute__((visibility("default"))) void ParseQuery(const std::string &sql);
};
void Parser::ParseQuery(const std::string &sql) {
    statements.push_back(std::make_unique<ParsedQuery>(sql));
}
struct CompiledGrammar {
    __attribute__((visibility("default"))) static std::shared_ptr<void> DefaultGrammar();
};
std::shared_ptr<void> CompiledGrammar::DefaultGrammar() { return std::make_shared<State>(1); }
#endif
struct ParsedValue {
    std::string sql;
    explicit ParsedValue(std::string text) : sql(std::move(text)) { ++counts.live; }
    virtual ~ParsedValue() { --counts.live; }
    virtual bool aggregate() const { return false; }
    virtual bool window() const { return false; }
    virtual bool subquery() const { return false; }
    virtual bool scalar() const { return true; }
    virtual bool parameter() const { return false; }
    virtual std::string name() const { return sql; }
    virtual std::string render() const { return sql; }
};
struct PlannerState : State {
    using State::State;
    bool broken_schema = false;
};
struct PlannerExtension {
#if IB_DUCKDB_PATCH != 0
    void (*before)(PlanningInput &, ParsedQuery &) = [](PlanningInput &input, ParsedQuery &query) {
        if (!input.info || !input.client || input.info->n != 11) throw std::runtime_error("invalid pre-bind input");
        if (query.text.find("reject_before") != std::string::npos)
            throw std::runtime_error("statement rejected before binding");
        if (query.text.find("rewrite_before") != std::string::npos) query.text = "select 3";
    };
#endif
    void (*post)(PlanningInput &, Statement &) = post_bind;
    int (*sql_value)(PlanningInput &, const std::string &, std::unique_ptr<ParsedValue> &) =
        [](PlanningInput &input, const std::string &name, std::unique_ptr<ParsedValue> &value) {
            if (!input.info || input.info->n != 11 || !input.client || !input.owner || value)
                throw std::runtime_error("invalid SQL value input");
            if (name == "cpp_answer") value = std::make_unique<ParsedValue>("40 + 2");
            if (name == "cpp_loop") value = std::make_unique<ParsedValue>("cpp_loop");
            if (name == "cpp_bad_value") value = std::make_unique<ParsedValue>("1; select 2");
            auto &state = static_cast<PlannerState &>(*input.info);
            if (name == "cpp_broken_schema") {
                state.broken_schema = true;
                value = std::make_unique<ParsedValue>("1");
            }
            if (name == "current_schema" && state.broken_schema)
                value = std::make_unique<ParsedValue>("missing_schema_column");
            if (name == "current_user" || name == "current_schema" || name == "current_catalog") return 1;
            return 0;
        };
    std::shared_ptr<State> info = std::make_shared<PlannerState>(11);
    static void Register(DBConfig &, PlannerExtension);
};
struct OptimizerExtension {
    void (*after)(PlanningInput &, Plan &) = [](PlanningInput &in, Plan &p) { optimize(in, p, false); };
    void (*before)(PlanningInput &, Plan &) = [](PlanningInput &in, Plan &p) { optimize(in, p, true); };
    std::shared_ptr<State> info = std::make_shared<State>(3);
    static void Register(DBConfig &, OptimizerExtension);
};
}

namespace {
void statement_plans(void *loader) {
    auto &config = *reinterpret_cast<duckdb::DBConfig *>(static_cast<char *>(pointer(loader, 0)) + 16);
    duckdb::PlannerExtension::Register(config, {});
    duckdb::OptimizerExtension::Register(config, {});
}
}

extern "C" __attribute__((visibility("default"))) void cppplanning_duckdb_cpp_init(void *loader) {
    Schema schema(loader, legacy);
    scalar_plans(schema);
    table_plans(schema);
    statement_plans(loader);
}
