#include "operator.hpp"
#include "aliases.hpp"
#include "catalog.hpp"
#include "constants.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "engine_services.hpp"
#include "logging.hpp"
#include "vectors.hpp"
#include "wire.hpp"
#include <charconv>
#include <unordered_set>
#include "planning.hpp"
#include "statements.hpp"
#include "syntax.hpp"
#include <typeinfo>

namespace ibcpp {
namespace {
using Text = std::string;
using Owned = std::unique_ptr<void, Destroy>;
using Shared = std::shared_ptr<void>;
using Types = std::vector<LogicalType>;

struct Bound {
    Owned plan;
    Types types;
    std::vector<Text> names;
    uint8_t set_operation;
    std::vector<Shared> binders;
    std::vector<Bound> children;
    std::vector<Owned> originals;
};
static_assert(sizeof(Bound) == 136);
}
}

// The package can dynamic_cast SQLStatement to ExtensionStatement. Both
// patches move parse_data into the plan callback before operator binding.
namespace duckdb {
struct ExtensionStatement : SQLStatement {
    ibcpp::ParserHook extension;
    ibcpp::Owned data;
    ExtensionStatement(const ibcpp::ParserHook &hook, const std::string &sql) : extension(hook) {
        query = sql;
        length = query.size();
    }
    std::unique_ptr<SQLStatement> Copy() const override {
        return std::make_unique<ExtensionStatement>(extension, query);
    }
};
static_assert(sizeof(SQLStatement) == 120 && sizeof(ExtensionStatement) == 168);

struct DBConfig;
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
struct OperatorExtension {
    virtual std::string GetName() = 0;
    virtual ibcpp::Owned Deserialize(void *) = 0;
    virtual ~OperatorExtension() = default;
    ibcpp::Bound (*bind)(void *, void *, void *, SQLStatement &);
    std::shared_ptr<void> info;
    __attribute__((visibility("default"))) static void Register(DBConfig &, shared_ptr<OperatorExtension>);
};
static_assert(sizeof(OperatorExtension) == 32);
void OperatorExtension::Register(DBConfig &config, shared_ptr<OperatorExtension> op) {
    auto *db = reinterpret_cast<unsigned char *>(&config) - 16;
    ibcpp::add_operator(ibcpp::connection_module(db), std::move(op.value));
}

// Only this registered client state has a retained statement at this slot.
struct PrqlOperatorExtension : OperatorExtension {};
struct ClientContextState { virtual ~ClientContextState() = default; };
struct PrqlState : ClientContextState { std::unique_ptr<SQLStatement> statement; };
}

namespace ibcpp {
namespace {
[[noreturn]] void unsupported() { throw std::runtime_error("unsupported C++ operator extension plan"); }

// All logical operators share this prefix. Only read through table_index
// after checking for a projection or expression get.
struct Node {
    void *methods;
    uint8_t kind;
    std::vector<Owned> children, expressions;
    Types types;
    uint64_t cardinality;
    bool estimated;
};
struct Values {
    Node node;
    uint64_t table;
    Types types;
    std::vector<std::vector<Owned>> rows;
};
static_assert(sizeof(Node) == 104 && sizeof(Values) == 160);
constexpr uint8_t projection = 1, expression_get = 28, dummy_scan = 29;

Text identifier(const Text &name) {
    if (name.empty() || name.find('\0') != name.npos) unsupported();
    Text out = "\"";
    for (char c : name) {
        if (c == '"') out += c;
        out += c;
    }
    return out + '"';
}

Text expression(const Owned &expr, const LogicalType &type, const Values *inputs = nullptr) {
    if (!expr || !type.info || !(expression_type(expr.get()) == type) || has_alias(type)) unsupported();
    if (auto *value = constant_value(expr.get())) {
        if (!(value->type == type)) unsupported();
        auto sql = render_literal(*value, true);
        if (sql.find('\0') != sql.npos) unsupported();
        return "CAST(" + sql + " AS " + render_literal_type(type) + ")";
    }
    if (!inputs || at<uint8_t>(expr.get(), 8) != 228 || at<uint8_t>(expr.get(), 9) != 28 ||
        at<uint64_t>(expr.get(), 72) != inputs->table || at<uint64_t>(expr.get(), 88)) unsupported();
    auto index = at<uint64_t>(expr.get(), 80);
    if (index >= inputs->types.size() || !(inputs->types[index] == type)) unsupported();
    return "c" + std::to_string(index);
}

void check_dummy(const Node &parent) {
    if (parent.children.size() != 1 || !parent.children[0]) unsupported();
    auto &child = at<Node>(parent.children[0].get());
    if (child.kind != dummy_scan || !child.children.empty() || !child.expressions.empty()) unsupported();
}

// A bound ORDER BY refers to output bindings, not labels (which may
// repeat). Only literal LIMIT/OFFSET can be carried over without a binder.
struct BoundLimit {
    uint8_t kind;
    uint64_t rows;
    double percentage;
    Owned expression;
    Text clause(const char *keyword) const {
        if (kind > 1 || rows > INT64_MAX || (!kind && rows) || percentage != -1 || expression) unsupported();
        return kind ? keyword + std::to_string(rows) : Text{};
    }
};
struct BoundOrder {
    uint8_t direction, nulls;
    Owned expr, stats;
};
static_assert(sizeof(BoundLimit) == 32 && sizeof(BoundOrder) == 24);

const Node &pass_child(const Node &parent, const Types &types) {
    if (parent.children.size() != 1 || !parent.children.front() || !parent.expressions.empty() ||
        (!parent.types.empty() && parent.types != types)) unsupported();
    return at<Node>(parent.children.front().get());
}

Text render(const Bound &stmt) {
    const auto *node = &at<Node>(stmt.plan.get());
    Text suffix;
    if (node->kind == 6) { // LOGICAL_LIMIT
        if (at<std::optional<uint64_t>>(node, 168)) unsupported(); // unpruned offset
        suffix = at<BoundLimit>(node, 104).clause(" LIMIT ") + at<BoundLimit>(node, 136).clause(" OFFSET ");
        node = &pass_child(*node, stmt.types);
    }
    if (node->kind == 7) { // LOGICAL_ORDER_BY
        const auto &keys = at<std::vector<BoundOrder>>(node, 104);
        if (keys.empty() || keys.size() > 4096 || !at<std::vector<uint64_t>>(node, 128).empty()) unsupported();
        node = &pass_child(*node, stmt.types);
        if (node->kind != projection && node->kind != expression_get) unsupported();
        Text order;
        for (auto &key : keys) {
            auto *expr = key.expr.get();
            if (!expr || at<uint8_t>(expr, 8) != 228 || at<uint8_t>(expr, 9) != 28 || at<uint64_t>(expr, 88) ||
                at<uint64_t>(expr, 72) != at<uint64_t>(node, 104) || key.direction < 2 || key.direction > 3 ||
                key.nulls < 2 || key.nulls > 3) unsupported();
            auto index = at<uint64_t>(expr, 80);
            if (index >= stmt.types.size() || !(expression_type(expr) == stmt.types[index])) unsupported();
            order += order.empty() ? " ORDER BY " : ", ";
            order += std::to_string(index + 1);
            order += key.direction == 2 ? " ASC" : " DESC";
            order += key.nulls == 2 ? " NULLS FIRST" : " NULLS LAST";
        }
        suffix.insert(0, order);
    }
    auto &root = *node;
    auto width = stmt.types.size();
    if (!width || width > 4096 || stmt.names.size() != width || stmt.set_operation ||
        !stmt.children.empty() || !stmt.binders.empty() || !stmt.originals.empty() ||
        (!root.types.empty() && root.types != stmt.types)) unsupported();
    const Values *inputs = nullptr;
    if (root.kind == projection) {
        if (root.expressions.size() != width || root.children.size() != 1 || !root.children[0]) unsupported();
        if (at<Node>(root.children[0].get()).kind == expression_get)
            inputs = &at<Values>(root.children[0].get());
        else check_dummy(root);
    } else if (root.kind == expression_get) {
        inputs = &at<Values>(node);
        if (inputs->types != stmt.types) unsupported();
    } else unsupported();

    Text sql = "SELECT ";
    for (size_t i = 0; i < width; ++i) {
        if (i) sql += ", ";
        sql += root.kind == projection ? expression(root.expressions[i], stmt.types[i], inputs)
                                       : "c" + std::to_string(i);
        sql += " AS " + identifier(stmt.names[i]);
    }
    if (!inputs) return sql + suffix;
    check_dummy(inputs->node);
    auto columns = inputs->types.size();
    if (!columns || columns > 4096 || inputs->rows.empty() || inputs->rows.size() > 65536 / columns ||
        !inputs->node.expressions.empty() || (!inputs->node.types.empty() && inputs->node.types != inputs->types))
        unsupported();
    sql += " FROM (VALUES ";
    for (auto &row : inputs->rows) {
        if (row.size() != columns) unsupported();
        if (&row != &inputs->rows.front()) sql += ", ";
        sql += "(";
        for (size_t i = 0; i < columns; ++i) {
            if (i) sql += ", ";
            sql += expression(row[i], inputs->types[i]);
        }
        sql += ")";
    }
    sql += ") AS v(";
    for (size_t i = 0; i < columns; ++i) {
        if (i) sql += ", ";
        sql += "c" + std::to_string(i);
    }
    return sql + ")" + suffix;
}

Shared prql_state(const Module &m, void *client) {
    auto *registry = at<void *>(client, m.version == "v2.0.0" ? 56 : 80);
    if (!registry) return {};
    std::lock_guard<std::mutex> lock(at<std::mutex>(registry));
    auto &states = at<std::unordered_map<Text, Shared>>(registry, 48);
    auto found = states.find("prql");
    return found == states.end() ? Shared{} : found->second;
}

// PRQL publishes the compiled statement before it requests a child
// binder. The worker lends a non-owning binder, so shared_from_this fails
// before a private binder can use its own catalog. Only consume a new,
// typed SELECT from this invocation. Iceblood parses and binds it normally.
Text compiled_query(const Shared &state, const Shared &previous) {
    if (!state || state == previous) unsupported();
    auto *p = dynamic_cast<duckdb::PrqlState *>(static_cast<duckdb::ClientContextState *>(state.get()));
    if (!p || !p->statement || p->statement->kind != 1 ||
        typeid(*p->statement) != typeid(duckdb::SelectStatement)) unsupported();
    auto &sql = p->statement->query;
    if (sql.empty() || sql.find('\0') != sql.npos) unsupported();
    return sql;
}

std::optional<Text> bind_statement(Module &m, void *client, duckdb::SQLStatement &statement) {
    auto binder = make_operator_binder(client);
    for (auto &op : m.operators) {
        auto &entry = at<duckdb::OperatorExtension>(op.get());
        bool prql = typeid(entry) == typeid(duckdb::PrqlOperatorExtension);
        auto previous = prql ? prql_state(m, client) : Shared{};
        try {
            auto bound = entry.bind(client, binder.get(), entry.info.get(), statement);
            check_operator_binder(binder.get());
            if (bound.plan) return render(bound);
        } catch (const std::bad_weak_ptr &) {
            if (!prql) throw;
            check_operator_binder(binder.get());
            return compiled_query(prql_state(m, client), previous);
        }
    }
    return {};
}
}

void capture_operators(Module &m, const std::vector<Shared> &operators) {
    for (auto &op : operators) {
        if (!op || !at<duckdb::OperatorExtension>(op.get()).bind) {
            m.skip(m.name, "operator extension has no bind callback");
            continue;
        }
        m.operators.push_back(op);
    }
    if (m.operators.empty()) return;
    if (!m.syntax_state)
        m.skip(m.name, "operator binding handles failed SELECTs with projections, VALUES, ORDER BY and LIMIT. DDL and physical source plans are unsupported");
    add_hook(m, "operator", [&m](const Text &action, const Text &key, const Text &sql) -> std::optional<Text> {
        if (action != "bind" || key != "query") return {};
        Context context(m, Context::Role::bind);
        auto stmt = parse_statement(m, context.client(), sql);
        // Use a real AST from this worker. In particular an operator may
        // inspect or copy the query node after checking the statement kind.
        if (!stmt || at<uint8_t>(stmt.get(), 8) != 1) return {};
        return bind_statement(m, context.client(), at<duckdb::SQLStatement>(stmt.get()));
    });
}

std::optional<Text> bind_operator(Module &m, void *client, const ParserHook &hook, const Text &sql) {
    if (m.operators.empty()) return {};
    duckdb::ExtensionStatement statement(hook, sql);
    return bind_statement(m, client, statement);
}
}

// A package can put a unary extension operator on a logical edge. Keep
// CreatePlan, the physical operator and its local/global states together
// in the worker. No pointers cross the wire, only edge paths and values.
namespace ibcpp {
namespace {
[[noreturn]] void invalid_physical() {
    throw std::runtime_error("unsupported C++ physical operator: expected a synchronous schema-preserving unary operator");
}

template<class F> F dispatch(void *object, size_t slot) {
    return at<F>(at<void *>(object), slot * sizeof(void *));
}

struct ArenaBlock {
    Allocator *heap;
    uint8_t *data;
    uint64_t bytes, used, size;
    ArenaBlock *next, *previous;
};
struct Arena {
    Allocator *heap = allocator();
    uint64_t capacity = 2048;
    ArenaBlock *head = nullptr, *tail = nullptr;
    Allocator wrapper = *heap;
    uint64_t bytes = 0;
    ~Arena() {
        while (head) {
            auto *block = head;
            head = block->next;
            block->heap->free(block->heap->private_data, block->data, block->bytes);
            ::operator delete(block);
        }
    }
};
static_assert(sizeof(Arena) == 72 && sizeof(ArenaBlock) == 56);

struct PhysicalPlan {
    Arena arena;
    std::vector<void *> operators;
    void *root = nullptr;

    // Arena storage remains alive through every non-deleting destructor.
    ~PhysicalPlan() {
        for (auto *op : operators) dispatch<void (*)(void *)>(op, 0)(op);
    }
};
struct ReferenceHash {
    size_t operator()(void *p) const { return std::hash<void *>{}(p); }
};
struct Generator {
    // No catalog dependencies, recursive or materialized CTEs are
    // generated here. The only child is an already planned host edge.
    std::unordered_map<uint64_t, void *> empty[7];
    uint64_t delim = 0, depth = 0;
    void *client;
    PhysicalPlan *plan;
    std::unordered_set<void *, ReferenceHash> non_repeatable;
    Generator(void *client, PhysicalPlan &plan) : client(client), plan(&plan) {}
};
static_assert(sizeof(Generator) == 480 && sizeof(PhysicalPlan) == 104);

struct InputEdge {
    virtual ~InputEdge() = default;
    virtual Text name() const { return "ICEBLOOD_INPUT"; }
    Arena *arena;
    void *head = nullptr, *tail = nullptr;
    uint64_t children = 0;
    uint8_t kind = 25; // CHUNK_SCAN
    Types types;
    uint64_t estimate;
    void *sink = nullptr, *op = nullptr;
    std::mutex lock;
    explicit InputEdge(const Node &node)
        : arena(nullptr), types(node.types), estimate(node.cardinality) {}
};
static_assert(sizeof(InputEdge) == 144);

// A package carrying its own PhysicalPlanGenerator dispatches its
// child through LogicalExtensionOperator::CreatePlan. Return the input
// metadata and feed the corresponding batches from the host at Execute.
struct LogicalInput {
    uint8_t kind = 255;
    std::vector<Owned> children, expressions;
    Types types;
    uint64_t cardinality;
    bool estimated;
    InputEdge &edge;
    using Bindings = std::vector<std::pair<uint64_t, uint64_t>>;
    Bindings columns;
    LogicalInput(InputEdge &edge, const Node &child, Bindings columns)
        : types(child.types), cardinality(child.cardinality), estimated(child.estimated),
          edge(edge), columns(std::move(columns)) {}
    virtual ~LogicalInput() = default;
    virtual Text sql(void *, void *) { invalid_physical(); }
    virtual Bindings bindings() { return columns; }
    virtual uint64_t root_index() { invalid_physical(); }
    virtual Text name() const { return edge.name(); }
    virtual void params() const { invalid_physical(); }
    virtual Text render(void *, void *) const { return name(); }
    virtual void verify(void *) {}
    virtual uint64_t estimate(void *) { return cardinality; }
    virtual void serialize(void *) const { invalid_physical(); }
    virtual Owned copy(void *) const { invalid_physical(); }
    virtual bool require_optimizer() const { return false; }
    virtual bool serializable() const { return false; }
    virtual bool has_projection_map() const { return false; }
    virtual std::vector<uint64_t> tables() const { return {}; }
    virtual void resolve() { types = edge.types; }
    virtual void *create(void *, Generator &) { return &edge; }
};

struct Execution {
    struct Thread {
        alignas(8) uint8_t profiler[104]{};
        Shared logger;
    };
    void *client;
    Thread *thread;
    void *pipeline = nullptr;
};

struct Unary {
    Owned logical;
    InputEdge input;
    PhysicalPlan plan;
    void *op = nullptr;
    Owned global, local;
    bool observer, flush, done = false;
    std::vector<uint64_t> tags;
    std::unique_ptr<Chunk> pending;

    Unary(Owned wrapper, void *client, Node &child, LogicalInput::Bindings bindings, bool observer)
        : logical(std::move(wrapper)), input(child), observer(observer) {
        Module schema;
        if (input.types.size() > 4096) invalid_physical();
        for (auto &type : input.types) {
            auto tag = read_type(schema, &type);
            if (!tag || (tag > IB_INTERVAL && tag != IB_TIMESTAMP_S && tag != IB_TIMESTAMP_MS &&
                         (tag >> 16) != 1) || !(make_type(schema, tag) == type)) invalid_physical();
            tags.push_back(tag);
        }
        input.arena = &plan.arena;
        auto &op_node = at<Node>(logical.get());
        auto *source = new LogicalInput(input, child, std::move(bindings));
        op_node.children.front().reset(source);
        Generator gen(client, plan);
        using Create = void *(*)(void *, void *, Generator &);
        op = dispatch<Create>(logical.get(), 17)(logical.get(), client, gen);
        if (!op || plan.operators.size() != 1 || plan.operators.front() != op ||
            op_node.children.size() != 1 || op_node.children.front().get() != source || at<Types>(op, 48) != input.types ||
            at<uint64_t>(op, 32) != 1 || !at<void *>(op, 16) || at<void *>(at<void *>(op, 16), 8) != &input)
            invalid_physical();
        // No Pipeline/Event scheduler, sources, sinks or order changes.
        flush = dispatch<bool (*)(void *)>(op, 19)(op);
        if (observer && flush) invalid_physical();
        for (auto slot : {20, 27, 44})
            if (dispatch<bool (*)(void *)>(op, slot)(op)) invalid_physical();
        if (dispatch<uint8_t (*)(void *)>(op, 21)(op) != 1) invalid_physical();
    }

    void open(Execution &exec) {
        if (local || done) invalid_physical();
        global = dispatch<Owned (*)(void *, void *)>(op, 10)(op, exec.client);
        local = dispatch<Owned (*)(void *, Execution &)>(op, 9)(op, exec);
        if (!global || !local) invalid_physical();
    }

    void finish(Execution &exec) {
        if (!local || done) invalid_physical();
        dispatch<void (*)(void *, void *, Execution &)>(local.get(), 2)(local.get(), op, exec);
        done = true;
        local.reset();
        global.reset();
    }

    Text step(Module &, Execution &, std::string_view);
    Text output(Chunk &, const char *status) const;
};

uint64_t integer(std::string_view token) {
    uint64_t value;
    auto parsed = std::from_chars(token.data(), token.data() + token.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size()) invalid_physical();
    return value;
}

// Serialize validated native lanes in the same column-major order as
// the host. Preserve the raw interval, hugeint and floating-point bits.
Text Unary::output(Chunk &out, const char *status) const {
    auto n = out.size();
    if (n > 2048 || n * tags.size() > 65536) invalid_physical();
    Text result = Text(status) + "\n" + std::to_string(n);
    std::vector<ib_field> fields;
    for (auto tag : tags) fields.push_back({nullptr, tag});
    ipc::Storage storage;
    struct Call : ib_call {
        ~Call() { if (release) release(owner); }
    } call{};
    call.count = n;
    // Validate the schema even if the callback emitted no rows.
    if (!tags.empty()) call.out = storage.allocate(fields.data(), fields.size(), n ? n : 1);
    out.copy(call, n);
    for (size_t i = 0; i < tags.size() && n; ++i) {
        auto &column = call.out[i];
        for (size_t j = 0; j < n; ++j) {
            result += '\n';
            if (!column.valid[j]) {
                result += 'n';
            } else if (tags[i] == IB_VARCHAR || tags[i] == IB_BLOB || tags[i] == IB_UUID) {
                const auto &value = static_cast<ib_string *>(column.data)[j];
                if (value.size > (8u << 20)) invalid_physical();
                result += 'x';
                constexpr char hex[] = "0123456789abcdef";
                for (size_t k = 0; k < value.size; ++k) {
                    auto byte = static_cast<uint8_t>(value.data[k]);
                    result += hex[byte >> 4];
                    result += hex[byte & 15];
                }
            } else {
                auto width = ipc::width(tags[i]);
                if (width != 8 && width != 16) invalid_physical();
                int64_t words[2];
                std::memcpy(words, static_cast<char *>(column.data) + j * width, width);
                result += std::to_string(words[0]);
                if (width == 16) result += "/" + std::to_string(words[1]);
            }
            if (result.size() > (32u << 20)) invalid_physical();
        }
    }
    return result;
}

Text Unary::step(Module &m, Execution &exec, std::string_view data) {
    if (!local || done) invalid_physical();
    Chunk out(m, tags, 0, &input.types);
    if (data.empty()) {
        if (pending) invalid_physical();
        if (flush) {
            using Final = uint8_t (*)(void *, Execution &, void *, void *, void *);
            auto result = dispatch<Final>(op, 13)(op, exec, out.chunk(), global.get(), local.get());
            if (!result) return output(out, "more");
            if (result != 1) invalid_physical();
        }
        auto reply = observer ? Text("ok") : output(out, "end");
        finish(exec);
        return reply;
    }
    auto field = [&] {
        auto newline = data.find('\n');
        if (newline == data.npos) invalid_physical();
        auto token = data.substr(0, newline);
        data.remove_prefix(newline + 1);
        return token;
    };
    if (pending) {
        if (data != "more") invalid_physical();
    } else {
        auto rows = integer(field());
        if (!rows || rows > 2048 || rows * tags.size() > 65536) invalid_physical();
        pending = std::make_unique<Chunk>(m, tags, rows, &input.types);
        auto original = data;
        for (size_t i = 0; i < tags.size(); ++i) {
            if (integer(field()) != tags[i]) invalid_physical();
            for (size_t j = 0; j < rows; ++j)
                set_vector_value(pending->vector(i), j, physical_literal(m, tags[i], field()));
        }
        if (!data.empty()) invalid_physical();
        data = original;
    }
    auto rows = pending->size();
    using Execute = uint8_t (*)(void *, Execution &, void *, void *, void *, void *);
    auto status = dispatch<Execute>(op, 12)(op, exec, pending->chunk(), out.chunk(), global.get(), local.get());
    if (!observer) {
        if (status > 2 || (status == 2 && out.size())) invalid_physical();
        auto reply = output(out, status == 1 ? "more" : status == 2 ? "end" : "next");
        if (status != 1) pending.reset();
        if (status == 2) finish(exec);
        return reply;
    }
    if (status || out.size() != rows)
        throw std::runtime_error("C++ tap changed cardinality or requested another batch");
    // Compare against the wire copy even if the tap modified its input in place.
    for (size_t i = 0; i < tags.size(); ++i) {
        auto tag = integer(field());
        for (size_t j = 0; j < rows; ++j) {
            auto value = chunk_value(out.chunk(), i, j);
            if (!(value.type == input.types[i]) || !same_literal(value, physical_literal(m, tag, field())))
                throw std::runtime_error("C++ tap changed a column value");
        }
    }
    pending.reset();
    return "ok";
}

struct OperatorQuery {
    Shared client;
    // QueryBegin reads the same active statement prefix used by renderers.
    struct Active {
        Text sql;
        Shared prepared;
        void *executor = nullptr, *progress = nullptr;
        bool collected = false;
        Shared format;
        uint8_t lifetime = 0;
        bool started = true;
        void *handle = nullptr;
        bool submitting = false, outside = false;
        void *result = nullptr;
        std::vector<void *> statements;
        uint64_t next = 0;
    } active;
    void *&slot;
    Shared scope;
    OperatorQuery(Module &m, void *p, Text sql)
        : client(at<std::weak_ptr<void>>(p).lock()), slot(at<void *>(p, m.version == "v2.0.0" ? 760 : 784)) {
        if (!client || slot) invalid_physical();
        active.sql = std::move(sql);
        slot = &active;
        try {
            scope = begin_callback_query(m, p);
        } catch (...) {
            slot = nullptr;
            throw;
        }
    }
    ~OperatorQuery() {
        scope.reset();
        slot = nullptr;
    }
};

struct OperatorRun {
    Shared client;
    std::shared_ptr<OperatorQuery> query;
    Execution::Thread thread;
    Execution exec;
    std::vector<std::pair<Text, std::unique_ptr<Unary>>> stages;
    bool started = false;
    explicit OperatorRun(void *p) : client(at<std::weak_ptr<void>>(p).lock()), exec{p, &thread} {}
    ~OperatorRun() {
        if (query && query->scope) fail_callback_query(query->scope, "extension operator execution abandoned");
    }

    void collect(Owned &ptr, const Text &path) {
        if (!ptr || path.size() > 129) invalid_physical();
        // Unwrap inside out so every stage receives the same validated
        // host bindings. Opaque operators cannot be traversed this way.
        std::vector<std::pair<Owned, bool>> chain;
        while (at<Node>(ptr.get()).kind == 255) {
            auto &node = at<Node>(ptr.get());
            if (node.children.size() != 1 || !node.children[0] || !node.expressions.empty() ||
                chain.size() >= 128 || stages.size() + chain.size() >= 4096) invalid_physical();
            // This explicit opt-in permits standard traversal and binding
            // checks. An opaque logical operator may own a separate tree.
            auto *id = dispatch<const Text *(*)(void *)>(ptr.get(), 18)(ptr.get());
            if (!id || id->empty()) invalid_physical();
            // The query-flow observer promises exact passthrough. The
            // general verification identifier promises only bindings/types.
            chain.emplace_back(std::move(ptr), *id == "duckdb_query_flow.tap");
            ptr = std::move(node.children.front());
        }
        auto &child = at<Node>(ptr.get());
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            auto &wrapper = it->first;
            auto &node = at<Node>(wrapper.get());
            node.children.front() = std::move(ptr);
            if (node.types.empty()) dispatch<void (*)(void *)>(wrapper.get(), 16)(wrapper.get());
            using Get = LogicalInput::Bindings (*)(void *);
            auto bindings = dispatch<Get>(&child, 3)(&child);
            if (node.types != child.types || bindings.size() != child.types.size() ||
                dispatch<Get>(wrapper.get(), 3)(wrapper.get()) != bindings) invalid_physical();
            ptr = std::move(node.children.front());
            stages.emplace_back(path, std::make_unique<Unary>(std::move(wrapper), exec.client, child,
                                                             std::move(bindings), it->second));
        }
        auto &children = at<Node>(ptr.get()).children;
        for (size_t i = 0; i < children.size(); ++i) collect(children[i], path + std::to_string(i));
    }
};

struct PhysicalService {
    Text sql, action;
    uint64_t generation = 0;
    std::weak_ptr<OperatorQuery> planning;
    std::unique_ptr<OperatorRun> active;
};

PhysicalService &physical(Module &m) {
    if (!m.physical_state) m.physical_state = std::make_shared<PhysicalService>();
    return at<PhysicalService>(m.physical_state.get());
}
}

void remember_operator_query(Module &m, const Text &sql) {
    auto &state = physical(m);
    // A prepared plan may have been abandoned without executing. Keep
    // at most one pending physical pipeline per worker.
    state.active.reset();
    state.sql = sql;
}

Shared operator_query_scope(Module &m, void *client, const Text &action) {
    auto &state = physical(m);
    state.action = action;
    state.planning.reset();
    if (action != "optimize" || !m.files || state.sql.empty()) return {};
    Value mode;
    if (lookup_setting(m, "query_flow_mode", mode, client) == 3 || mode.is_null ||
        mode.type.id() != 25 || mode.bytes() == "off") return {};
    // A profile renderer already owns the active query and its events.
    if (at<void *>(client, m.version == "v2.0.0" ? 760 : 784)) return {};
    auto owner = std::make_shared<OperatorQuery>(m, client, state.sql);
    state.planning = owner;
    return owner;
}

void reject_nested_operator(void *p) {
    if (p && at<Node>(p).kind == 255) invalid_physical();
}

const Owned &physical_root(Module &m, void *client, Text &result, Owned &plan, const void *expected) {
    auto &state = physical(m);
    auto run = std::make_unique<OperatorRun>(client);
    run->collect(plan, "r");
    if (run->stages.empty()) return plan;
    if (state.action != "optimize" || !run->client || plan.get() != expected) invalid_physical();
    run->query = state.planning.lock();
    run->thread.logger = make_logger(m, true, run->client);
    state.active = std::move(run);
    Text header = "^" + std::to_string(++state.generation);
    for (auto &item : state.active->stages) header += (item.second->observer ? ":" : ":+") + item.first;
    result.insert(0, header + "\n");
    return plan;
}

std::optional<Text> run_physical(Module &m, const Text &key, const Text &payload) {
    auto &state = physical(m);
    auto colon = key.find(':');
    if (!state.active || colon == key.npos || integer(std::string_view(key).substr(0, colon)) != state.generation)
        throw std::runtime_error("expired C++ physical operator plan");
    auto &run = *state.active;
    auto cmd = key.substr(colon + 1);
    try {
        if (cmd == "abort") {
            state.active.reset();
        } else if (cmd == "begin") {
            if (run.started) invalid_physical();
            run.started = true;
            for (auto &entry : run.stages) entry.second->open(run.exec);
        } else if (cmd == "finish") {
            if (!run.started) invalid_physical();
            for (auto &entry : run.stages) if (!entry.second->done) invalid_physical();
            run.stages.clear();
            if (run.query) {
                end_callback_query(run.query->scope, nullptr);
                run.query->scope.reset();
            }
            state.active.reset();
        } else {
            auto index = integer(cmd);
            if (!run.started || index >= run.stages.size()) invalid_physical();
            return run.stages[index].second->step(m, run.exec, payload);
        }
        return "ok";
    } catch (...) {
        state.active.reset();
        throw;
    }
}
}
