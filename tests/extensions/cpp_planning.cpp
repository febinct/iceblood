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
    schema.add(26, "cpp_identity", std::move(identity));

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
    explicit TableRef(std::string sql) : sql(std::move(sql)) { ++counts.live; }
    virtual ~TableRef() { --counts.live; }
    virtual std::string render() const { return sql; }
};

struct LogicalOperator {
    uint8_t kind;
    std::vector<std::unique_ptr<LogicalOperator>> children;
    std::vector<Expr> expressions;
    std::vector<Type> types;
    Index cardinality = 0;
    bool estimated = false;
    Index table_index;
    LogicalOperator(uint8_t kind, Index index) : kind(kind), table_index(index) { ++counts.live; }
    virtual ~LogicalOperator() { --counts.live; }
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
        auto plan = std::make_unique<LogicalOperator>(arg.number < 0 ? 2 : 1, index); // filter or projection
        plan->children.push_back(std::make_unique<LogicalOperator>(29, index + 1)); // dummy scan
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

struct InputRows : LogicalOperator {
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
    if (!in.owner || !in.client || !in.info || !plan || plan->kind != 1 || plan->children.size() != 1 ||
        !plan->children[0] || (plan->children[0]->kind != 29 && plan->children[0]->kind != 28) ||
        plan->types.size() != plan->expressions.size())
        throw std::runtime_error("invalid planning context");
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
    auto &x = p->expressions.at(0);
    if (x->alias == "rewrite_values" && !before) {
        auto &column = *reinterpret_cast<Index *>(reinterpret_cast<char *>(x.get()) + 80);
        if (x->kind != 28 || column) throw std::runtime_error("wrong VALUES projection");
        column = 1;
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
    void (*sql_value)() = nullptr;
    std::shared_ptr<State> info = std::make_shared<State>(11);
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
