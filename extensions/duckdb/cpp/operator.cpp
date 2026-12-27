#include "operator.hpp"
#include "aliases.hpp"
#include "catalog.hpp"
#include "constants.hpp"
#include "context.hpp"
#include "hooks.hpp"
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

Text render(const Bound &stmt) {
    auto &root = at<Node>(stmt.plan.get());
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
        inputs = &at<Values>(stmt.plan.get());
        if (inputs->types != stmt.types) unsupported();
    } else unsupported();

    Text sql = "SELECT ";
    for (size_t i = 0; i < width; ++i) {
        if (i) sql += ", ";
        sql += root.kind == projection ? expression(root.expressions[i], stmt.types[i], inputs)
                                       : "c" + std::to_string(i);
        sql += " AS " + identifier(stmt.names[i]);
    }
    if (!inputs) return sql;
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
    return sql + ")";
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
        m.skip(m.name, "operator binding handles SELECT failures returning projections or VALUES. DDL and physical operators are unsupported");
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
