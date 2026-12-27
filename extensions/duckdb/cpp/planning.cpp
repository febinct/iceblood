#include "planning.hpp"
#include "catalog.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "expression_node.hpp"
#include "scalar.hpp"
#include "table_callbacks.hpp"
#include "syntax.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include <charconv>
#include <functional>
#include <map>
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
constexpr uint8_t projection = 1, filter = 2, logical_get = 25, expression_get = 28, dummy_scan = 29;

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
    virtual uint64_t root_index() = 0;
    virtual Text name() const = 0;
    virtual Text parameters() const { unsupported(); }
    virtual Text render(void *, void *) const {
        if (kind == dummy_scan || kind == logical_get) return name();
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
        if (kind == dummy_scan || kind == logical_get) {
            if (!children.empty() || !expressions.empty()) unsupported();
        } else if (children.size() != 1 || !children[0]) unsupported();
        if (kind == projection && expressions.empty()) unsupported();
    }
    virtual uint64_t estimate(void *) { return cardinality; }
    virtual void serialize(void *) const { unsupported(); }
    virtual Owned copy(void *) const { unsupported(); }
    virtual bool require_optimizer() const { return true; }
    virtual bool serializable() const { return false; }
    virtual bool has_projection_map() const { return false; }
    virtual std::vector<uint64_t> table_indexes() const = 0;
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

struct Filter : Operator {
    std::vector<uint64_t> projection_map;
    explicit Filter(Owned input) : Operator(filter) {
        auto &child = at<Operator>(input.get());
        cardinality = child.cardinality;
        estimated = child.estimated;
        types = child.types;
        children.push_back(std::move(input));
    }
    Operator &input() {
        if (children.size() != 1 || !children[0] || !projection_map.empty()) unsupported();
        return at<Operator>(children[0].get());
    }
    std::vector<Binding> bindings() override { return input().bindings(); }
    uint64_t root_index() override { return input().root_index(); }
    Text name() const override { return "FILTER"; }
    bool has_projection_map() const override { return !projection_map.empty(); }
    std::vector<uint64_t> table_indexes() const override { return {}; }
    void resolve() override { types = input().types; }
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
    void check(const Text &fn, const Types &schema, const std::vector<Text> &labels) const {
        // Check every pushdown field before retaining the original scan.
        if (table || !children.empty() || !expressions.empty() || types != schema || returned != schema ||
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
bool wide(uint64_t tag) { return tag >= IB_HUGEINT; }

// Use native extension slots in both directions. This preserves the signed
// integer widths, floating-point bits, UUID order and packed intervals.
LogicalType plan_type(Module &m, uint64_t tag) {
    if (!tag || (tag > IB_INTERVAL && (tag >> 16 != 1 || !IB_DECIMAL((tag >> 8) & 255, tag & 255)))) invalid();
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
// type on the expression itself. Conjunctions own just the child vector.
constexpr uint8_t comparison_types[] = {25, 26, 27, 28, 29, 30, 37, 40};
constexpr const char *comparison_names[] = {"=", "!=", "<", ">", "<=", ">=", "IS DISTINCT FROM", "IS NOT DISTINCT FROM"};
constexpr const char *math_names[] = {"+", "-", "*"};
using expression_node::Node;
using expression_node::CurrentNode;
using expression_node::Copyable;
struct Conjunction {
    std::vector<Owned> children;
};
struct BinaryFunction {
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

    BinaryFunction(const Text &op, const LogicalType &operand, const LogicalType &type, bool distinct)
        : arguments{operand, operand}, result(type) {
        flags[1] = distinct;
        signature.path = {"system", "main", op};
        signature.args = arguments;
        signature.positional = 2;
        signature.result = type;
    }
    void check(const Text &op, const LogicalType &operand, const LogicalType &type, bool distinct) const {
        for (size_t i = 0; i < sizeof(flags); ++i) if (flags[i] != (i == 1 && distinct)) unsupported();
        for (auto callback : callbacks) if (callback) unsupported();
        if (bind || definition || !is_operator || execute || info || !properties.empty() ||
            signature.path != std::vector<Text>{"system", "main", op} || !signature.extra.empty() ||
            !signature.empty.empty() || signature.positional != 2 || !signature.named.empty() ||
            signature.args != arguments || !(signature.result == type) || !(result == type) ||
            arguments.size() != 2 || !(arguments[0] == operand) || !(arguments[1] == operand)) unsupported();
    }
};
static_assert(sizeof(BinaryFunction) == 440);

template<class Base, class Data> struct Binary final : Copyable<Base> {
    Data data;
    Binary(uint8_t op, LogicalType type, Data args)
        : Copyable<Base>(op, std::is_same_v<Data, Conjunction> ? 30 : 33, type), data(std::move(args)) {}
    Text render() const override {
        Text op;
        if constexpr (std::is_same_v<Data, Conjunction>) op = this->type == 50 ? "AND" : "OR";
        else op = data.signature.path.back();
        if (data.children.size() != 2 || !data.children[0] || !data.children[1]) unsupported();
        return "(" + at<Node>(data.children[0].get()).render() + " " + op + " " +
               at<Node>(data.children[1].get()).render() + ")";
    }
    uint64_t hash() const override {
        // Hash child expressions with the same semantics as their Equals
        // implementations, including equal floating-point zeros.
        uint64_t h = (uint64_t(this->type) << 8) | this->result.id();
        if constexpr (std::is_same_v<Data, BinaryFunction>) {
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
        if constexpr (std::is_same_v<Data, BinaryFunction>) {
            if (data.signature.path != rhs.signature.path || data.signature.args != rhs.signature.args) return false;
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
    bool scalar() const override {
        for (auto &child : data.children) if (!child || !at<Node>(child.get()).scalar()) return false;
        return true;
    }
    bool propagates_nulls() const override {
        if (this->kind == 30 || this->type == 37 || this->type == 40) return false;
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
            if constexpr (std::is_same_v<Data, Conjunction>) return {};
            else return BinaryFunction(data.signature.path.back(), data.arguments.at(0), this->result, data.flags[1]);
        }();
        for (auto &child : data.children) {
            if (!child) unsupported();
            copied.children.emplace_back(at<Copyable<Base>>(child.get()).copy().release());
        }
        auto result = std::make_unique<Binary>(this->type, this->result, std::move(copied));
        result->alias = this->alias;
        return result;
    }
};
static_assert(sizeof(Binary<Node, Conjunction>) == 96 && sizeof(Binary<CurrentNode, BinaryFunction>) == 512);

template<class Data> Owned binary(const Module &m, uint8_t op, LogicalType type, Data args, const Text &name) {
    Owned expr;
    if (m.version == "v2.0.0") expr.reset(new Binary<Node, Data>(op, type, std::move(args)));
    else expr.reset(new Binary<CurrentNode, Data>(op, type, std::move(args)));
    at<Node>(expr.get()).alias = name;
    return expr;
}

struct Projection {
    Bound statement;
    std::vector<uint64_t> tags, input_tags;
    Types types, input_types;
    std::vector<Text> names, input_names;
    Text function;
    LogicalType dummy, boolean;
    size_t row_count = 0, predicates = 0;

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

    void read_scan(Module &m, Operator &root, View &payload) {
        payload.remove_prefix(1);
        size_t width = number(take(payload, ':'));
        function = decode(take(payload, '\n'));
        if (!width || width > 4096 || function.empty()) invalid();
        for (size_t i = 0; i < width; ++i) {
            auto line = take(payload, '\n');
            uint64_t tag = number(take(line, ':'));
            input_names.emplace_back(decode(line));
            input_tags.push_back(tag);
            input_types.push_back(plan_type(m, tag));
        }
        root.children.emplace_back(new Scan(function, input_types, input_names));
        root.estimated = false;
        root.cardinality = 0;
    }

    Owned read_expression(Module &m, View &row, uint64_t tag, const Text &name, unsigned depth) const {
        if (depth > 64) invalid();
        auto type = plan_type(m, tag);
        auto token = take(row, ',');
        auto op = token.empty() ? '\0' : token.front();
        if (op == 'r') {
            size_t index = number(token.substr(1));
            if (index >= input_tags.size() || input_tags[index] != tag) invalid();
            return make_column_ref(m, input_types[index], index, name);
        }
        if (token == "a" || token == "o") {
            if (tag != IB_BOOL) invalid();
            Conjunction args;
            for (int i = 0; i < 2; ++i) args.children.push_back(read_expression(m, row, tag, {}, depth + 1));
            return binary(m, op == 'a' ? 50 : 51, type, std::move(args), name);
        }
        if (op == 'c' || op == 'm') {
            size_t i = number(token.substr(1));
            bool cmp = op == 'c';
            if (cmp ? (tag != IB_BOOL || i >= std::size(comparison_types)) : i >= std::size(math_names)) invalid();
            uint64_t child_tag = cmp ? number(take(row, ',')) : tag;
            auto operand = plan_type(m, child_tag);
            BinaryFunction args(cmp ? comparison_names[i] : math_names[i], operand, type, cmp && i >= 6);
            for (int k = 0; k < 2; ++k) args.children.push_back(read_expression(m, row, child_tag, {}, depth + 1));
            return binary(m, cmp ? comparison_types[i] : 141, type, std::move(args), name);
        }
        return make_constant_expression(m, literal(m, tag, token), name);
    }

    Owned read_slot(Module &m, View slot, uint64_t tag, const Text &name) const {
        Text terminated(slot);
        terminated += ',';
        View row = terminated;
        auto expression = read_expression(m, row, tag, name, 0);
        if (!row.empty()) invalid();
        return expression;
    }

    Projection(Module &m, View payload) : dummy(make_type(m, IB_INTEGER)), boolean(make_type(m, IB_BOOL)) {
        statement.plan.reset(new Indexed(projection, 1));
        auto &root = at<Indexed>(statement.plan.get());
        if (!payload.empty() && payload.front() == '#') read_scan(m, root, payload);
        else {
            if (!payload.empty() && payload.front() == '@') read_values(m, root, payload);
            auto &parent = row_count ? at<Operator>(root.children[0].get()) : root;
            parent.children.emplace_back(new Indexed(dummy_scan, 2));
            at<Operator>(parent.children[0].get()).types.push_back(dummy);
        }
        if (!payload.empty() && payload.front() == '?') {
            payload.remove_prefix(1);
            predicates = number(take(payload, '\n'));
            if (!predicates || predicates > 4096) invalid();
            auto where = std::make_unique<Filter>(std::move(root.children[0]));
            for (size_t i = 0; i < predicates; ++i) {
                auto row = take(payload, '\n');
                if (number(take(row, ':')) != IB_BOOL) invalid();
                where->expressions.push_back(read_slot(m, row, IB_BOOL, {}));
            }
            root.children[0].reset(where.release());
        }
        while (!payload.empty()) {
            if (tags.size() >= 4096) invalid();
            auto row = take(payload, '\n');
            uint64_t tag = number(take(row, ':'));
            auto name = decode(take(row, ':'));
            root.expressions.push_back(read_slot(m, row, tag, name));
            types.push_back(expression_type(root.expressions.back().get()));
            tags.push_back(tag);
            names.push_back(std::move(name));
        }
        if (tags.empty()) invalid();
        statement.names = names;
        statement.types = root.types = types;
    }

    static void write_expression(Text &out, const void *expr, const LogicalType &type, uint64_t tag,
                                 const Types &inputs, unsigned depth = 0) {
        if (depth > 64 || !expr || !(expression_type(expr) == type) || at<void *>(expr, 64)) unsupported();
        auto op = at<uint8_t>(expr, 8);
        auto kind = at<uint8_t>(expr, 9);
        if (auto *value = constant_value(expr)) {
            if (op != 75 || !(value->type == type)) unsupported();
            write_literal(out, tag, *value);
        } else if (kind == 28) {
            if (op != 228 || at<uint64_t>(expr, 72) || at<uint64_t>(expr, 88)) unsupported();
            auto index = at<uint64_t>(expr, 80);
            if (index >= inputs.size() || !(inputs[index] == type)) unsupported();
            out += "r" + std::to_string(index);
        } else if (kind == 30 || kind == 33) {
            const auto &children = kind == 30 ? at<Conjunction>(expr, 72).children : at<BinaryFunction>(expr, 72).children;
            if (children.size() != 2 || !children[0] || !children[1]) unsupported();
            uint64_t child_tag = tag;
            LogicalType operand = type;
            if (kind == 30) {
                if (tag != IB_BOOL || (op != 50 && op != 51)) unsupported();
                out += op == 50 ? "a" : "o";
            } else {
                auto &fn = at<BinaryFunction>(expr, 72);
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

    void write_input(Text &out, const Indexed &child) const {
        if (!function.empty()) {
            if (child.kind != logical_get) unsupported();
            at<Scan>(&child).check(function, input_types, input_names);
            out += "#" + std::to_string(input_names.size()) + ":";
            encode(out, function);
            out += '\n';
            for (size_t i = 0; i < input_names.size(); ++i) {
                out += std::to_string(input_tags[i]) + ":";
                encode(out, input_names[i]);
                out += '\n';
            }
            return;
        }
        if (row_count) {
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
                    auto *expr = row[i].get();
                    if (!expr || !constant_value(expr)) unsupported();
                    write_expression(out, expr, input_types[i], input_tags[i], {});
                    out += '\n';
                }
            }
        }
        auto &one = row_count ? at<Indexed>(child.children[0].get()) : child;
        if (one.kind != dummy_scan || !one.children.empty() || !one.expressions.empty() ||
            one.table != 2 || one.types.size() != 1 || !(one.types[0] == dummy) ||
            !one.estimated || one.cardinality != 1) unsupported();
    }

    // Only the supported expression trees and result names can change.
    // Check every operator before accepting the rewritten projection.
    Text result() const {
        auto &s = statement;
        if (!s.plan || s.set_operation || !s.binders.empty() || !s.children.empty() || !s.originals.empty() ||
            s.types != types || s.names.size() != tags.size()) unsupported();
        auto &root = at<Indexed>(s.plan.get());
        if (root.kind != projection || root.children.size() != 1 || !root.children[0] ||
            root.expressions.size() != tags.size() || root.types != types || root.table != 1 ||
            root.estimated != function.empty() || root.cardinality != (function.empty() ? (row_count ? row_count : 1) : 0))
            unsupported();
        Text result;
        auto *child = root.children[0].get();
        if (predicates) {
            auto &where = at<Filter>(child);
            if (where.kind != filter || where.expressions.size() != predicates || !where.projection_map.empty() ||
                where.children.size() != 1 || !where.children[0] || where.estimated != root.estimated ||
                where.cardinality != root.cardinality) unsupported();
            auto &input = at<Indexed>(where.children[0].get());
            write_input(result, input);
            if (where.types != input.types) unsupported();
            result += "?" + std::to_string(predicates) + "\n";
            for (auto &predicate : where.expressions) {
                result += std::to_string(IB_BOOL) + ":";
                write_expression(result, predicate.get(), boolean, IB_BOOL, input_types);
                result += '\n';
            }
        } else write_input(result, at<Indexed>(child));
        for (size_t i = 0; i < tags.size(); ++i) {
            auto *expr = root.expressions[i].get();
            if (!expr) unsupported();
            auto &alias = at<Text>(expr, 16);
            if (!alias.empty() && alias != names[i] && alias != s.names[i]) unsupported();
            result += std::to_string(tags[i]) + ":";
            encode(result, s.names[i]);
            result += ':';
            write_expression(result, expr, types[i], tags[i], input_types);
            result += '\n';
        }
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
    if (!state->pre_bind.empty())
        m.skip(m.name, "pre-bind observers require a SELECT accepted by the package's exported parser");
    if (!state->bound.empty() || !state->before.empty() || !state->after.empty())
        m.skip(m.name, "planner and optimizer hooks require supported projections and filters over one scan, "
                       "VALUES or dummy input");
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
        Context context(m, Context::Role::bind);
        auto binder = std::make_shared<Binder>(context.client());
        binder->global->next_table = 3; // VALUES, projection, dummy scan
        Optimizer optimizer{context.client(), binder.get()};
        // Destructors of replacement expressions may still borrow the client
        // and binder, including when a later callback rejects the statement.
        Projection plan(m, payload);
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
