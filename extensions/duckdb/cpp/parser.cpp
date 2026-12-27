#include "parser.hpp"
#include "aliases.hpp"
#include "statements.hpp"
#include <array>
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
        return " ORDER BY " + joined(keys, [](const Ordering::Key &k) {
            if (!k.direction || k.direction > 3 || !k.nulls || k.nulls > 3) unsupported_tree();
            return expression(k.item) + (k.direction == 2 ? " ASC" : k.direction == 3 ? " DESC" : "") +
                   (k.nulls == 2 ? " NULLS FIRST" : k.nulls == 3 ? " NULLS LAST" : "");
        });
    }
    if (kind != 3) unsupported_tree();
    auto &on = static_cast<const Distinct &>(*this).on;
    return on.empty() ? "DISTINCT " : "DISTINCT ON (" + joined(on, expression) + ") ";
}

struct Call : Expression<Call> {
    struct Argument { Text name; Expr item; };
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
            return "(" + (arguments.size() == 2 ? expression(arguments.front().item) + " " : "") +
                   path[0] + " " + expression(arguments.back().item) + ")";
        }
        auto args = joined(arguments, [](const Argument &arg) {
            return (arg.name.empty() ? "" : escaped(arg.name, '"') + " := ") + expression(arg.item);
        });
        return qualified(path) + "(" + (distinct ? "DISTINCT " : "") + args + sort + ")" +
               (filter ? " FILTER (WHERE " + expression(filter) + ")" : "");
    }
};
static_assert(sizeof(Call::Argument) == 40 && sizeof(Call) == 176 && sizeof(Star) == 272);
static_assert(sizeof(Ordering::Key) == 16 && sizeof(Ordering) == 40 && sizeof(Limit) == 40);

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
        if (children.empty()) unsupported_tree();
        if (kind == 6 && (type == 50 || type == 51) && children.size() >= 2)
            return "(" + joined(children, expression, type == 50 ? " AND " : " OR ") + ")";
        if (kind != 10) unsupported_tree();
        if (type == 152) return "COALESCE(" + joined(children, expression) + ")";
        auto first = expression(children.front());
        if (type == 153 && children.size() == 2) return "(" + first + ")[" + expression(children.back()) + "]";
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
        Text out = "CASE";
        for (auto &b : branches) out += " WHEN " + expression(b.condition) + " THEN " + expression(b.result);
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
        if (!left || !right || !type || type > 6 || (ref != 0 && ref != 2) || !duplicate.empty() || flipped ||
            ranking || count != 1 || order != 2 || approximate || !suffix(3).empty()) unsupported_tree();
        auto lhs = left->render(), rhs = right->render();
        if (ref == 2) {
            if (type != 3 || condition || !using_columns.empty()) unsupported_tree();
            return lhs + (implicit ? ", " : " CROSS JOIN ") + rhs;
        }
        if (implicit || bool(condition) != using_columns.empty()) unsupported_tree();
        return lhs + " " + types[type] + " JOIN " + rhs +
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

    Text prefix() const {
        if (index.size() != ctes.size()) unsupported_tree();
        if (ctes.empty()) return {};
        return "WITH " + joined(ctes, [&](const auto &entry) {
            auto &cte = entry.second;
            auto i = index.find(entry.first);
            if (i == index.end() || i->second >= ctes.size() || &ctes[i->second] != &entry || !cte ||
                !cte->query || cte->trigger || !cte->keys.empty() || !cte->payload.empty() ||
                !cte->materialized || cte->materialized > 3) unsupported_tree();
            return escaped(entry.first, '"') + (cte->aliases.empty() ? "" : names(cte->aliases)) + " AS " +
                   (cte->materialized == 2 ? "MATERIALIZED " : cte->materialized == 3 ? "NOT MATERIALIZED " : "") +
                   "(" + cte->query->render() + ")";
        }) + " ";
    }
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
            if (aggregate || sets.size() != 1 || sets[0].size() != groups.size() ||
                (!groups.empty() && *sets[0].rbegin() >= groups.size())) unsupported_tree();
            out += groups.empty() ? " GROUP BY ()" : " GROUP BY " + joined(groups, expression);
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
        if (kind != 2 || children.size() < 2 || (operation != 1 && operation != 4)) unsupported_tree();
        Text separator = Text(" UNION ") + (all ? "ALL " : "") + (operation == 4 ? "BY NAME " : "");
        return prefix() + joined(children, [](const Child<Query> &q) {
            if (!q) unsupported_tree();
            return "(" + q->render() + ")";
        }, separator.c_str()) + suffix();
    }
    std::unique_ptr<Query> copy() const override { return std::make_unique<Compound>(*this); }
};
static_assert(sizeof(Query) == 120 && sizeof(Projection) == 240 && sizeof(Compound) == 152 && sizeof(Cte) == 88);

struct Select : duckdb::SelectStatement {
    Text original;
    explicit Select(Text sql, Child<Query> tree) : original(std::move(sql)) {
        query = original;
        length = query.size();
        node.reset(tree.release());
    }
    Text ToString() const override {
        if (kind != 1 || !node || anonymous || !parameters.empty() || offset || query.size() != length ||
            query != original) unsupported_tree();
        return at<Query>(node.get()).render();
    }
    std::unique_ptr<duckdb::SQLStatement> Copy() const override {
        if (!node) unsupported_tree();
        return std::make_unique<Select>(query, at<Query>(node.get()).copy());
    }
};

// This reader runs only for packages without an exported parser, after
// Iceblood accepted the statement. Decline unsupported syntax atomically.
// Preserve source byte ranges, including comments between tokens.
struct Unsupported {};
void require(bool ok) { if (!ok) throw Unsupported{}; }
struct Token {
    enum Kind { word, quoted, string, integer, number, symbol, end } kind;
    Text value, key;
    size_t start, stop;
    bool name() const { return kind == word || kind == quoted; }
};
std::vector<Token> tokenize(std::string_view sql) {
    std::vector<Token> tokens;
    size_t i = 0;
    auto peek = [&]() { return i < sql.size() ? sql[i] : '\0'; };
    auto digit = [&]() { return peek() >= '0' && peek() <= '9'; };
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
        if (letter()) {
            kind = Token::word;
            while (letter() || digit() || peek() == '$') ++i;
        } else if (digit() || (c == '.' && pair.size() == 2 && pair[1] >= '0' && pair[1] <= '9')) {
            kind = Token::integer;
            while (digit()) ++i;
            if (peek() == '.') {
                kind = Token::number;
                ++i;
                while (digit()) ++i;
            }
            if (peek() == 'E' || peek() == 'e') {
                kind = Token::number;
                ++i;
                if (peek() == '+' || peek() == '-') ++i;
                require(digit());
                while (digit()) ++i;
            }
        } else {
            ++i;
            for (auto op : {"::", ":=", "=>", "!=", "<>", "<=", ">=", "==", "||", "//", "**", "->"}) {
                if (pair == op) { ++i; break; }
            }
        }
        Text value(sql.substr(begin, i - begin));
        tokens.push_back({kind, value, type_key(value), begin, i});
    }
    tokens.push_back({Token::end, {}, {}, i, i});
    return tokens;
}

struct Reader {
    std::vector<Token> tokens;
    size_t pos = 0, depth = 0, operators = 0;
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
    Expr call(Path names, bool table = false) {
        auto fn = std::make_unique<Call>(std::move(names));
        if (!table) fn->distinct = take("distinct");
        if (!take(")")) {
            do {
                Text label;
                if (peek().name() && (tokens[pos + 1].key == ":=" || tokens[pos + 1].key == "=>")) {
                    label = name();
                    next();
                }
                fn->arguments.push_back({std::move(label), expr()});
            } while (take(","));
            if (!table && take("order")) fn->order = ordering();
            need(")");
        }
        if (!table && take("filter")) {
            need("(");
            take("where");
            fn->filter = expr();
            need(")");
        }
        if (!table && fn->path.size() == 1) {
            auto &id = fn->path.back();
            if (id == "coalesce" || id == "try") {
                require(!(fn->distinct || fn->filter) && fn->order->render().empty() && !fn->arguments.empty() &&
                        (id != "try" || fn->arguments.size() == 1));
                auto operation = std::make_unique<Operation>(id == "try" ? 158 : 152);
                for (auto &arg : fn->arguments) {
                    require(arg.name.empty());
                    operation->children.push_back(std::move(arg.item));
                }
                return operation;
            }
            if (id == "count" && fn->arguments.size() == 1 && fn->arguments[0].item->kind == 11 &&
                fn->arguments[0].item->render() == "*" && fn->arguments[0].name.empty()) {
                id = "count_star";
                fn->arguments.clear();
            }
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
        if (take("(")) {
            if (query_start()) return std::make_unique<Subquery>(nested(), 1);
            auto value = expr();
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
        if (take("case")) {
            auto result = std::make_unique<Case>();
            need("when");
            do {
                auto condition = expr();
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
        if (op == "::" || op == "[") return 10;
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
            else if (take("[")) {
                auto item = std::make_unique<Operation>(153);
                item->children.push_back(std::move(left));
                item->children.push_back(expr());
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
        if (take("(")) source = std::make_unique<Derived>(nested());
        else {
            auto parts = path();
            if (take("(")) {
                auto fn = std::make_unique<TableCall>(call(std::move(parts), true));
                if (take("with")) { need("ordinality"); fn->ordinality = true; }
                source = std::move(fn);
            } else source = std::make_unique<Relation>(std::move(parts));
        }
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
                if (take("cross")) join->ref = 2;
                else if (take("left")) join->type = 1;
                else if (take("right")) join->type = 2;
                else if (take("full")) join->type = 4;
                else if (take("semi")) join->type = 5;
                else if (take("anti")) join->type = 6;
                else if (!take("inner") && peek().key != "join") return left;
                if (join->type == 1 || join->type == 2 || join->type == 4) take("outer");
                need("join");
            }
            require(++operators <= 512);
            join->left = std::move(left);
            join->right = join->implicit ? sources(false) : table();
            if (join->ref == 0) {
                if (take("on")) join->condition = expr();
                else { need("using"); join->using_columns = aliases(); }
            }
            locate(*join, start);
            left = std::move(join);
        }
    }
    Child<Query> projection() {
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
            else {
                auto &set = select->sets.emplace_back();
                if (peek().key == "(" && tokens[pos + 1].key == ")") pos += 2;
                else {
                    select->groups = expressions();
                    for (size_t i = 0; i < select->groups.size(); ++i) set.insert(i);
                }
            }
        }
        if (take("having")) select->having = expr();
        if (take("qualify")) select->qualify = expr();
        return select;
    }
    Child<Query> query() {
        Frame frame(depth);
        std::vector<std::pair<Text, Child<Cte>>> ctes;
        if (take("with")) {
            require(peek().key != "recursive");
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
                ctes.emplace_back(std::move(id), std::move(item));
            } while (take(","));
        }
        auto tree = projection();
        if (peek().key == "union") {
            auto compound = std::make_unique<Compound>();
            compound->children.push_back(std::move(tree));
            while (take("union")) {
                bool all = take("all");
                if (!all) take("distinct");
                bool by_name = take("by");
                if (by_name) need("name");
                if (compound->children.size() == 1) {
                    compound->all = all;
                    compound->operation = by_name ? 4 : 1;
                } else require(compound->all == all && (compound->operation == 4) == by_name);
                compound->children.push_back(projection());
            }
            tree = std::move(compound);
        }
        tree->ctes = std::move(ctes);
        for (size_t i = 0; i < tree->ctes.size(); ++i) require(tree->index.emplace(tree->ctes[i].first, i).second);
        if (take("order")) tree->modifiers.push_back(ordering());
        if (peek().key == "limit" || peek().key == "offset") {
            auto bounds = std::make_unique<Limit>();
            if (take("limit")) bounds->limit = expr();
            if (take("offset")) bounds->offset = expr();
            tree->modifiers.push_back(std::move(bounds));
        }
        return tree;
    }
};
}

std::unique_ptr<void, Destroy> simple_select(const std::string &sql) {
    if (sql.size() >= UINT32_MAX || sql.find('\0') != sql.npos) return {};
    try {
        Reader reader{tokenize(sql)};
        auto tree = reader.query();
        reader.take(";");
        if (reader.peek().kind != Token::end) return {};
        return Owner(new Select(sql, std::move(tree)));
    } catch (const Unsupported &) {
        return {};
    }
}
}
