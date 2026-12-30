#include "parser.hpp"
#include "aliases.hpp"
#include "statements.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <mutex>
#include <set>
#include <unordered_set>
#include <string_view>

namespace ibcpp {
namespace {
// ParserCache::GetMatcher runs in the package. Its locks guard the default
// grammar and a separate LRU of grammars keyed by ordered extension names.
// The compiled grammar layout changed in 2.0.1, but neither patch exposes
// the grammar by value. Each control block runs its package's own deleter.
using Grammar = std::shared_ptr<void>;
using CacheNames = std::vector<std::string>;
struct ParserCache {
    std::mutex base_lock;
    Grammar base;
    std::mutex extensions_lock;
    std::vector<std::pair<CacheNames, Grammar>> extensions;
    std::mutex passthrough_lock;
    // PassthroughDialect inherits a virtual destructor from DialectExtension.
    std::unique_ptr<void, Destroy> passthrough;
};
static_assert(sizeof(ParserCache) == 192 && offsetof(ParserCache, base) == 48);
static_assert(offsetof(ParserCache, extensions) == 112 && offsetof(ParserCache, passthrough) == 184);
}

std::shared_ptr<void> make_parser_cache() {
    return std::make_shared<ParserCache>();
}
}

// Parser-free modules can inspect a complete, unbound SELECT. Only build
// shapes we can render and copy losslessly. An unsupported clause declines
// the entire statement, never a projection detached from its input.
namespace ibcpp {
namespace {
using Text = std::string;
using Owner = std::unique_ptr<void, Destroy>;
using Path = std::vector<Text>;
[[noreturn]] void unsupported_tree() {
    throw std::runtime_error("unsupported C++ pre-bind statement rewrite");
}
Text escaped(const Text &s, char quote) {
    Text out(1, quote);
    for (char c : s) {
        out += c;
        if (c == quote) out += c;
    }
    return out + quote;
}
Text qualified(const Path &path) {
    if (path.empty()) unsupported_tree();
    Text out;
    for (auto &part : path) {
        if (!out.empty()) out += '.';
        out += escaped(part, '"');
    }
    return out;
}

struct Leaf {
    uint8_t type, kind;
    Text alias;
    uint32_t at = UINT32_MAX, size = 0;

    Leaf(uint8_t type, uint8_t kind) : type(type), kind(kind) {}
    virtual ~Leaf() = default;
    virtual bool aggregate() const { return false; }
    virtual bool window() const { return false; }
    virtual bool subquery() const { return false; }
    virtual bool scalar() const { return kind == 7; }
    virtual bool parameter() const { return false; }
    virtual Text name() const { return alias.empty() ? render() : alias; }
    virtual Text render() const = 0;
    virtual uint64_t hash() const { return IdentifierHash{}(render()); }
    virtual bool equal(const Leaf &other) const { return type == other.type && render() == other.render(); }
    virtual void verify() const { render(); }
    virtual bool same(const Leaf &other) const { return equal(other); }
    virtual std::unique_ptr<Leaf> copy() const = 0;
    virtual void serialize(void *) const { throw std::runtime_error("unsupported parsed expression serialization"); }
};
struct Literal : Leaf {
    uint8_t tag;
    Text text;
    Literal(uint8_t tag, Text text) : Leaf(75, 7), tag(tag), text(std::move(text)) {}
    Text render() const override {
        if (type != 75 || kind != 7) unsupported_tree();
        switch (tag) {
        case 1: return "NULL";
        case 2: case 3: case 4: return text;
        case 5: return escaped(text, '\'');
        default: unsupported_tree();
        }
    }
    std::unique_ptr<Leaf> copy() const override { return std::make_unique<Literal>(*this); }
};
struct Parameter : Leaf {
    Text id;
    explicit Parameter(Text id) : Leaf(76, 15), id(std::move(id)) {}
    bool scalar() const override { return true; }
    bool parameter() const override { return true; }
    Text render() const override {
        if (type != 76 || kind != 15 || id.empty()) unsupported_tree();
        return "$" + id;
    }
    std::unique_ptr<Leaf> copy() const override { return std::make_unique<Parameter>(*this); }
};
static_assert(sizeof(Parameter) == 88);
struct Column : Leaf {
    Path path;
    explicit Column(Path path) : Leaf(203, 4), path(std::move(path)) {}
    Text name() const override { return alias.empty() && !path.empty() ? path.back() : alias; }
    Text render() const override {
        if (type != 203 || kind != 4) unsupported_tree();
        return qualified(path);
    }
    std::unique_ptr<Leaf> copy() const override { return std::make_unique<Column>(*this); }
};
static_assert(sizeof(Leaf) == 56 && sizeof(Literal) == 96 && sizeof(Column) == 80);

// The extension owns neither the parser nor its tokens. Copying a statement,
// query, table or expression must recursively detach all of its children.
// Each field remains a single unique_ptr in the package ABI.
template<class T> struct Child : std::unique_ptr<T> {
    using Ptr = std::unique_ptr<T>;
    Child() = default;
    Child(Child &&) = default;
    Child &operator=(Child &&) = default;
    template<class U> Child(std::unique_ptr<U> p) : Ptr(std::move(p)) {}
    Child(const Child &p) : Ptr(p ? p->copy() : nullptr) {}
    Child &operator=(const Child &p) { return *this = Child(p); }
};
using Expr = Child<Leaf>;
using List = std::vector<Expr>;
struct Statement : std::unique_ptr<duckdb::SQLStatement> {
    using Ptr = std::unique_ptr<duckdb::SQLStatement>;
    using Ptr::Ptr;
    Statement() = default;
    Statement(Statement &&) = default;
    Statement &operator=(Statement &&) = default;
    Statement(const Statement &other) : Ptr(other ? other->Copy() : nullptr) {}
};
Text expression(const Expr &item) {
    if (!item || !item->alias.empty()) unsupported_tree();
    return item->render();
}
template<class Range, class Print>
Text joined(const Range &items, Print print, const char *separator = ", ") {
    Text out;
    for (auto &item : items) {
        if (!out.empty()) out += separator;
        out += print(item);
    }
    return out;
}
Text names(const Path &path) {
    return "(" + joined(path, [](const auto &part) { return escaped(part, '"'); }) + ")";
}
Text subselect(const Statement &stmt) {
    if (!stmt || stmt->kind != 1) unsupported_tree();
    return "(" + stmt->ToString() + ")";
}

template<class T> struct Expression : Leaf {
    using Leaf::Leaf;
    std::unique_ptr<Leaf> copy() const override { return std::make_unique<T>(static_cast<const T &>(*this)); }
    bool scalar() const override {
        return static_cast<const T &>(*this).all([](const Expr &item) { return item && item->scalar(); });
    }
    bool subquery() const override {
        return !static_cast<const T &>(*this).all([](const Expr &item) { return item && !item->subquery(); });
    }
    bool window() const override {
        return !static_cast<const T &>(*this).all([](const Expr &item) { return item && !item->window(); });
    }
    bool parameter() const override {
        return !static_cast<const T &>(*this).all([](const Expr &item) { return item && !item->parameter(); });
    }
    template<class F> bool all(F) const { return true; }
};
struct Star : Expression<Star> {
    using Name = std::array<Text, 4>;
    struct Hash {
        size_t operator()(const Name &name) const { return IdentifierHash{}(name.back()); }
    };
    Text relation;
    std::unordered_set<Name, Hash> exclude;
    Names<Expr> replace;
    std::unordered_map<Name, Text, Hash> rename;
    Expr pattern;
    bool columns = false;
    explicit Star(Text relation = {}) : Expression(200, 11), relation(std::move(relation)) {}
    Text render() const override {
        if (type != 200 || kind != 11 || !exclude.empty() || !replace.empty() || !rename.empty() ||
            pattern || columns) unsupported_tree();
        return relation.empty() ? "*" : escaped(relation, '"') + ".*";
    }
};

struct Modifier {
    // Keep the original tag in the alignment padding. Never reinterpret a
    // changed tag as the layout for a different result modifier.
    uint8_t kind, original;
    explicit Modifier(uint8_t kind) : kind(kind), original(kind) {}
    virtual ~Modifier() = default;
    virtual bool equal(const Modifier &other) const { return render() == other.render(); }
    virtual std::unique_ptr<Modifier> copy() const = 0;
    virtual void serialize(void *) const { throw std::runtime_error("unsupported result modifier serialization"); }
    Text render() const;
};
struct Ordering : Modifier {
    struct Key { uint8_t direction = 1, nulls = 1; Expr item; };
    std::vector<Key> keys;
    static Text render_keys(const std::vector<Key> &keys) {
        return joined(keys, [](const Key &k) {
            if (!k.direction || k.direction > 3 || !k.nulls || k.nulls > 3) unsupported_tree();
            return expression(k.item) + (k.direction == 2 ? " ASC" : k.direction == 3 ? " DESC" : "") +
                   (k.nulls == 2 ? " NULLS FIRST" : k.nulls == 3 ? " NULLS LAST" : "");
        });
    }
    Ordering() : Modifier(2) {}
    std::unique_ptr<Modifier> copy() const override { return std::make_unique<Ordering>(*this); }
};
struct Limit : Modifier {
    Expr limit, offset;
    uint8_t unit = 0;
    Limit() : Modifier(1) {}
    std::unique_ptr<Modifier> copy() const override { return std::make_unique<Limit>(*this); }
};
struct Distinct : Modifier {
    List on;
    Distinct() : Modifier(3) {}
    std::unique_ptr<Modifier> copy() const override { return std::make_unique<Distinct>(*this); }
};
Text Modifier::render() const {
    if (kind != original) unsupported_tree();
    if (kind == 1) {
        auto &m = static_cast<const Limit &>(*this);
        if (m.unit || (!m.limit && !m.offset)) unsupported_tree();
        return (m.limit ? " LIMIT " + expression(m.limit) : "") + (m.offset ? " OFFSET " + expression(m.offset) : "");
    }
    if (kind == 2) {
        auto &keys = static_cast<const Ordering &>(*this).keys;
        if (keys.empty()) return {};
        return " ORDER BY " + Ordering::render_keys(keys);
    }
    if (kind != 3) unsupported_tree();
    auto &on = static_cast<const Distinct &>(*this).on;
    return on.empty() ? "DISTINCT " : "DISTINCT ON (" + joined(on, expression) + ") ";
}

struct Call : Expression<Call> {
    struct Argument {
        Text name;
        Expr item;
        static Text render(const Argument &arg) {
            if (!arg.item || arg.item->alias != arg.name) unsupported_tree();
            return (arg.name.empty() ? "" : escaped(arg.name, '"') + " := ") + arg.item->render();
        }
    };
    Path path;
    Text empty;
    bool op = false;
    std::vector<Argument> arguments;
    bool distinct = false;
    Expr filter;
    Child<Modifier> order = std::make_unique<Ordering>();
    bool export_state = false, legacy = false;
    explicit Call(Path names) : Expression(140, 9), path(std::move(names)) { path.back() = type_key(path.back()); }
    template<class F> bool all(F check) const {
        for (auto &arg : arguments) if (!check(arg.item)) return false;
        if (filter && !check(filter)) return false;
        if (!order || order->kind != 2) unsupported_tree();
        for (auto &key : static_cast<Ordering &>(*order).keys) if (!check(key.item)) return false;
        return true;
    }
    Text render() const override {
        if (type != 140 || kind != 9 || path.empty() || !empty.empty() || !order || order->kind != 2 ||
            legacy || export_state) unsupported_tree();
        auto sort = order->render();
        if (op) {
            if (path.size() != 1 || distinct || filter || !sort.empty() || arguments.empty() ||
                arguments.size() > 2 || !arguments.front().name.empty() || !arguments.back().name.empty()) unsupported_tree();
            if (arguments.size() == 1) return "(" + path[0] + "(" + expression(arguments[0].item) + "))";
            return "(" + expression(arguments[0].item) + " " + path[0] + " " + expression(arguments[1].item) + ")";
        }
        auto args = joined(arguments, Argument::render);
        return qualified(path) + "(" + (distinct ? "DISTINCT " : "") + args + sort + ")" +
               (filter ? " FILTER (WHERE " + expression(filter) + ")" : "");
    }
};
static_assert(sizeof(Call::Argument) == 40 && sizeof(Call) == 176 && sizeof(Star) == 272);
static_assert(sizeof(Ordering::Key) == 16 && sizeof(Ordering) == 40 && sizeof(Limit) == 40);

// WindowExpression holds the expanded definition, not a reference to
// the WINDOW name. Argument ordering is independent of frame ordering.
struct Window : Expression<Window> {
    Path path;
    Text empty;
    std::vector<Call::Argument> arguments;
    List partitions;
    std::vector<Ordering::Key> orders;
    Expr filter;
    bool nulls_given = false, ignore_nulls = false, distinct = false;
    uint8_t start = 1, end = 3, exclude = 0;
    Expr low, high;
    std::vector<Ordering::Key> argument_order;
    bool legacy = false;

    Window() : Expression(110, 14) {}
    static uint8_t operation(const Text &name) {
        static const std::unordered_map<Text, uint8_t> types = {
            {"rank", 120}, {"rank_dense", 121}, {"dense_rank", 121}, {"ntile", 122}, {"percent_rank", 123},
            {"cume_dist", 124}, {"row_number", 125}, {"first_value", 130}, {"last_value", 131},
            {"lead", 132}, {"lag", 133}, {"nth_value", 134}, {"fill", 135}
        };
        auto found = types.find(name);
        return found == types.end() ? 110 : found->second;
    }
    bool window() const override { return true; }
    template<class F> bool all(F check) const {
        for (auto &arg : arguments) if (!check(arg.item)) return false;
        for (auto &item : partitions) if (!check(item)) return false;
        for (auto &key : orders) if (!check(key.item)) return false;
        for (auto &key : argument_order) if (!check(key.item)) return false;
        return (!filter || check(filter)) && (!low || check(low)) && (!high || check(high));
    }
    static uint8_t unit(uint8_t edge) {
        if (edge == 3 || edge == 7 || edge == 8) return 3;
        if (edge == 4 || edge == 5 || edge == 6) return 4;
        if (edge >= 9 && edge <= 11) return 9;
        if (edge == 1 || edge == 2) return 0;
        unsupported_tree();
    }
    static Text boundary(uint8_t edge, const Expr &offset) {
        if (edge == 5 || edge == 7 || edge == 10) return expression(offset) + " PRECEDING";
        if (edge == 6 || edge == 8 || edge == 11) return expression(offset) + " FOLLOWING";
        if (offset) unsupported_tree();
        if (edge == 1) return "UNBOUNDED PRECEDING";
        if (edge == 2) return "UNBOUNDED FOLLOWING";
        return "CURRENT ROW";
    }
    Text render() const override {
        if (kind != 14 || path.empty() || type != operation(path.back()) || !empty.empty() || legacy ||
            (ignore_nulls && !nulls_given) || start == 2 || end == 1 || exclude > 3) unsupported_tree();
        Text out = qualified(path) + "(" + (distinct ? "DISTINCT " : "") + joined(arguments, Call::Argument::render);
        if (!argument_order.empty()) out += " ORDER BY " + Ordering::render_keys(argument_order);
        if (nulls_given) out += ignore_nulls ? " IGNORE NULLS" : " RESPECT NULLS";
        if (filter) out += ") FILTER (WHERE " + expression(filter);
        Text spec;
        if (!partitions.empty()) spec = "PARTITION BY " + joined(partitions, expression);
        if (!orders.empty()) spec += (spec.empty() ? "ORDER BY " : " ORDER BY ") + Ordering::render_keys(orders);
        if (start != 1 || end != 3 || exclude || low || high) {
            auto a = unit(start), b = unit(end);
            if (a && b && a != b) unsupported_tree();
            auto frame = a ? a : b;
            if (!spec.empty()) spec += " ";
            spec += frame == 3 ? "RANGE" : frame == 9 ? "GROUPS" : "ROWS";
            spec += " BETWEEN " + boundary(start, low) + " AND " + boundary(end, high);
            static const char *const excludes[] = {"", " EXCLUDE CURRENT ROW", " EXCLUDE GROUP", " EXCLUDE TIES"};
            spec += excludes[exclude];
        }
        return out + ") OVER (" + spec + ")";
    }
};
static_assert(sizeof(Window) == 248);

struct Comparison : Expression<Comparison> {
    Expr left, right;
    Comparison(uint8_t type, Expr left, Expr right) : Expression(type, 5), left(std::move(left)), right(std::move(right)) {}
    template<class F> bool all(F check) const { return check(left) && check(right); }
    Text render() const override {
        static const char *const symbols[] = {"=", "<>", "<", ">", "<=", ">="};
        if (kind != 5 || (type != 37 && type != 40 && (type < 25 || type > 30))) unsupported_tree();
        auto op = type == 37 ? "IS DISTINCT FROM" : type == 40 ? "IS NOT DISTINCT FROM" : symbols[type - 25];
        return "(" + expression(left) + " " + op + " " + expression(right) + ")";
    }
};
struct Operation : Expression<Operation> {
    List children;
    explicit Operation(uint8_t type) : Expression(type, type == 50 || type == 51 ? 6 : 10) {}
    template<class F> bool all(F check) const { return std::all_of(children.begin(), children.end(), check); }
    Text render() const override {
        if (type == 102 && kind == 10) return "GROUPING(" + joined(children, expression) + ")";
        if (children.empty()) unsupported_tree();
        if (kind == 6 && (type == 50 || type == 51) && children.size() >= 2)
            return "(" + joined(children, expression, type == 50 ? " AND " : " OR ") + ")";
        if (kind != 10) unsupported_tree();
        if (type == 152) return "COALESCE(" + joined(children, expression) + ")";
        auto first = expression(children.front());
        if (type == 153 && children.size() == 2) return "(" + first + ")[" + expression(children.back()) + "]";
        if (type == 154 && (children.size() == 3 || children.size() == 4)) {
            auto lower = expression(children[1]), upper = expression(children[2]);
            if (lower == "\"list_value\"()") lower.clear();
            if (upper == "\"list_value\"()") upper = children.size() == 4 ? "-" : "";
            return "(" + first + ")[" + lower + ":" + upper +
                   (children.size() == 4 ? ":" + expression(children[3]) : "") + "]";
        }
        if (type == 155 && children.size() == 2) {
            auto &key = children.back();
            if (!key || key->kind != 7 || !key->alias.empty()) unsupported_tree();
            key->render();
            auto &name = static_cast<const Literal &>(*key);
            if (name.tag != 5) unsupported_tree();
            return "(" + first + ")." + escaped(name.text, '"');
        }
        if (type == 35 && children.size() >= 2) {
            Text out = "(" + first + " IN (";
            for (size_t i = 1; i < children.size(); ++i) out += (i == 1 ? "" : ", ") + expression(children[i]);
            return out + "))";
        }
        if (children.size() != 1) unsupported_tree();
        if (type == 13) return "(NOT " + first + ")";
        if (type == 14 || type == 15) return "(" + first + (type == 14 ? " IS NULL)" : " IS NOT NULL)");
        if (type == 158) return "TRY(" + first + ")";
        unsupported_tree();
    }
};
struct Lambda : Expression<Lambda> {
    uint8_t syntax;
    Expr left, right, copied;
    Lambda(uint8_t syntax, Expr left, Expr right)
        : Expression(231, 17), syntax(syntax), left(std::move(left)), right(std::move(right)) {}
    template<class F> bool all(F check) const { return check(left) && check(right); }
    Text render() const override {
        if (kind != 17 || type != 231 || copied) unsupported_tree();
        auto args = expression(left);
        if (syntax == 1) return "(" + args + " -> " + expression(right) + ")";
        if (syntax != 2) unsupported_tree();
        if (left->kind == 9) {
            auto &row = static_cast<const Call &>(*left);
            if (row.path != Path{"row"} || row.arguments.size() < 2 || row.op || row.distinct || row.filter ||
                !row.order->render().empty()) unsupported_tree();
            args = joined(row.arguments, Call::Argument::render);
        } else if (left->kind != 4) unsupported_tree();
        return "(lambda " + args + ": " + expression(right) + ")";
    }
};
static_assert(sizeof(Lambda) == 88);

struct Between : Expression<Between> {
    Expr item, low, high;
    Between() : Expression(38, 19) {}
    template<class F> bool all(F check) const { return check(item) && check(low) && check(high); }
    Text render() const override {
        if (kind != 19 || type != 38) unsupported_tree();
        return "(" + expression(item) + " BETWEEN " + expression(low) + " AND " + expression(high) + ")";
    }
};
struct Case : Expression<Case> {
    struct Branch { Expr condition, result; };
    std::vector<Branch> branches;
    Expr fallback;
    Case() : Expression(150, 2) {}
    template<class F> bool all(F check) const {
        for (auto &b : branches) if (!check(b.condition) || !check(b.result)) return false;
        return check(fallback);
    }
    Text render() const override {
        if (kind != 2 || type != 150 || branches.empty()) unsupported_tree();
        Text out = "CASE ";
        for (auto &b : branches) out += " WHEN (" + expression(b.condition) + ") THEN (" + expression(b.result) + ")";
        return out + " ELSE " + expression(fallback) + " END";
    }
};
struct TypeName : Expression<TypeName> {
    Path path;
    Text empty;
    List args;
    explicit TypeName(Path path) : Expression(207, 21), path(std::move(path)) {}
    Text render() const override {
        if (kind != 21 || type != 207 || !empty.empty()) unsupported_tree();
        return qualified(path) + (args.empty() ? "" : "(" + joined(args, expression) + ")");
    }
};
struct Conversion : Expression<Conversion> {
    Expr child, target;
    bool attempt;
    Conversion(Expr child, Expr target, bool attempt) :
        Expression(12, 3), child(std::move(child)), target(std::move(target)), attempt(attempt) {}
    template<class F> bool all(F check) const { return check(child); }
    Text render() const override {
        if (kind != 3 || type != 12 || !target || target->kind != 21) unsupported_tree();
        return (attempt ? "TRY_CAST(" : "CAST(") + expression(child) + " AS " + expression(target) + ")";
    }
};
struct Subquery : Expression<Subquery> {
    Statement query;
    uint8_t mode;
    Expr child;
    uint8_t comparison;
    Subquery(Statement query, uint8_t mode, Expr child = {}) :
        Expression(175, 13), query(std::move(query)), mode(mode), child(std::move(child)), comparison(mode == 4 ? 25 : 0) {}
    template<class F> bool all(F check) const { return !child || check(child); }
    bool subquery() const override { return true; }
    bool scalar() const override { return false; }
    Text render() const override {
        if (kind != 13 || type != 175) unsupported_tree();
        if (mode == 4 && comparison == 25) return "(" + expression(child) + " IN " + subselect(query) + ")";
        if (child || comparison || (mode != 1 && mode != 2)) unsupported_tree();
        return (mode == 1 ? "" : "EXISTS ") + subselect(query);
    }
};
static_assert(sizeof(Subquery) == 88 && sizeof(TypeName) == 136 && sizeof(Conversion) == 80);

struct Source {
    uint8_t kind;
    Text alias;
    Owner sample;
    uint32_t at = UINT32_MAX, size = 0;
    std::shared_ptr<void> dependency;
    Path aliases;

    explicit Source(uint8_t kind = 8) : kind(kind) {}
    Source(const Source &p) : kind(p.kind), alias(p.alias), at(p.at), size(p.size), dependency(p.dependency),
                              aliases(p.aliases) {
        if (p.sample) unsupported_tree();
    }
    Text suffix(uint8_t expected) const {
        if (kind != expected || sample || dependency || (alias.empty() && !aliases.empty())) unsupported_tree();
        return alias.empty() ? "" : " AS " + escaped(alias, '"') + (aliases.empty() ? "" : names(aliases));
    }
    virtual ~Source() = default;
    virtual Text render() const {
        if (!suffix(8).empty()) unsupported_tree();
        return {};
    }
    virtual bool equal(const Source &other) const { return render() == other.render(); }
    virtual std::unique_ptr<Source> copy() { return std::make_unique<Source>(*this); }
    virtual void serialize(void *) const { throw std::runtime_error("unsupported table reference serialization"); }
};
struct Relation : Source {
    Owner as_of;
    Path path;
    Text empty;
    explicit Relation(Path path) : Source(1), path(std::move(path)) {}
    Text render() const override {
        if (as_of || !empty.empty()) unsupported_tree();
        return qualified(path) + suffix(1);
    }
    std::unique_ptr<Source> copy() override {
        if (as_of) unsupported_tree();
        auto next = std::make_unique<Relation>(path);
        next->at = at;
        next->size = size;
        next->alias = alias;
        next->aliases = aliases;
        return next;
    }
};
struct Derived : Source {
    Statement query;
    explicit Derived(Statement query) : Source(2), query(std::move(query)) {}
    Text render() const override { return subselect(query) + suffix(2); }
    std::unique_ptr<Source> copy() override { return std::make_unique<Derived>(*this); }
};
struct TableCall : Source {
    Expr call;
    std::shared_ptr<void> info;
    Statement query;
    bool ordinality = false;
    explicit TableCall(Expr call) : Source(5), call(std::move(call)) {}
    Text render() const override {
        if (info || query || !call || call->kind != 9) unsupported_tree();
        return expression(call) + (ordinality ? " WITH ORDINALITY" : "") + suffix(5);
    }
    std::unique_ptr<Source> copy() override { return std::make_unique<TableCall>(*this); }
};
struct Rows : Source {
    std::vector<List> rows;
    std::vector<LogicalType> types;
    Path columns;
    Rows() : Source(6) { alias = "valueslist"; }
    Text render() const override {
        if (rows.empty() || !types.empty() || !columns.empty()) unsupported_tree();
        return "(VALUES " + joined(rows, [](const List &row) { return "(" + joined(row, expression) + ")"; }) +
               ")" + suffix(6);
    }
    std::unique_ptr<Source> copy() override { return std::make_unique<Rows>(*this); }
};
struct Join : Source {
    Child<Source> left, right;
    Expr condition;
    uint8_t type = 3, ref = 0;
    Path using_columns;
    List duplicate;
    bool flipped = false, implicit = false;
    Expr ranking;
    uint64_t count = 1;
    uint8_t order = 2;
    bool approximate = false;
    Join() : Source(3) {}
    Text render() const override {
        static const char *const types[] = {"", "LEFT", "RIGHT", "INNER", "FULL", "SEMI", "ANTI"};
        if (!left || !right || !type || type > 6 || ref > 4 || !duplicate.empty() || flipped ||
            ranking || count != 1 || order != 2 || approximate || !suffix(3).empty()) unsupported_tree();
        auto lhs = left->render(), rhs = right->render();
        if (ref == 2 || ref == 3) {
            if (type != 3 || condition || !using_columns.empty() || (implicit && ref != 2)) unsupported_tree();
            return lhs + (implicit ? ", " : ref == 2 ? " CROSS JOIN " : " POSITIONAL JOIN ") + rhs;
        }
        if (ref == 1) {
            if (implicit || condition || !using_columns.empty()) unsupported_tree();
            return lhs + " NATURAL " + types[type] + " JOIN " + rhs;
        }
        if (implicit || bool(condition) != using_columns.empty()) unsupported_tree();
        return lhs + (ref == 4 ? " ASOF " : " ") + types[type] + " JOIN " + rhs +
               (condition ? " ON " + expression(condition) : " USING " + names(using_columns));
    }
    std::unique_ptr<Source> copy() override { return std::make_unique<Join>(*this); }
};
static_assert(sizeof(Source) == 104 && sizeof(Relation) == 168 && sizeof(Derived) == 112);
static_assert(sizeof(TableCall) == 144 && sizeof(Rows) == 176 && sizeof(Join) == 216);

struct Query;
struct Cte {
    Path aliases;
    List keys, payload;
    Child<Query> query;
    uint8_t materialized = 1;
    bool trigger = false;
    std::unique_ptr<Cte> copy() const { return std::make_unique<Cte>(*this); }
};
struct Query {
    uint8_t kind;
    std::vector<Child<Modifier>> modifiers;
    std::vector<std::pair<Text, Child<Cte>>> ctes;
    Names<uint64_t> index;
    explicit Query(uint8_t kind) : kind(kind) {}
    virtual ~Query() = default;
    virtual Text render() const = 0;
    virtual bool equal(const Query *other) const { return other && render() == other->render(); }
    virtual std::unique_ptr<Query> copy() const = 0;
    virtual void serialize(void *) const { throw std::runtime_error("unsupported query node serialization"); }

    Text prefix() const;
    Text suffix() const {
        Text out;
        for (auto &m : modifiers) {
            if (!m) unsupported_tree();
            if (m->kind != 3) out += m->render();
            else if (kind != 1 || &m != &modifiers.front()) unsupported_tree();
        }
        return out;
    }
};
struct Projection : Query {
    List columns;
    Child<Source> from = std::make_unique<Source>();
    Expr where;
    List groups;
    std::vector<std::set<uint64_t>> sets;
    Expr having, qualify;
    uint8_t aggregate = 0;
    Owner sample;
    Projection() : Query(1) {}
    Text render() const override {
        if (kind != 1 || columns.empty() || !from || sample || (aggregate && aggregate != 2)) unsupported_tree();
        Text out = prefix() + "SELECT ";
        if (!modifiers.empty() && modifiers.front() && modifiers.front()->kind == 3) out += modifiers.front()->render();
        out += joined(columns, [](const Expr &column) {
            if (!column) unsupported_tree();
            return column->render() + (column->alias.empty() ? "" : " AS " + escaped(column->alias, '"'));
        });
        auto source = from->render();
        if (!source.empty()) out += " FROM " + source;
        if (where) out += " WHERE " + expression(where);
        if (aggregate == 2) out += " GROUP BY ALL";
        if (!groups.empty() || !sets.empty()) {
            if (aggregate || sets.empty()) unsupported_tree();
            if (sets.size() == 1) {
                if (sets[0].size() != groups.size() || (!groups.empty() && *sets[0].rbegin() >= groups.size()))
                    unsupported_tree();
                out += groups.empty() ? " GROUP BY ()" : " GROUP BY " + joined(groups, expression);
            } else {
                std::vector<bool> seen(groups.size());
                out += " GROUP BY GROUPING SETS (" + joined(sets, [&](const auto &set) {
                    return "(" + joined(set, [&](uint64_t i) {
                        if (i >= groups.size()) unsupported_tree();
                        seen[i] = true;
                        return expression(groups[i]);
                    }) + ")";
                }) + ")";
                if (std::find(seen.begin(), seen.end(), false) != seen.end()) unsupported_tree();
            }
        }
        if (having) out += " HAVING " + expression(having);
        if (qualify) out += " QUALIFY " + expression(qualify);
        return out + suffix();
    }
    std::unique_ptr<Query> copy() const override {
        if (sample) unsupported_tree();
        auto next = std::make_unique<Projection>();
        static_cast<Query &>(*next) = *this;
        next->columns = columns;
        next->from = from;
        next->where = where;
        next->groups = groups;
        next->sets = sets;
        next->having = having;
        next->qualify = qualify;
        next->aggregate = aggregate;
        return next;
    }
};
struct Compound : Query {
    uint8_t operation = 1;
    bool all = false;
    std::vector<Child<Query>> children;
    Compound() : Query(2) {}
    Text render() const override {
        if (kind != 2 || children.size() < 2 || !operation || operation > 4) unsupported_tree();
        static const char *const op[] = {"", " UNION ", " EXCEPT ", " INTERSECT ", " UNION "};
        Text separator = Text(op[operation]) + (all ? "ALL " : "") + (operation == 4 ? "BY NAME " : "");
        return prefix() + joined(children, [](const Child<Query> &q) {
            if (!q) unsupported_tree();
            return "(" + q->render() + ")";
        }, separator.c_str()) + suffix();
    }
    std::unique_ptr<Query> copy() const override { return std::make_unique<Compound>(*this); }
};
static_assert(sizeof(Query) == 120 && sizeof(Projection) == 240 && sizeof(Compound) == 152 && sizeof(Cte) == 88);

struct Recursive : Query {
    Text id;
    bool all;
    Child<Query> seed, step;
    Path aliases;
    List keys;
    Recursive(Text name, Path columns, bool all) :
        Query(4), id(std::move(name)), all(all), aliases(std::move(columns)) {}
    Text render() const override {
        if (kind != 4 || !seed || !step || !keys.empty() || !modifiers.empty()) unsupported_tree();
        return prefix() + "(" + seed->render() + (all ? ") UNION ALL (" : ") UNION (") + step->render() + ")";
    }
    std::unique_ptr<Query> copy() const override { return std::make_unique<Recursive>(*this); }
};
static_assert(sizeof(Recursive) == 224);

Text Query::prefix() const {
    if (index.size() != ctes.size()) unsupported_tree();
    if (ctes.empty()) return {};
    bool recursive = false;
    auto definitions = joined(ctes, [&](const auto &entry) {
        auto &cte = entry.second;
        auto i = index.find(entry.first);
        if (i == index.end() || i->second >= ctes.size() || &ctes[i->second] != &entry || !cte ||
            !cte->query || cte->trigger || !cte->keys.empty() || !cte->payload.empty() ||
            !cte->materialized || cte->materialized > 3) unsupported_tree();
        auto body = cte->query->render();
        if (cte->query->kind == 4) {
            auto &r = static_cast<const Recursive &>(*cte->query);
            if (r.id != entry.first || r.aliases != cte->aliases) unsupported_tree();
            recursive = true;
        }
        return escaped(entry.first, '"') + (cte->aliases.empty() ? "" : names(cte->aliases)) + " AS " +
               (cte->materialized == 2 ? "MATERIALIZED " : cte->materialized == 3 ? "NOT MATERIALIZED " : "") +
               "(" + body + ")";
    });
    return (recursive ? "WITH RECURSIVE " : "WITH ") + definitions + " ";
}

struct Select : duckdb::SelectStatement {
    Text original;
    Names<uint64_t> original_parameters;
    bool original_anonymous;
    Select(Text sql, Child<Query> tree, Names<uint64_t> params = {}, bool positional = false)
        : original(std::move(sql)), original_parameters(std::move(params)), original_anonymous(positional) {
        parameters = original_parameters;
        anonymous = original_anonymous;
        query = original;
        length = query.size();
        node.reset(tree.release());
    }
    Text ToString() const override {
        if (kind != 1 || !node || anonymous != original_anonymous || parameters != original_parameters ||
            offset || query.size() != length || query != original) unsupported_tree();
        return at<Query>(node.get()).render();
    }
    std::unique_ptr<duckdb::SQLStatement> Copy() const override {
        if (!node) unsupported_tree();
        return std::make_unique<Select>(query, at<Query>(node.get()).copy(), parameters, anonymous);
    }
};

// This reader runs only for packages without an exported parser, after
// Iceblood accepted the statement. Decline unsupported syntax atomically.
// Preserve source byte ranges, including comments between tokens.
struct Unsupported {};
void require(bool ok) { if (!ok) throw Unsupported{}; }
struct Token {
    enum Kind { word, quoted, string, integer, number, symbol, parameter, end } kind;
    Text value, key;
    size_t start, stop;
    bool name() const { return kind == word || kind == quoted; }
};
std::vector<Token> tokenize(std::string_view sql) {
    std::vector<Token> tokens;
    size_t i = 0;
    auto peek = [&]() { return i < sql.size() ? sql[i] : '\0'; };
    auto digit = [&]() { return peek() >= '0' && peek() <= '9'; };
    auto digits = [&]() {
        while (digit()) {
            ++i;
            if (peek() == '_' && i + 1 < sql.size() && sql[i + 1] >= '0' && sql[i + 1] <= '9') ++i;
        }
    };
    auto letter = [&]() {
        auto c = static_cast<unsigned char>(peek());
        return c == '_' || c >= 128 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    };
    while (i < sql.size()) {
        require(tokens.size() < 65536);
        auto begin = i;
        auto c = peek();
        auto pair = sql.substr(i, 2);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
        if (pair == "--") {
            while (peek() && peek() != '\n' && peek() != '\r') ++i;
            continue;
        }
        if (pair == "/*") {
            i += 2;
            for (size_t depth = 1; depth;) {
                require(i < sql.size());
                if (sql.substr(i, 2) == "/*") { ++depth; i += 2; }
                else if (sql.substr(i, 2) == "*/") { --depth; i += 2; }
                else ++i;
            }
            continue;
        }
        if (c == '\'' || c == '"') {
            ++i;
            Text value;
            for (;;) {
                require(i < sql.size());
                auto current = sql[i++];
                if (current == c) {
                    if (peek() != c) break;
                    ++i;
                }
                value += current;
            }
            require(c == '\'' || !value.empty());
            tokens.push_back({c == '"' ? Token::quoted : Token::string, std::move(value), {}, begin, i});
            continue;
        }
        auto kind = Token::symbol;
        if (c == '?' || c == '$') {
            kind = Token::parameter;
            ++i;
            if (digit()) {
                while (digit()) ++i;
            } else if (c == '$') {
                require(letter());
                while (letter() || digit()) ++i;
            }
        } else if (letter()) {
            kind = Token::word;
            while (letter() || digit() || peek() == '$') ++i;
        } else if (digit() || (c == '.' && pair.size() == 2 && pair[1] >= '0' && pair[1] <= '9')) {
            kind = Token::integer;
            digits();
            if (peek() == '.') {
                kind = Token::number;
                ++i;
                digits();
            }
            if (peek() == 'E' || peek() == 'e') {
                kind = Token::number;
                ++i;
                if (peek() == '+' || peek() == '-') ++i;
                require(digit());
                digits();
            }
        } else {
            ++i;
            for (auto op : {"::", ":=", "=>", "!=", "<>", "<=", ">=", "==", "||", "//", "**", "->"}) {
                if (pair == op) { ++i; break; }
            }
        }
        Text value(sql.substr(begin, i - begin));
        if (kind == Token::integer || kind == Token::number)
            value.erase(std::remove(value.begin(), value.end(), '_'), value.end());
        tokens.push_back({kind, value, type_key(value), begin, i});
    }
    tokens.push_back({Token::end, {}, {}, i, i});
    return tokens;
}

struct Reader {
    std::vector<Token> tokens;
    size_t pos = 0, depth = 0, operators = 0, expanded = 0;
    Names<uint64_t> parameters;
    bool anonymous = false;

    // Number in SQL order, including subqueries and WINDOW definitions
    // read ahead of the projection. A repeated $name shares one slot.
    explicit Reader(const Text &sql) : tokens(tokenize(sql)) {
        uint64_t last = 0;
        bool named = false, positional = false;
        for (auto &t : tokens) {
            if (t.kind != Token::parameter) continue;
            bool dollar = t.value.front() == '$';
            Text id = t.value.substr(1);
            uint64_t index;
            if (id.empty()) {
                positional = anonymous = true;
                require(last < INT64_MAX);
                index = last + 1;
                id = std::to_string(index);
            } else if (id.front() >= '0' && id.front() <= '9') {
                positional = true;
                anonymous |= dollar;
                auto result = std::from_chars(id.data(), id.data() + id.size(), index);
                require(result.ec == std::errc{} && index && index <= INT64_MAX);
                id = std::to_string(index);
            } else {
                named = true;
                index = last + 1;
            }
            require(!named || !positional);
            auto entry = parameters.emplace(id, index);
            last = std::max(last, entry.first->second);
            t.value = std::move(id);
        }
    }
    void charge(size_t cost) {
        require(cost <= 65536 - expanded);
        expanded += cost;
    }
    struct Frame {
        size_t &depth;
        explicit Frame(size_t &depth) : depth(depth) { require(++depth <= 96); }
        ~Frame() { --depth; }
    };
    const Token &peek() const { return tokens[pos]; }
    const Token &next() { require(peek().kind != Token::end); return tokens[pos++]; }
    bool take(std::string_view word) {
        if (peek().key != word) return false;
        ++pos;
        return true;
    }
    void need(std::string_view word) { require(take(word)); }
    template<class T> void locate(T &node, size_t start) const {
        node.at = start;
        node.size = tokens[pos - 1].stop - start;
    }
    Text name() {
        require(peek().name());
        return next().value;
    }
    Path path() {
        Path parts{name()};
        while (peek().key == "." && tokens[pos + 1].name()) {
            next();
            parts.push_back(name());
        }
        return parts;
    }
    Path aliases() {
        need("(");
        Path result;
        do { result.push_back(name()); } while (take(","));
        need(")");
        return result;
    }
    Text alias() {
        if (take("as")) return name();
        if (!peek().name()) return {};
        static const std::unordered_set<Text> stop = {
            "select", "from", "where", "group", "having", "qualify", "window", "order", "limit", "offset",
            "fetch", "union", "except", "intersect", "join", "on", "using", "inner", "cross", "left", "right",
            "outer", "full", "anti", "semi", "natural", "positional", "asof", "nearest", "pivot", "unpivot",
            "sample", "tablesample", "at", "with", "filter", "over", "collate", "exclude", "replace", "rename",
            "asc", "desc", "nulls", "distinct", "by", "within", "export_state", "lateral", "returning"
        };
        return stop.count(peek().key) ? Text{} : name();
    }
    bool query_start() const {
        auto &key = peek().key;
        return key == "select" || key == "with" || key == "from" || key == "values";
    }
    Statement nested() {
        auto tree = query();
        need(")");
        return Statement(new Select({}, std::move(tree)));
    }
    List expressions() {
        List list;
        do { list.push_back(expr()); } while (take(","));
        return list;
    }
    std::unique_ptr<Ordering> ordering() {
        need("by");
        auto sort = std::make_unique<Ordering>();
        do {
            auto &key = sort->keys.emplace_back();
            key.item = expr();
            if (take("asc")) key.direction = 2;
            else if (take("desc")) key.direction = 3;
            if (take("nulls")) {
                if (take("first")) key.nulls = 2;
                else { need("last"); key.nulls = 3; }
            }
        } while (take(","));
        return sort;
    }
    struct Definition { Window spec; size_t cost; };
    Names<Definition> windows;
    bool in_window = false;

    uint8_t edge(uint8_t unit, Expr &offset) {
        if (take("unbounded")) {
            if (take("preceding")) return 1;
            need("following");
            return 2;
        }
        if (take("current")) {
            need("row");
            return unit;
        }
        offset = expr(5);
        uint8_t before = unit == 4 ? 5 : unit == 3 ? 7 : 10;
        if (take("preceding")) return before;
        need("following");
        return before + 1;
    }
    Window definition() {
        require(!in_window);
        in_window = true;
        Window w;
        bool parens = take("(");
        auto &key = peek().key;
        if (!parens || (peek().name() && key != "partition" && key != "order" && key != "rows" &&
                        key != "range" && key != "groups")) {
            auto it = windows.find(name());
            require(it != windows.end());
            charge(it->second.cost);
            w = it->second.spec;
            if (!parens) {
                in_window = false;
                return w;
            }
            require(w.start == 1 && w.end == 3 && !w.exclude);
        }
        if (take("partition")) {
            require(w.partitions.empty());
            need("by");
            w.partitions = expressions();
        }
        if (take("order")) {
            require(w.orders.empty());
            w.orders = std::move(ordering()->keys);
        }
        if (peek().key == "rows" || peek().key == "range" || peek().key == "groups") {
            auto &kind = next().key;
            uint8_t unit = kind == "rows" ? 4 : kind == "range" ? 3 : 9;
            bool between = take("between");
            w.start = edge(unit, w.low);
            require(w.start != 2);
            w.end = unit;
            if (between) {
                need("and");
                w.end = edge(unit, w.high);
                require(w.end != 1);
            }
            uint8_t before = unit == 4 ? 5 : unit == 3 ? 7 : 10;
            require(!(w.start == unit && w.end == before) &&
                    !(w.start == before + 1 && (w.end == unit || w.end == before)));
            if (take("exclude")) {
                if (take("current")) { need("row"); w.exclude = 1; }
                else if (take("group")) w.exclude = 2;
                else if (take("ties")) w.exclude = 3;
                else { need("no"); need("others"); }
            }
        }
        need(")");
        in_window = false;
        return w;
    }
    // Resolve references in the SELECT list before consuming that list.
    // Keep the scope through QUALIFY and ORDER BY, but not nested queries.
    std::pair<size_t, size_t> definitions() {
        windows.clear();
        size_t level = 0;
        for (size_t i = pos; i + 2 < tokens.size(); ++i) {
            auto &key = tokens[i].key;
            if (key == "(" || key == "[" || key == "{") ++level;
            else if (key == ")" || key == "]" || key == "}") {
                if (!level) break;
                --level;
            } else if (!level) {
                if (key == "union" || key == "intersect" || key == "except" || key == ";") break;
                if (key != "window" || !tokens[i + 1].name() || tokens[i + 2].key != "as") continue;
                auto saved = pos;
                pos = i + 1;
                do {
                    auto id = name();
                    need("as");
                    auto begin = pos, copies = expanded;
                    auto spec = definition();
                    auto cost = pos - begin + expanded - copies;
                    require(windows.emplace(id, Definition{std::move(spec), cost}).second);
                } while (take(","));
                auto end = pos;
                pos = saved;
                return {i, end};
            }
        }
        return {tokens.size(), tokens.size()};
    }
    Expr call(Path names, bool table = false) {
        auto fn = std::make_unique<Call>(std::move(names));
        bool nulls_given = false, ignore_nulls = false;
        if (!table && !take("all")) fn->distinct = take("distinct");
        if (!take(")")) {
            do {
                Text label;
                if (peek().name() && (tokens[pos + 1].key == ":=" || tokens[pos + 1].key == "=>")) {
                    label = name();
                    next();
                }
                auto value = expr();
                value->alias = label;
                fn->arguments.push_back({std::move(label), std::move(value)});
            } while (take(","));
            if (!table && take("order")) fn->order = ordering();
            if (!table && (peek().key == "ignore" || peek().key == "respect")) {
                nulls_given = true;
                ignore_nulls = next().key == "ignore";
                need("nulls");
            }
            need(")");
        }
        if (!table && take("filter")) {
            need("(");
            take("where");
            fn->filter = expr();
            need(")");
        }
        if (!table && !fn->distinct && fn->arguments.size() == 1 && fn->arguments[0].item->kind == 11 &&
            fn->arguments[0].item->render() == "*" && fn->arguments[0].name.empty() &&
            static_cast<Ordering &>(*fn->order).keys.empty()) fn->arguments.clear();
        if (!table && take("over")) {
            auto w = std::make_unique<Window>(definition());
            w->path = std::move(fn->path);
            auto &id = w->path.back();
            if (id == "first" || id == "last") id += "_value";
            w->type = Window::operation(id);
            w->arguments = std::move(fn->arguments);
            w->distinct = fn->distinct;
            w->filter = std::move(fn->filter);
            w->argument_order = std::move(static_cast<Ordering &>(*fn->order).keys);
            w->nulls_given = nulls_given;
            w->ignore_nulls = ignore_nulls;
            return w;
        }
        require(!nulls_given);
        if (!table && fn->path.size() == 1) {
            auto &id = fn->path.back();
            bool grouping = id == "grouping" || id == "grouping_id";
            if (grouping || id == "coalesce" || id == "try") {
                require(!(fn->distinct || fn->filter) && fn->order->render().empty() &&
                        (grouping || !fn->arguments.empty()) && (id != "try" || fn->arguments.size() == 1));
                auto operation = std::make_unique<Operation>(grouping ? 102 : id == "try" ? 158 : 152);
                for (auto &arg : fn->arguments) {
                    require(arg.name.empty());
                    operation->children.push_back(std::move(arg.item));
                }
                return operation;
            }
            if (id == "count" && fn->arguments.empty()) id = "count_star";
        }
        return fn;
    }
    Expr target() {
        auto start = peek().start;
        auto simple = peek().kind == Token::word;
        auto result = std::make_unique<TypeName>(path());
        if (simple && result->path.size() == 1) {
            static const std::unordered_map<Text, Text> canonical = {
                {"int", "INTEGER"}, {"int4", "INTEGER"}, {"integer", "INTEGER"}, {"smallint", "SMALLINT"},
                {"tinyint", "TINYINT"}, {"bigint", "BIGINT"}, {"int8", "BIGINT"}, {"hugeint", "HUGEINT"},
                {"bool", "BOOLEAN"}, {"boolean", "BOOLEAN"}, {"real", "FLOAT"}, {"float", "FLOAT"},
                {"double", "DOUBLE"}, {"varchar", "VARCHAR"}, {"decimal", "DECIMAL"}, {"numeric", "DECIMAL"}
            };
            auto found = canonical.find(type_key(result->path[0]));
            if (found != canonical.end()) result->path[0] = found->second;
        }
        if (take("(")) {
            do {
                require(peek().kind == Token::integer);
                auto &value = next();
                auto literal = std::make_unique<Literal>(3, value.value);
                locate(*literal, value.start);
                result->args.push_back(std::move(literal));
            } while (take(","));
            need(")");
        }
        locate(*result, start);
        return result;
    }
    Expr unary(uint8_t type, Expr item) {
        auto op = std::make_unique<Operation>(type);
        op->children.push_back(std::move(item));
        return op;
    }
    Expr arithmetic(Text symbol, Expr lhs, Expr rhs = {}) {
        auto fn = std::make_unique<Call>(Path{std::move(symbol)});
        fn->op = true;
        fn->arguments.push_back({{}, std::move(lhs)});
        if (rhs) fn->arguments.push_back({{}, std::move(rhs)});
        return fn;
    }
    Expr atom() {
        if (peek().kind == Token::parameter) return std::make_unique<Parameter>(next().value);
        if (take("null")) return std::make_unique<Literal>(1, "");
        if (take("true")) return std::make_unique<Literal>(2, "true");
        if (take("false")) return std::make_unique<Literal>(2, "false");
        if (peek().kind == Token::string) return std::make_unique<Literal>(5, next().value);
        bool negative = take("-");
        if (peek().kind == Token::integer || peek().kind == Token::number) {
            auto &token = next();
            return std::make_unique<Literal>(token.kind == Token::integer ? 3 : 4, (negative ? "-" : "") + token.value);
        }
        if (negative || take("+")) return arithmetic(negative ? "-" : "+", expr(9));
        if (take("not")) return unary(13, expr(3));
        if (take("*")) return std::make_unique<Star>();
        if (peek().key == "lambda" && tokens[pos + 1].name() &&
            (tokens[pos + 2].key == "," || tokens[pos + 2].key == ":")) {
            next();
            auto row = std::make_unique<Call>(Path{"row"});
            do { row->arguments.push_back({{}, std::make_unique<Column>(Path{name()})}); } while (take(","));
            need(":");
            Expr args;
            if (row->arguments.size() == 1) args = std::move(row->arguments[0].item);
            else args = std::move(row);
            return std::make_unique<Lambda>(2, std::move(args), expr());
        }
        if (take("(")) {
            if (query_start()) return std::make_unique<Subquery>(nested(), 1);
            auto value = expr();
            if (take(",")) {
                auto row = std::make_unique<Call>(Path{"row"});
                row->arguments.push_back({{}, std::move(value)});
                do { row->arguments.push_back({{}, expr()}); } while (take(","));
                value = std::move(row);
            }
            need(")");
            return value;
        }
        if (take("exists")) {
            need("(");
            return std::make_unique<Subquery>(nested(), 2);
        }
        if (take("[")) {
            auto list = std::make_unique<Call>(Path{"list_value"});
            if (!take("]")) {
                do { list->arguments.push_back({{}, expr()}); } while (take(","));
                need("]");
            }
            return list;
        }
        if (take("{")) {
            auto fields = std::make_unique<Call>(Path{"struct_pack"});
            if (!take("}")) {
                do {
                    auto key = peek().kind == Token::string ? next().value : name();
                    need(":");
                    auto value = expr();
                    value->alias = key;
                    fields->arguments.push_back({std::move(key), std::move(value)});
                } while (take(","));
                need("}");
            }
            return fields;
        }
        if (peek().key == "map" && tokens[pos + 1].key == "{") {
            pos += 2;
            auto keys = std::make_unique<Call>(Path{"list_value"});
            auto values = std::make_unique<Call>(Path{"list_value"});
            if (!take("}")) {
                do {
                    keys->arguments.push_back({{}, expr()});
                    need(":");
                    values->arguments.push_back({{}, expr()});
                } while (take(","));
                need("}");
            }
            auto map = std::make_unique<Call>(Path{"map"});
            map->arguments.push_back({{}, std::move(keys)});
            map->arguments.push_back({{}, std::move(values)});
            return map;
        }
        if (take("case")) {
            auto result = std::make_unique<Case>();
            auto begin = pos, copies = expanded;
            Expr base;
            if (peek().key != "when") base = expr();
            auto cost = pos - begin + expanded - copies;
            need("when");
            do {
                auto condition = expr();
                if (base) {
                    charge(cost);
                    condition = std::make_unique<Comparison>(25, base, std::move(condition));
                }
                need("then");
                result->branches.push_back({std::move(condition), expr()});
            } while (take("when"));
            if (take("else")) result->fallback = expr();
            else result->fallback = std::make_unique<Literal>(1, "");
            need("end");
            return result;
        }
        if (peek().key == "cast" || peek().key == "try_cast") {
            bool attempt = next().key == "try_cast";
            need("(");
            auto item = expr();
            need("as");
            auto type = target();
            need(")");
            return std::make_unique<Conversion>(std::move(item), std::move(type), attempt);
        }
        if ((peek().key == "date" || peek().key == "timestamp" || peek().key == "time") &&
            tokens[pos + 1].kind == Token::string) {
            auto type = target();
            return std::make_unique<Conversion>(std::make_unique<Literal>(5, next().value), std::move(type), false);
        }
        require(!query_start() && peek().key != "where" && peek().key != "as");
        auto parts = path();
        if (take("(")) return call(std::move(parts));
        if (parts.size() == 1 && take(".")) {
            need("*");
            return std::make_unique<Star>(parts.front());
        }
        return std::make_unique<Column>(std::move(parts));
    }
    static unsigned precedence(const Text &op) {
        if (op == "or") return 1;
        if (op == "and") return 2;
        if (op == "is" || op == "=" || op == "==" || op == "!=" || op == "<>" ||
            op == "<" || op == ">" || op == "<=" || op == ">=") return 3;
        if (op == "between" || op == "in" || op == "not" || op == "like" || op == "ilike") return 4;
        if (op == "||") return 5;
        if (op == "+" || op == "-") return 6;
        if (op == "*" || op == "/" || op == "%" || op == "//") return 7;
        if (op == "^" || op == "**") return 8;
        if (op == "::" || op == "[" || op == ".") return 10;
        if (op == "->") return 1;
        return 0;
    }
    Expr predicate(Expr left, size_t start) {
        bool negated = take("not");
        auto &op = next().key;
        Expr node;
        if (op == "between") {
            auto test = std::make_unique<Between>();
            test->item = std::move(left);
            test->low = expr(5);
            need("and");
            test->high = expr(5);
            node = std::move(test);
        } else if (op == "in") {
            need("(");
            if (query_start()) node = std::make_unique<Subquery>(nested(), 4, std::move(left));
            else {
                auto items = std::make_unique<Operation>(35);
                items->children.push_back(std::move(left));
                do { items->children.push_back(expr()); } while (take(","));
                need(")");
                node = std::move(items);
            }
        } else {
            require(op == "like" || op == "ilike");
            return arithmetic(Text(negated ? "!~~" : "~~") + (op == "ilike" ? "*" : ""), std::move(left), expr(5));
        }
        if (negated) {
            locate(*node, start);
            return unary(13, std::move(node));
        }
        return node;
    }
    Expr expr(unsigned minimum = 1) {
        Frame frame(depth);
        auto start = peek().start;
        auto left = atom();
        locate(*left, start);
        while (precedence(peek().key) >= minimum) {
            // Left-associative chains add tree depth without recursive calls.
            require(++operators <= 512);
            auto &op = peek().key;
            auto level = precedence(op);
            auto where = peek().start;
            if (level == 4) left = predicate(std::move(left), start);
            else if (take("::")) left = std::make_unique<Conversion>(std::move(left), target(), false);
            else if (take("->")) left = std::make_unique<Lambda>(1, std::move(left), expr());
            else if (take(".")) {
                auto item = std::make_unique<Operation>(155);
                item->children.push_back(std::move(left));
                item->children.push_back(std::make_unique<Literal>(5, name()));
                left = std::move(item);
            } else if (take("[")) {
                auto item = std::make_unique<Operation>(153);
                item->children.push_back(std::move(left));
                if (peek().key == ":") item->children.push_back(std::make_unique<Call>(Path{"list_value"}));
                else item->children.push_back(expr());
                if (take(":")) {
                    item->type = 154;
                    if (peek().key == "]" || (peek().key == "-" && tokens[pos + 1].key == ":")) {
                        take("-");
                        item->children.push_back(std::make_unique<Call>(Path{"list_value"}));
                    } else item->children.push_back(expr());
                    if (take(":")) item->children.push_back(expr());
                }
                need("]");
                left = std::move(item);
            } else if (take("is")) {
                auto negate = take("not");
                if (take("null")) left = unary(negate ? 15 : 14, std::move(left));
                else {
                    need("distinct");
                    need("from");
                    left = std::make_unique<Comparison>(negate ? 40 : 37, std::move(left), expr(4));
                }
            } else if (level <= 2) {
                auto terms = std::make_unique<Operation>(level == 1 ? 51 : 50);
                terms->children.push_back(std::move(left));
                while (take(op)) terms->children.push_back(expr(level + 1));
                left = std::move(terms);
            } else {
                next();
                auto right = expr(level + 1);
                if (level == 3) {
                    auto type = op == "=" || op == "==" ? 25 : op == "!=" || op == "<>" ? 26 :
                                op == "<" ? 27 : op == ">" ? 28 : op == "<=" ? 29 : 30;
                    left = std::make_unique<Comparison>(type, std::move(left), std::move(right));
                } else left = arithmetic(op, std::move(left), std::move(right));
            }
            locate(*left, level == 10 || op == "is" || (level == 4 && op != "not") ? where : start);
        }
        return left;
    }
    Child<Source> table() {
        auto start = peek().start;
        Child<Source> source;
        bool lateral = take("lateral");
        if (take("(")) source = std::make_unique<Derived>(nested());
        else {
            auto parts = path();
            if (take("(")) {
                auto fn = std::make_unique<TableCall>(call(std::move(parts), true));
                if (take("with")) { need("ordinality"); fn->ordinality = true; }
                source = std::move(fn);
            } else source = std::make_unique<Relation>(std::move(parts));
        }
        require(!lateral || source->kind == 2 || source->kind == 5);
        source->alias = alias();
        if (!source->alias.empty() && peek().key == "(") source->aliases = aliases();
        locate(*source, start);
        return source;
    }
    Child<Source> sources(bool comma = true) {
        auto left = table();
        for (;;) {
            auto start = peek().start;
            auto join = std::make_unique<Join>();
            if (comma && take(",")) {
                join->ref = 2;
                join->implicit = true;
            } else {
                if (take("asof")) join->ref = 4;
                else if (take("natural")) join->ref = 1;
                if (!join->ref && take("cross")) join->ref = 2;
                else if (!join->ref && take("positional")) join->ref = 3;
                else if (take("left")) join->type = 1;
                else if (take("right")) join->type = 2;
                else if (take("full")) join->type = 4;
                else if (take("semi")) join->type = 5;
                else if (take("anti")) join->type = 6;
                else if (!take("inner") && peek().key != "join") { require(!join->ref); return left; }
                if (join->type == 1 || join->type == 2 || join->type == 4) take("outer");
                need("join");
            }
            require(++operators <= 512);
            join->left = std::move(left);
            join->right = join->implicit ? sources(false) : table();
            if (join->ref == 0 || join->ref == 4) {
                if (take("on")) join->condition = expr();
                else { need("using"); join->using_columns = aliases(); }
            }
            locate(*join, start);
            left = std::move(join);
        }
    }
    using Group = std::set<uint64_t>;
    using Sets = std::vector<Group>;
    using GroupIds = std::unordered_map<Text, uint64_t>;
    void add_group(Expr item, Group &group, List &groups, GroupIds &ids) {
        if (item->kind == 9) {
            auto &fn = static_cast<Call &>(*item);
            if (fn.path == Path{"row"}) {
                require(!fn.distinct && !fn.filter && fn.order->render().empty());
                for (auto &arg : fn.arguments) {
                    require(arg.name.empty());
                    add_group(std::move(arg.item), group, groups, ids);
                }
                return;
            }
        }
        auto index = ids.emplace(item->render(), groups.size());
        if (index.second) groups.push_back(std::move(item));
        group.insert(index.first->second);
    }
    Sets grouping_item(List &groups, GroupIds &ids) {
        Frame frame(depth);
        Sets result;
        if (peek().key == "grouping" && tokens[pos + 1].key == "sets") {
            pos += 2;
            need("(");
            do {
                auto child = grouping_item(groups, ids);
                for (auto &set : child) result.push_back(std::move(set));
            } while (take(","));
            need(")");
        } else if ((peek().key == "rollup" || peek().key == "cube") && tokens[pos + 1].key == "(") {
            bool cube = next().key == "cube";
            need("(");
            Sets items;
            do { add_group(expr(), items.emplace_back(), groups, ids); } while (take(","));
            need(")");
            if (cube) {
                require(items.size() < 16);
                auto enumerate = [&](auto &self, Group current, size_t start) -> void {
                    charge(1 + current.size());
                    result.push_back(current);
                    for (size_t i = start; i < items.size(); ++i) {
                        auto next = current;
                        next.insert(items[i].begin(), items[i].end());
                        self(self, std::move(next), i + 1);
                    }
                };
                enumerate(enumerate, {}, 0);
            } else {
                Group prefix;
                result.emplace_back();
                for (auto &item : items) {
                    prefix.insert(item.begin(), item.end());
                    charge(1 + prefix.size());
                    result.push_back(prefix);
                }
            }
        } else if (peek().key == "(" && tokens[pos + 1].key == ")") {
            pos += 2;
            result.emplace_back();
        } else add_group(expr(), result.emplace_back(), groups, ids);
        return result;
    }
    void grouping(Projection &select) {
        GroupIds ids;
        do {
            auto items = grouping_item(select.groups, ids);
            if (select.sets.empty()) select.sets = std::move(items);
            else if (items.size() == 1) {
                for (auto &set : select.sets) {
                    charge(items[0].size());
                    set.insert(items[0].begin(), items[0].end());
                }
            } else {
                Sets combined;
                for (auto &set : select.sets) for (auto &item : items) {
                    charge(1 + set.size() + item.size());
                    combined.push_back(set);
                    combined.back().insert(item.begin(), item.end());
                }
                select.sets = std::move(combined);
            }
        } while (take(","));
    }
    Child<Query> projection() {
        auto clause = definitions();
        auto select = std::make_unique<Projection>();
        if (take("values")) {
            auto rows = std::make_unique<Rows>();
            do {
                need("(");
                rows->rows.push_back(expressions());
                need(")");
            } while (take(","));
            select->from = std::move(rows);
            select->columns.push_back(std::make_unique<Star>());
            return select;
        }
        bool first = take("from");
        if (first) select->from = sources();
        if (take("select")) {
            if (take("distinct")) {
                auto distinct = std::make_unique<Distinct>();
                if (take("on")) {
                    need("(");
                    distinct->on = expressions();
                    need(")");
                }
                select->modifiers.push_back(std::move(distinct));
            } else take("all");
            do {
                auto column = expr();
                column->alias = alias();
                select->columns.push_back(std::move(column));
            } while (take(","));
            if (!first && take("from")) select->from = sources();
        } else {
            require(first);
            select->columns.push_back(std::make_unique<Star>());
        }
        if (take("where")) select->where = expr();
        if (take("group")) {
            need("by");
            if (take("all")) select->aggregate = 2;
            else grouping(*select);
        }
        if (take("having")) select->having = expr();
        if (pos == clause.first) pos = clause.second;
        if (take("qualify")) select->qualify = expr();
        return select;
    }
    Child<Query> operand() {
        if (!take("(")) return projection();
        auto node = query();
        need(")");
        return node;
    }
    Child<Query> set_chain(bool intersect = false) {
        Child<Query> left = intersect ? operand() : set_chain(true);
        Compound *chain = nullptr;
        while (intersect ? peek().key == "intersect" : (peek().key == "union" || peek().key == "except")) {
            require(++operators <= 512);
            auto &op = next().key;
            bool all = take("all");
            if (!all) take("distinct");
            uint8_t type = intersect ? 3 : op == "except" ? 2 : 1;
            if (type == 1 && take("by")) { need("name"); type = 4; }
            if (!chain || chain->operation != type || chain->all != all || (type != 1 && type != 4)) {
                auto next = std::make_unique<Compound>();
                next->operation = type;
                next->all = all;
                next->children.push_back(std::move(left));
                chain = next.get();
                left = std::move(next);
            }
            chain->children.push_back(intersect ? operand() : set_chain(true));
        }
        return left;
    }
    void recursive_cte(const Text &name, Cte &cte) {
        if (cte.query->kind != 2) return;
        auto &compound = static_cast<Compound &>(*cte.query);
        if (compound.operation != 1) return;
        require(compound.modifiers.empty() && compound.children.size() >= 2);
        auto result = std::make_unique<Recursive>(name, cte.aliases, compound.all);
        result->ctes = std::move(compound.ctes);
        result->index = std::move(compound.index);
        result->step = std::move(compound.children.back());
        compound.children.pop_back();
        if (compound.children.size() == 1) result->seed = std::move(compound.children.front());
        else result->seed = std::move(cte.query);
        cte.query = std::move(result);
    }
    Child<Query> query() {
        Frame frame(depth);
        auto outer = std::move(windows);
        std::vector<std::pair<Text, Child<Cte>>> ctes;
        if (take("with")) {
            bool recursive = take("recursive");
            do {
                auto id = name();
                auto item = std::make_unique<Cte>();
                if (peek().key == "(") item->aliases = aliases();
                need("as");
                if (take("materialized")) item->materialized = 2;
                else if (take("not")) { need("materialized"); item->materialized = 3; }
                need("(");
                item->query = query();
                need(")");
                if (recursive) recursive_cte(id, *item);
                ctes.emplace_back(std::move(id), std::move(item));
            } while (take(","));
        }
        auto tree = set_chain();
        if (!ctes.empty()) {
            require(tree->ctes.empty());
            tree->ctes = std::move(ctes);
            for (size_t i = 0; i < tree->ctes.size(); ++i) require(tree->index.emplace(tree->ctes[i].first, i).second);
        }
        if (take("order")) tree->modifiers.push_back(ordering());
        if (peek().key == "limit" || peek().key == "offset") {
            auto bounds = std::make_unique<Limit>();
            if (take("limit")) bounds->limit = expr();
            if (take("offset")) bounds->offset = expr();
            tree->modifiers.push_back(std::move(bounds));
        }
        windows = std::move(outer);
        return tree;
    }
};
}

// bind_replace can wrap its table call in SELECTs, e.g. to exclude
// indicator columns. The table binder accepts child aliases as option
// names, but FunctionArgument::ToString prints only the argument name.
// Fill that field on the owned tree before asking the package to render it.
void name_table_arguments(void *reference) {
    auto *source = static_cast<Source *>(reference);
    while (source && source->kind == 2) {
        auto &stmt = at<Derived>(source).query;
        if (!stmt || stmt->kind != 1) return;
        auto *node = at<duckdb::SelectStatement>(stmt.get()).node.get();
        if (!node || at<Query>(node).kind != 1) return;
        source = at<Projection>(node).from.get();
    }
    if (!source || source->kind != 5) return;
    auto &call = at<TableCall>(source).call;
    if (!call || call->type != 140 || call->kind != 9) return;
    for (auto &arg : at<Call>(call.get()).arguments) {
        if (!arg.item) throw std::runtime_error("missing C++ replacement argument");
        if (arg.item->type == 75 && arg.item->kind == 7 && at<Literal>(arg.item.get()).tag == 8)
            throw std::runtime_error("cannot render a C++ POINTER argument");
        // Equality has its own name binding rule: (column = value).
        if (!arg.name.empty() || arg.item->type == 25 || arg.item->alias.empty()) continue;
        if (arg.item->alias.find('\0') != Text::npos) throw std::runtime_error("invalid C++ replacement argument name");
        arg.name = arg.item->alias;
    }
}

std::optional<std::string> parsed_expression_name(const std::string &sql) {
    if (sql.size() >= UINT32_MAX || sql.find('\0') != sql.npos) return {};
    try {
        Reader reader(sql);
        auto item = reader.expr();
        if (reader.peek().kind != Token::end) return {};
        return item->name();
    } catch (const Unsupported &) {
        return {};
    }
}

std::unique_ptr<duckdb::SQLStatement> select_statement(const std::string &sql) {
    if (sql.size() >= UINT32_MAX || sql.find('\0') != sql.npos) return {};
    try {
        Reader reader(sql);
        auto tree = reader.query();
        reader.take(";");
        if (reader.peek().kind != Token::end) return {};
        return std::make_unique<Select>(sql, std::move(tree), std::move(reader.parameters), reader.anonymous);
    } catch (const Unsupported &) {
        return {};
    }
}

std::unique_ptr<void, Destroy> simple_select(const std::string &sql) {
    return Owner(select_statement(sql).release());
}
}
