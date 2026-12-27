#include "parser.hpp"
#include "aliases.hpp"
#include "statements.hpp"
#include <mutex>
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
    uint32_t at = 0, size = 0;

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

struct Source {
    uint8_t kind = 8;
    Text alias;
    Owner sample;
    uint32_t at = UINT32_MAX, size = 0;
    std::shared_ptr<void> dependency;
    Path aliases;
    Owner as_of;
    Path path;
    Text empty;

    virtual ~Source() = default;
    virtual Text render() const {
        if (kind == 8 && path.empty()) return {};
        if (kind != 1 || sample || as_of || !aliases.empty()) unsupported_tree();
        return qualified(path) + (alias.empty() ? "" : " AS " + escaped(alias, '"'));
    }
    virtual bool equal(const Source &other) const { return render() == other.render(); }
    virtual std::unique_ptr<Source> copy() {
        render();
        auto next = std::make_unique<Source>();
        next->kind = kind;
        next->alias = alias;
        next->path = path;
        next->at = at;
        next->size = size;
        return next;
    }
    virtual void serialize(void *) const { throw std::runtime_error("unsupported table reference serialization"); }
};
struct Projection {
    uint8_t kind = 1;
    std::vector<Owner> modifiers;
    std::vector<std::pair<Text, Owner>> ctes;
    ibcpp::Names<uint64_t> index;
    std::vector<std::unique_ptr<Leaf>> columns;
    std::unique_ptr<Source> from = std::make_unique<Source>();
    Owner where;
    std::vector<Owner> groups, sets;
    Owner having, qualify;
    uint8_t aggregate = 0;
    Owner sample;

    virtual ~Projection() = default;
    virtual Text render() const {
        if (kind != 1 || !modifiers.empty() || !ctes.empty() || columns.empty() || !from || where ||
            !groups.empty() || !sets.empty() || having || qualify || aggregate || sample) unsupported_tree();
        Text out = "SELECT ";
        for (auto &column : columns) {
            if (!column) unsupported_tree();
            if (&column != &columns.front()) out += ", ";
            out += column->render();
            if (!column->alias.empty()) out += " AS " + escaped(column->alias, '"');
        }
        auto source = from->render();
        if (!source.empty()) out += " FROM " + source;
        return out;
    }
    virtual bool equal(const Projection *other) const { return other && render() == other->render(); }
    virtual std::unique_ptr<Projection> copy() const {
        render();
        auto next = std::make_unique<Projection>();
        for (auto &column : columns) next->columns.push_back(column->copy());
        next->from = from->copy();
        return next;
    }
    virtual void serialize(void *) const { throw std::runtime_error("unsupported query node serialization"); }
};
static_assert(sizeof(Source) == 168 && sizeof(Projection) == 240);

struct Select : duckdb::SelectStatement {
    Text original;
    explicit Select(const Text &sql, std::unique_ptr<Projection> projection) : original(sql) {
        query = sql;
        length = query.size();
        node.reset(projection.release());
    }
    Text ToString() const override {
        if (!node || anonymous || !parameters.empty() || query.size() != length || query != original) unsupported_tree();
        return at<Projection>(node.get()).render();
    }
    std::unique_ptr<duckdb::SQLStatement> Copy() const override {
        if (!node) unsupported_tree();
        return std::make_unique<Select>(query, at<Projection>(node.get()).copy());
    }
};

struct Reader {
    std::string_view sql;
    size_t pos = 0;
    char peek() const { return pos < sql.size() ? sql[pos] : 0; }
    bool take(char c) {
        if (peek() != c) return false;
        ++pos;
        return true;
    }
    void spaces() {
        while (pos < sql.size()) {
            auto c = peek();
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos;
            else if (sql.substr(pos, 2) == "--") {
                while (pos < sql.size() && peek() != '\n' && peek() != '\r') ++pos;
            } else if (sql.substr(pos, 2) == "/*") {
                auto end = sql.find("*/", pos + 2);
                if (end == sql.npos || sql.substr(pos + 2, end - pos - 2).find("/*") != sql.npos) break;
                pos = end + 2;
            } else break;
        }
    }
    bool digit() const { return peek() >= '0' && peek() <= '9'; }
    bool letter() const {
        auto c = static_cast<unsigned char>(peek());
        return c == '_' || c >= 128 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    bool keyword(const Text &word) {
        spaces();
        if (type_key(Text(sql.substr(pos, word.size()))) != word) return false;
        pos += word.size();
        if (!letter() && !digit() && peek() != '$') return true;
        pos -= word.size();
        return false;
    }
    bool quoted(char quote, Text &word) {
        if (!take(quote)) return false;
        while (pos < sql.size()) {
            char c = sql[pos++];
            if (c == quote && !take(quote)) return true;
            word += c;
        }
        return false;
    }
    bool identifier(Text &word) {
        spaces();
        if (peek() == '"') return quoted('"', word) && !word.empty();
        if (!letter()) return false;
        auto begin = pos++;
        while (digit() || letter() || peek() == '$') ++pos;
        word = sql.substr(begin, pos - begin);
        return true;
    }
    bool path(Path &names) {
        do {
            if (!identifier(names.emplace_back())) return false;
            auto end = pos;
            spaces();
            if (!take('.')) {
                pos = end;
                break;
            }
        } while (true);
        return true;
    }
    std::unique_ptr<Leaf> expression() {
        if (keyword("null")) return std::make_unique<Literal>(1, "");
        if (keyword("true")) return std::make_unique<Literal>(2, "true");
        if (keyword("false")) return std::make_unique<Literal>(2, "false");
        if (peek() == '\'') {
            Text value;
            if (!quoted('\'', value)) return {};
            return std::make_unique<Literal>(5, std::move(value));
        }
        if (digit() || peek() == '-') {
            auto start = pos;
            take('-');
            if (!digit()) return {};
            while (digit()) ++pos;
            bool fraction = take('.');
            if (fraction) while (digit()) ++pos;
            return std::make_unique<Literal>(fraction ? 4 : 3, Text(sql.substr(start, pos - start)));
        }
        Path names;
        if (!path(names)) return {};
        return std::make_unique<Column>(std::move(names));
    }
};
}

std::unique_ptr<void, Destroy> simple_select(const std::string &sql) {
    if (sql.size() >= UINT32_MAX || sql.find('\0') != sql.npos) return {};
    Reader reader{sql};
    if (!reader.keyword("select") || reader.keyword("distinct") || reader.keyword("all")) return {};
    auto select = std::make_unique<Projection>();
    do {
        reader.spaces();
        auto start = reader.pos;
        auto column = reader.expression();
        if (!column) return {};
        column->at = start;
        column->size = reader.pos - start;
        if (reader.keyword("as") && !reader.identifier(column->alias)) return {};
        select->columns.push_back(std::move(column));
        reader.spaces();
    } while (reader.take(','));
    if (reader.keyword("from")) {
        auto &source = *select->from;
        reader.spaces();
        source.kind = 1;
        source.at = reader.pos;
        if (!reader.path(source.path)) return {};
        source.size = reader.pos - source.at;
        if (reader.keyword("as") && !reader.identifier(source.alias)) return {};
    }
    reader.spaces();
    if (reader.take(';')) reader.spaces();
    if (reader.pos != sql.size()) return {};
    return Owner(new Select(sql, std::move(select)));
}
}
