#include "planning.hpp"
#include "catalog.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "syntax.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include <charconv>
#include <string_view>

namespace ibcpp {
namespace {
using Owned = std::unique_ptr<void, Destroy>;
using Shared = std::shared_ptr<void>;
using Types = std::vector<LogicalType>;
using Text = std::string;
using View = std::string_view;
using Binding = std::pair<uint64_t, uint64_t>;
constexpr uint8_t projection = 1, expression_get = 28, dummy_scan = 29;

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
    uint64_t table;

    Operator(uint8_t kind, uint64_t table) : kind(kind), table(table) {}
    virtual ~Operator() = default;
    virtual Text sql(void *, void *) { unsupported(); }
    virtual std::vector<Binding> bindings() {
        std::vector<Binding> columns;
        size_t count = kind == dummy_scan ? 1 : expressions.size();
        for (size_t i = 0; i < count; ++i) columns.emplace_back(table, i);
        return columns;
    }
    virtual uint64_t root_index() { return table; }
    virtual Text name() const { return kind == projection ? "PROJECTION" : "DUMMY_SCAN"; }
    virtual Text parameters() const { unsupported(); }
    virtual Text render(void *, void *) const {
        if (kind == dummy_scan) return name();
        Text result = name();
        for (auto &expr : expressions) {
            if (!expr) unsupported();
            using Render = Text (*)(const void *);
            result += "\n" + at<Render>(at<void *>(expr.get()), 8 * sizeof(void *))(expr.get());
        }
        if (children.size() != 1 || !children[0]) unsupported();
        return result + "\n" + at<Operator>(children[0].get()).render(nullptr, nullptr);
    }
    virtual void verify(void *) {
        if (kind == dummy_scan && (!children.empty() || !expressions.empty())) unsupported();
        if (kind != dummy_scan && (children.size() != 1 || !children[0])) unsupported();
        if (kind == projection && expressions.empty()) unsupported();
    }
    virtual uint64_t estimate(void *) { return cardinality; }
    virtual void serialize(void *) const { unsupported(); }
    virtual Owned copy(void *) const { unsupported(); }
    virtual bool require_optimizer() const { return true; }
    virtual bool serializable() const { return false; }
    virtual bool has_projection_map() const { return false; }
    virtual std::vector<uint64_t> table_indexes() const { return {table}; }
    virtual void resolve() {
        if (kind == dummy_scan) {
            if (types.empty()) types.push_back(make_type(Module{}, IB_INTEGER));
        } else {
            for (auto &expr : expressions) types.push_back(expression_type(expr.get()));
        }
    }
};
static_assert(sizeof(Operator) == 112);

struct Values : Operator {
    Types expr_types;
    std::vector<std::vector<Owned>> rows;

    Values() : Operator(expression_get, 0) {}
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

// The adapter supplies no private catalog. Column bindings on a VALUES
// scan come from the operator, including its original SQL widths.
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
    std::vector<Callback> pre_bind, bound, before, after;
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
bool wide(uint64_t tag) { return tag >= IB_HUGEINT; }

// Use native extension slots in both directions. This preserves the signed
// integer widths, floating-point bits, UUID order and packed intervals.
Value literal(Module &m, uint64_t tag, View raw) {
    if (!tag || (tag > IB_INTERVAL && (tag >> 16 != 1 || !IB_DECIMAL((tag >> 8) & 255, tag & 255)))) invalid();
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
    return make_value(m, v);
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

struct Projection {
    Bound statement;
    std::vector<uint64_t> tags, input_tags;
    Types types, input_types;
    std::vector<Text> names;
    LogicalType dummy;
    size_t row_count = 0;

    void read_values(Module &m, Operator &root, View &payload) {
        payload.remove_prefix(1);
        row_count = number(take(payload, ':'));
        size_t width = number(take(payload, '\n'));
        if (!width || width > 4096 || !row_count || row_count > 65536 / width) invalid();
        root.children.emplace_back(new Values);
        root.cardinality = row_count;
        auto &scan = at<Values>(root.children[0].get());
        scan.cardinality = row_count;
        for (size_t i = 0; i < row_count; ++i) {
            auto &expressions = scan.rows.emplace_back();
            for (size_t j = 0; j < width; ++j) {
                auto field = take(payload, '\n');
                uint64_t tag = number(take(field, ':'));
                auto value = literal(m, tag, field);
                if (i == 0) {
                    input_tags.push_back(tag);
                    input_types.push_back(value.type);
                } else if (input_tags[j] != tag) invalid();
                expressions.push_back(make_constant_expression(m, value, {}));
            }
        }
        scan.types = scan.expr_types = input_types;
    }

    Projection(Module &m, View payload) : dummy(make_type(m, IB_INTEGER)) {
        statement.plan.reset(new Operator(projection, 1));
        auto &root = at<Operator>(statement.plan.get());
        if (!payload.empty() && payload.front() == '@') read_values(m, root, payload);
        auto &parent = row_count ? at<Operator>(root.children[0].get()) : root;
        parent.children.emplace_back(new Operator(dummy_scan, 2));
        at<Operator>(parent.children[0].get()).types.push_back(dummy);
        while (!payload.empty()) {
            if (tags.size() >= 4096) invalid();
            auto row = take(payload, '\n');
            uint64_t tag = number(take(row, ':'));
            auto name = decode(take(row, ':'));
            if (!row.empty() && row.front() == 'r') {
                size_t index = number(row.substr(1));
                if (index >= input_tags.size() || input_tags[index] != tag) invalid();
                root.expressions.push_back(make_column_ref(m, input_types[index], index, name));
                types.push_back(input_types[index]);
            } else {
                auto value = literal(m, tag, row);
                root.expressions.push_back(make_constant_expression(m, value, name));
                types.push_back(value.type);
            }
            tags.push_back(tag);
            names.push_back(std::move(name));
        }
        if (tags.empty()) invalid();
        statement.names = names;
        statement.types = root.types = types;
    }

    static void write_expression(Text &out, const void *expr, const LogicalType &type, uint64_t tag,
                                 const Types &inputs) {
        if (!expr || !(expression_type(expr) == type) || at<void *>(expr, 64)) unsupported();
        if (auto *value = constant_value(expr)) {
            if (!(value->type == type)) unsupported();
            write_literal(out, tag, *value);
        } else {
            if (at<uint8_t>(expr, 8) != 228 || at<uint8_t>(expr, 9) != 28 ||
                at<uint64_t>(expr, 72) || at<uint64_t>(expr, 88)) unsupported();
            auto index = at<uint64_t>(expr, 80);
            if (index >= inputs.size() || !(inputs[index] == type)) unsupported();
            out += "r" + std::to_string(index);
        }
        out += '\n';
    }

    void write_input(Text &out, const Operator &root) const {
        if (row_count) {
            const auto &child = at<Operator>(root.children.front().get());
            if (child.kind != expression_get || child.table || child.children.size() != 1 || !child.children[0] ||
                !child.expressions.empty() || child.types != input_types || !child.estimated ||
                child.cardinality != row_count) unsupported();
            const auto &scan = at<Values>(&child);
            if (scan.expr_types != input_types || scan.rows.size() != row_count) unsupported();
            out += "@" + std::to_string(row_count) + ":" + std::to_string(input_tags.size()) + "\n";
            for (auto &row : scan.rows) {
                if (row.size() != input_tags.size()) unsupported();
                for (size_t i = 0; i < row.size(); ++i) {
                    out += std::to_string(input_tags[i]) + ":";
                    write_expression(out, row[i].get(), input_types[i], input_tags[i], {});
                }
            }
        }
        auto &parent = row_count ? at<Operator>(root.children[0].get()) : root;
        auto &child = at<Operator>(parent.children[0].get());
        if (child.kind != dummy_scan || !child.children.empty() || !child.expressions.empty() ||
            child.table != 2 || child.types.size() != 1 || !(child.types[0] == dummy) ||
            !child.estimated || child.cardinality != 1) unsupported();
    }

    // A callback can replace constants and column references or rename a
    // result. Check every operator and expression before accepting a rewrite.
    Text result() const {
        auto &s = statement;
        if (!s.plan || s.set_operation || !s.binders.empty() || !s.children.empty() || !s.originals.empty() ||
            s.types != types || s.names.size() != tags.size()) unsupported();
        auto &root = at<Operator>(s.plan.get());
        if (root.kind != projection || root.children.size() != 1 || !root.children[0] ||
            root.expressions.size() != tags.size() || root.types != types || root.table != 1 ||
            !root.estimated || root.cardinality != (row_count ? row_count : 1)) unsupported();
        Text result;
        write_input(result, root);
        for (size_t i = 0; i < tags.size(); ++i) {
            auto *expr = root.expressions[i].get();
            if (!expr) unsupported();
            auto &alias = at<Text>(expr, 16);
            if (!alias.empty() && alias != names[i] && alias != s.names[i]) unsupported();
            result += std::to_string(tags[i]) + ":";
            encode(result, s.names[i]);
            result += ':';
            write_expression(result, expr, types[i], tags[i], input_types);
        }
        return result;
    }
};
}

void capture_planner(Module &m, const PlanMethod *methods, size_t count, Shared info) {
    if (count != 2 && count != 3) invalid();
    if (count == 3 && methods[0]) planning(m).pre_bind.push_back({methods[0], info});
    if (methods[count - 1]) m.skip(m.name, "SQL value function binding callbacks are unavailable");
    if (auto post = methods[count - 2]) planning(m).bound.push_back({post, std::move(info)});
}
void capture_optimizer(Module &m, PlanMethod optimize, PlanMethod pre, Shared info) {
    if (pre) planning(m).before.push_back({pre, info});
    if (optimize) planning(m).after.push_back({optimize, std::move(info)});
}

void publish_planning(Module &m) {
    if (!m.planning_state) return;
    auto state = std::static_pointer_cast<Planning>(m.planning_state);
    if (!state->pre_bind.empty())
        m.skip(m.name, "pre-bind observers require a SELECT accepted by the package's exported parser");
    if (!state->bound.empty() || !state->before.empty() || !state->after.empty())
        m.skip(m.name, "planner and optimizer hooks require simple projections over a dummy scan or literal VALUES");
    add_hook(m, "planning", [&m, state](const Text &action, const Text &key, const Text &payload) -> std::optional<Text> {
        if (action == "pre_bind" && key == "query") {
            pre_bind(m, *state, payload);
            return {};
        }
        if (key != "projection") return {};
        bool post = action == "post_bind";
        if (!post && action != "pre_optimize" && action != "optimize") return {};
        auto &callbacks = post ? state->bound : action == "pre_optimize" ? state->before : state->after;
        if (callbacks.empty()) return {};
        Projection plan(m, payload);
        Context context(m, Context::Role::bind);
        auto binder = std::make_shared<Binder>(context.client());
        binder->global->next_table = 3; // VALUES, projection, dummy scan
        Optimizer optimizer{context.client(), binder.get()};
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
