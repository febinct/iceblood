// Standalone parser and operator callbacks with no DuckDB dependencies.
#include "cpp_syntax_fixture.cpp"

namespace duckdb {
struct SQLStatement {
    virtual ~SQLStatement() = default;
    virtual std::string ToString() const { return query; }
    virtual std::unique_ptr<SQLStatement> Copy() const = 0;
    uint8_t type = 1;
    uint32_t offset = 0, length = 0;
    std::unordered_map<std::string, uint64_t> params;
    bool anonymous = false;
    std::string query;
};
struct ExtensionStatement : SQLStatement {
    ParserExtension parser;
    std::unique_ptr<Item> data;
};
struct SelectStatement : SQLStatement {
    void *node = nullptr;
    std::unique_ptr<SQLStatement> Copy() const override { return std::make_unique<SelectStatement>(*this); }
};
struct ClientContextState { virtual ~ClientContextState() = default; };
struct PrqlState : ClientContextState { std::unique_ptr<SQLStatement> statement; };
}

namespace {
using Types = std::vector<const Type *>;
struct Expression {
    virtual ~Expression() = default;
    uint8_t type = 75, kind = 31;
    std::string alias;
    uint32_t offset = 0, length = 0;
    const Type *result = &bigint;
    void *stats = nullptr;
};
struct Constant : Expression {
    Value value;
    explicit Constant(int64_t n) { value.number = n; }
};
struct DecimalType : Type {
    uint8_t width = 38, scale = 38;
    DecimalType() { kind = 2; id = 21; physical = 204; }
};
const DecimalType decimal;
struct ListType : Type {
    const Type *child = &decimal;
    ListType() { kind = 4; id = 101; physical = 23; }
};
const ListType decimal_list;
struct Children {
    virtual ~Children() = default;
    uint8_t tag = 2;
    std::vector<Value> values;
};
std::unique_ptr<Constant> fraction(bool null) {
    auto item = std::make_unique<Constant>(0);
    item->result = item->value.type = &decimal;
    item->value.null = null;
    constexpr unsigned __int128 scaled =
        static_cast<unsigned __int128>(1234567890123456789ULL) * 10000000000000000000ULL + 123456789012345678ULL;
    item->value.number = static_cast<int64_t>(scaled);
    item->value.hi = static_cast<int64_t>(scaled >> 64);
    return item;
}
std::unique_ptr<Constant> fractions() {
    auto item = std::make_unique<Constant>(0);
    item->result = item->value.type = &decimal_list;
    auto children = std::make_shared<Children>();
    children->values = {fraction(false)->value, fraction(true)->value};
    item->value.info = children;
    return item;
}
struct Column : Expression {
    uint64_t table = 4, column = 0, depth = 0;
    Column() { type = 228; kind = 28; }
};
using Expressions = std::vector<std::unique_ptr<Expression>>;
struct Node {
    virtual ~Node() = default;
    uint8_t kind;
    std::vector<std::unique_ptr<Node>> children;
    Expressions expressions;
    Types types;
    uint64_t cardinality = 0;
    bool estimated = false;
    explicit Node(uint8_t kind) : kind(kind) {}
};
struct Values : Node {
    uint64_t table = 4;
    Types inputs = {&bigint};
    std::vector<Expressions> rows;
    Values() : Node(28) { children.push_back(std::make_unique<Node>(29)); }
    explicit Values(int n) : Values() {
        for (int i : {n, n + 5}) rows.emplace_back().push_back(std::make_unique<Constant>(i));
    }
};
struct Ordered : Node {
    struct Key {
        uint8_t direction = 3, nulls = 3;
        std::unique_ptr<Column> column = std::make_unique<Column>();
        std::unique_ptr<Expression> stats;
    };
    std::vector<Key> keys;
    std::vector<uint64_t> projection;
    Ordered() : Node(7), keys(1) { children.push_back(std::make_unique<Values>(42)); }
};
struct Limited : Node {
    struct Limit {
        uint8_t kind = 1;
        uint64_t count = 1;
        double percentage = -1;
        std::unique_ptr<Expression> expression;
    } take, skip;
    std::optional<uint64_t> unpruned;
    Limited() : Node(6) {}
};
static_assert(sizeof(Ordered) == 152 && sizeof(Limited) == 184);
struct Bound {
    std::unique_ptr<Node> plan;
    Types types;
    std::vector<std::string> names;
    uint8_t operation = 0;
    std::vector<std::shared_ptr<void>> binders;
    std::vector<Bound> children;
    Expressions originals;
};
static_assert(sizeof(Expression) == 72 && sizeof(Values) == 160 && sizeof(Bound) == 136);
using Bind = Bound (*)(void *, void *, int *, duckdb::SQLStatement &);
size_t registry_offset;
}

namespace duckdb {
struct OperatorExtension {
    virtual std::string GetName() { return "fixture"; }
    virtual void Deserialize(void *) {}
    virtual ~OperatorExtension() = default;
    Bind bind;
    std::shared_ptr<int> info;
    OperatorExtension(Bind cb, std::shared_ptr<int> data) : bind(cb), info(std::move(data)) {}
    EXPORT static void Register(DBConfig &, shared_ptr<OperatorExtension>);
};
struct PrqlOperatorExtension : OperatorExtension { using OperatorExtension::OperatorExtension; };
}

namespace {
Parsed claim(void *, const std::vector<Token> &tokens) {
    Parsed result;
    if (!tokens.empty() && tokens[0].text == "emit_op") {
        result.status = 0;
        result.data = std::make_unique<Item>();
        result.consumed = tokens.size();
    }
    return result;
}
Plan defer(void *, void *client, std::unique_ptr<Item> item) {
    if (!client || !item) throw std::runtime_error("missing input");
    throw std::runtime_error("no matching operator");
}
using States = std::unordered_map<std::string, std::shared_ptr<void>>;
void retain(void *client, const std::string &sql, bool wrong_type = false) {
    auto registry = *reinterpret_cast<char **>(static_cast<char *>(client) + registry_offset);
    auto &states = *reinterpret_cast<States *>(registry + 48);
    auto state = std::make_shared<duckdb::PrqlState>();
    state->statement = std::make_unique<duckdb::SelectStatement>();
    state->statement->query = sql;
    if (wrong_type) states["prql"] = std::make_shared<duckdb::ClientContextState>();
    else states["prql"] = std::move(state);
}
Bound decline(void *client, void *, int *info, duckdb::SQLStatement &stmt) {
    if (stmt.query == "emit_op stale") retain(client, "SELECT 9");
    ++*info;
    return {};
}
Bound provide(void *client, void *binder, int *info, duckdb::SQLStatement &stmt) {
    auto &ext = dynamic_cast<duckdb::ExtensionStatement &>(stmt);
    if (!client || !binder || *info != 42 || ext.type != 23 || ext.data || ext.offset ||
        ext.length != ext.query.size() || ext.parser.parse != reinterpret_cast<void (*)()>(claim))
        throw std::runtime_error("incorrect operator inputs");
    auto sql = ext.Copy()->ToString();
    if (sql == "emit_op reject") throw std::runtime_error("operator rejected input");
    if (sql == "emit_op weak") throw std::bad_weak_ptr();
    Bound result;
    if (sql == "emit_op\n /* preserved */ 42") {
        result.plan = std::make_unique<Node>(1);
        result.plan->children.push_back(std::make_unique<Node>(29));
        result.plan->expressions.push_back(std::make_unique<Constant>(*info));
    } else if (sql == "emit_op decimal") {
        result.names = {"amount", "missing", "nested"};
        result.types = {&decimal, &decimal, &decimal_list};
        result.plan = std::make_unique<Node>(1);
        result.plan->children.push_back(std::make_unique<Node>(29));
        result.plan->expressions.push_back(fraction(false));
        result.plan->expressions.push_back(fraction(true));
        result.plan->expressions.push_back(fractions());
        return result;
    } else if (sql == "emit_op decimal_rows") {
        auto rows = std::make_unique<Values>();
        result.names = {"amount"};
        result.types = rows->inputs = {&decimal};
        for (bool null : {false, true}) rows->rows.emplace_back().push_back(fraction(null));
        result.plan = std::move(rows);
        return result;
    } else if (sql == "emit_op sorted" || sql == "emit_op bad_key" || sql == "emit_op bad_limit") {
        auto order = std::make_unique<Ordered>();
        if (sql == "emit_op bad_key") ++order->keys.front().column->column;
        auto limit = std::make_unique<Limited>();
        if (sql == "emit_op bad_limit") limit->take.kind = 2;
        limit->children.push_back(std::move(order));
        result.plan = std::move(limit);
    } else if (sql == "emit_op rows") {
        result.plan = std::make_unique<Values>(*info);
    } else if (sql == "emit_op project" || sql == "emit_op invalid") {
        result.plan = std::make_unique<Node>(1);
        result.plan->children.push_back(std::make_unique<Values>(*info));
        auto ref = std::make_unique<Column>();
        if (sql == "emit_op invalid") ++ref->table;
        result.plan->expressions.push_back(std::move(ref));
    } else if (sql == "emit_op write") result.plan = std::make_unique<Node>(100);
    else return {};
    result.types.push_back(&bigint);
    result.names.push_back("quoted\"name");
    return result;
}
Bound compile(void *client, void *binder, int *, duckdb::SQLStatement &stmt) {
    if (stmt.query == "emit_op retained") retain(client, "select sum(i) from range(5) t(i)");
    else if (stmt.query == "emit_op veto") retain(client, "select 1 as reject_before");
    else if (stmt.query == "emit_op wrong") retain(client, "SELECT 9", true);
    else if (stmt.query == "emit_op unsafe") retain(client, "drop table example");
    else if (stmt.query != "emit_op stale") return {};
    // A request to retain the borrowed binder must fail before child binding.
    std::shared_ptr<void> child(*static_cast<std::weak_ptr<void> *>(binder));
    throw std::runtime_error("borrowed binder escaped");
}
Bound standalone(void *client, void *binder, int *info, duckdb::SQLStatement &stmt) {
    auto &select = dynamic_cast<duckdb::SelectStatement &>(stmt);
    if (!client || !binder || *info != 42 || select.type != 1 || !select.node)
        throw std::runtime_error("incorrect SELECT operator inputs");
    if (select.query == "select 17") throw std::runtime_error("already bound");
    if (select.query == "select operator_veto") throw std::runtime_error("operator veto");
    Bound result;
    if (select.query == "select operator_value") result.plan = std::make_unique<Values>(*info);
    else if (select.query == "select operator_write") result.plan = std::make_unique<Node>(100);
    else return {};
    result.types.push_back(&bigint);
    result.names.push_back("id");
    return result;
}
void install(duckdb::DatabaseInstance **loader, size_t offset) {
    registry_offset = offset;
    auto &config = duckdb::DBConfig::GetConfig(**loader);
    duckdb::ParserExtension::Register(config, {reinterpret_cast<void (*)()>(claim),
        reinterpret_cast<void (*)()>(defer), nullptr, {}});
    auto info = std::make_shared<int>(41);
    using Op = duckdb::OperatorExtension;
    Op::Register(config, {std::make_shared<Op>(decline, info)});
    Op::Register(config, {std::make_shared<Op>(provide, info)});
    Op::Register(config, {std::make_shared<duckdb::PrqlOperatorExtension>(compile, info)});
}
}

extern "C" EXPORT void operator0_duckdb_cpp_init(duckdb::DatabaseInstance **loader) { install(loader, 56); }
extern "C" EXPORT void operator1_duckdb_cpp_init(duckdb::DatabaseInstance **loader) { install(loader, 80); }

extern "C" EXPORT void standalone_duckdb_cpp_init(duckdb::DatabaseInstance **loader) {
    auto &config = duckdb::DBConfig::GetConfig(**loader);
    auto info = std::make_shared<int>(41);
    using Op = duckdb::OperatorExtension;
    Op::Register(config, {std::make_shared<Op>(decline, info)});
    Op::Register(config, {std::make_shared<Op>(standalone, info)});
}

// Physical extension fixture. The optimizer inserts an actual operator
// either above the projection or on its input. Its state survives chunks.
namespace {
using Bindings = std::vector<std::pair<uint64_t, uint64_t>>;
struct TapState {
    virtual ~TapState() = default;
    virtual void finalize(void *, void *) {
        if (mode == "tap_finalize") throw std::runtime_error("tap finalized " + std::to_string(rows) + " rows");
        if (mode == "tap_many" && (rows != 3001 || chunks != 2))
            throw std::runtime_error("tap lost rows");
    }
    uint64_t rows = 0, chunks = 0;
    std::string mode;
};

struct TapOperator {
    using Method = void (*)();
    Method *methods;
    void *arena = nullptr;
    struct Link { void *next = nullptr, *input = nullptr; } *first, *last;
    uint64_t count = 1;
    uint8_t type = 80; // EXTENSION
    Types types;
    Link link;
    std::string mode;
    Method vtable[45]{};

    explicit TapOperator(const std::string &mode) : methods(vtable), first(&link), last(&link), mode(mode) {
        vtable[0] = reinterpret_cast<Method>(+[](TapOperator *) {});
        vtable[9] = reinterpret_cast<Method>(+[](TapOperator *self, void *) {
            auto state = std::make_unique<TapState>();
            state->mode = self->mode;
            return state;
        });
        vtable[10] = reinterpret_cast<Method>(+[](TapOperator *, void *) { return std::make_unique<TapState>(); });
        vtable[12] = reinterpret_cast<Method>(execute);
        vtable[13] = reinterpret_cast<Method>(flush);
        vtable[19] = reinterpret_cast<Method>(+[](TapOperator *self) { return self->mode == "op_flush"; });
        for (auto slot : {20, 27, 44})
            vtable[slot] = reinterpret_cast<Method>(+[](TapOperator *) { return false; });
        vtable[21] = reinterpret_cast<Method>(+[](TapOperator *) -> uint8_t { return 1; });
    }

    static uint8_t flush(TapOperator *, void **, Chunk &out, TapState &global, TapState &state) {
        out.count = 1;
        auto &buffer = out.columns.at(0).buffer;
        buffer->set_size(1);
        *static_cast<int64_t *>(buffer->data()) = state.rows + global.chunks;
        return global.chunks++ == 0 ? 0 : 1;
    }

    static uint8_t execute(TapOperator *self, void **context, Chunk &in, Chunk &out, TapState &, TapState &state) {
        if (!context[0] || !context[1] || in.columns.empty() || !in.count || !*in.count)
            throw std::runtime_error("tap received invalid input");
        if (self->mode == "tap_child") throw std::runtime_error("tap saw child of " + std::to_string(*in.count) + " rows");
        if (self->mode == "tap_many") {
            auto data = static_cast<int64_t *>(in.columns.front().buffer->data());
            for (uint64_t i = 0; i < *in.count; ++i) {
                if (data[i] != static_cast<int64_t>(state.rows + i + 1)) throw std::runtime_error("tap read wrong value");
            }
        }
        state.rows += *in.count;
        ++state.chunks;
        if (self->mode == "op_flush") return 0;
        if (self->mode == "op_blocked") return 3;
        if (self->mode == "op_end") return 2;
        out = in;
        if (self->mode == "op_invalid") out.columns.clear();
        if (self->mode == "op_drop") out.count = 0;
        if (self->mode == "op_first") out.count = 1;
        if (self->mode == "op_add" || self->mode == "op_twice") {
            auto *values = static_cast<int64_t *>(out.columns.front().buffer->data());
            for (size_t i = 0; i < *in.count; ++i) ++values[i];
            if (self->mode == "op_twice" && state.chunks % 2) return 1;
        }
        if (self->mode == "op_double") {
            auto *values = static_cast<int64_t *>(out.columns.front().buffer->data());
            for (size_t i = 0; i < *in.count; ++i) values[i] *= 2;
        }
        if (self->mode == "tap_drop") out.count = 0;
        if (self->mode == "tap_change") ++*static_cast<int64_t *>(out.columns.front().buffer->data());
        return 0;
    }
};

struct LogicalTap : Node {
    TapOperator op;
    LogicalTap(std::unique_ptr<Node> input, const std::string &mode) : Node(255), op(mode) {
        types = input->types;
        children.push_back(std::move(input));
    }
    virtual void sql() {}
    virtual Bindings bindings() {
        auto *p = children.at(0).get();
        auto fn = reinterpret_cast<Bindings (*)(void *)>((*reinterpret_cast<void ***>(p))[3]);
        return fn(p);
    }
    virtual void root_index() {}
    virtual void name() {}
    virtual void parameters() {}
    virtual void render() {}
    virtual void verify() {}
    virtual void estimate() {}
    virtual void serialize() {}
    virtual void copy() {}
    virtual void optimize() {}
    virtual void serializable() {}
    virtual void projection_map() {}
    virtual void indexes() {}
    virtual void resolve() {}
    virtual void *create(void *client, void *generator) {
        auto *p = children.at(0).get();
        auto fn = reinterpret_cast<void *(*)(void *, void *, void *)>((*reinterpret_cast<void ***>(p))[17]);
        op.link.input = fn(p, client, generator);
        op.types = types;
        auto *plan = *reinterpret_cast<char **>(static_cast<char *>(generator) + 416);
        reinterpret_cast<std::vector<void *> *>(plan + 72)->push_back(&op);
        return &op;
    }
    virtual const std::string *identity() const noexcept {
        static const std::string observer = "duckdb_query_flow.tap";
        if (op.mode == "tap_opaque") return nullptr;
        return op.mode.find("tap_") == 0 ? &observer : &op.mode;
    }
};

void tap(void *, std::unique_ptr<Node> &plan) {
    if (plan->kind != 1 || plan->expressions.empty()) return;
    auto name = plan->expressions.front()->alias;
    if (name.find("tap_") != 0 && name.find("op_") != 0) return;
    if (name == "op_chain") {
        plan = std::make_unique<LogicalTap>(std::move(plan), "op_add");
        plan = std::make_unique<LogicalTap>(std::move(plan), "op_double");
        return;
    }
    if (name == "op_input") {
        auto &input = plan->children.at(0);
        input = std::make_unique<LogicalTap>(std::move(input), "op_add");
        return;
    }
    if (name == "tap_many") {
        auto *scan = plan->children.at(0).get();
        if (scan->kind != 25) throw std::runtime_error("expected a logical range scan");
        auto &owner = *reinterpret_cast<std::shared_ptr<const void> *>(reinterpret_cast<char *>(scan) + 584);
        if (!owner || *reinterpret_cast<const std::string *>(static_cast<const char *>(owner.get()) + 8) != "range")
            throw std::runtime_error("missing bound range definition");
    }
    auto &slot = name == "tap_child" ? plan->children.at(0) : plan;
    slot = std::make_unique<LogicalTap>(std::move(slot), name);
}
}

namespace duckdb {
struct OptimizerExtension {
    void (*after)(void *, std::unique_ptr<Node> &) = tap;
    void (*before)() = nullptr;
    std::shared_ptr<void> state;
    EXPORT static void Register(DBConfig &, OptimizerExtension);
};
}

extern "C" EXPORT void physical_duckdb_cpp_init(duckdb::DatabaseInstance **loader) {
    duckdb::OptimizerExtension::Register(duckdb::DBConfig::GetConfig(**loader), {});
}
