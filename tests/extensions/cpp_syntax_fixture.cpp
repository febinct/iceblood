// Standalone Linux C++ ABI producer. No package headers or runtime.
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#define EXPORT __attribute__((visibility("default")))
namespace duckdb {
struct DatabaseInstance;
struct ClientContext;
struct DBConfig {
    EXPORT static DBConfig &GetConfig(DatabaseInstance &);
};
struct ParserExtension {
    void (*parse)(), (*plan)(), (*override_parser)();
    std::shared_ptr<void> info;
    EXPORT static void Register(DBConfig &, ParserExtension);
};
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
struct DialectExtension {
    virtual ~DialectExtension() = default;
    std::string name = "alternate";
    EXPORT static void Register(DBConfig &, shared_ptr<DialectExtension>);
    EXPORT std::shared_ptr<int> GetCompiledGrammar(const ClientContext &);
};
std::shared_ptr<int> DialectExtension::GetCompiledGrammar(const ClientContext &) {
    return std::make_shared<int>(42);
}
struct Change {
    uint8_t kind;
    std::string name, definition;
    std::function<void()> transform{}, cursor{}, matcher{};
    bool collapsible = false, suppress = false;
};
struct GrammarExtension {
    virtual ~GrammarExtension() = default;
    virtual std::vector<Change> changes() const {
        if (name == "extended") return {
                {0, "Wrapped", "Wrapped <- '|' Chain '|'"},
                {0, "Source", "Source <- WithClause? SelectSetOpChain ResultModifiers?"},
                {0, "Stage", "Stage <- '|>' Operation"},
                {0, "Operation", "Operation <- Save / Append / Assign / Remove / Relabel / Query"},
                {0, "Save", "Save <- 'COPY'? 'TO' CopyFileName CopyOptions?"},
                {0, "Append", "Append <- 'EXTEND' TargetList WindowClause?"},
                {0, "Assign", "Assign <- 'SET' List(Assignment)"},
                {0, "Assignment", "Assignment <- ColId '=' Expression"},
                {0, "Remove", "Remove <- 'DROP' List(ColId)"},
                {0, "Relabel", "Relabel <- 'RENAME' List(NewLabel)"},
                {0, "NewLabel", "NewLabel <- ColId 'AS'? ColId"},
                {0, "Query", "Query <- SelectSetOpChain ResultModifiers?"},
                {0, "Chain", "Chain <- Source Stage*"}};
        return {{0, "Source", "Source <- WithClause? SelectSetOpChain ResultModifiers?"},
                {0, "Stage", "Stage <- '|>' Operation"},
                {0, "Operation", "Operation <- SelectClause / WhereClause"},
                {0, "Chain", "Chain <- Source Stage*"}};
    }
    std::string name = "stages", description = "query pipeline";
    EXPORT static void Register(DatabaseInstance &, shared_ptr<GrammarExtension>);
};
}

namespace {
struct Token { std::string text; int type; };
struct Item {
    virtual ~Item() = default;
    int64_t number = 0;
};
struct Parsed {
    uint8_t status = 1;
    std::unique_ptr<Item> data;
    std::string error;
    std::optional<uint64_t> location;
    int64_t consumed = 0;
};
Parsed parse(void *info, const std::vector<Token> &tokens) {
    Parsed result;
    auto &word = tokens.at(0).text;
    if (word == "fail_here") {
        result.error = "bad extension argument";
        result.location = 10;
        result.consumed = -1;
        result.status = 2;
    } else if (word == "plan_error") {
        result.status = 0;
        result.consumed = 1;
    } else if (word == "claim_all") result.consumed = 999;
    else if (word == "claim_one") result.consumed = 1;
    else if (word == "YieldNum") {
        if (tokens.size() != 5 || tokens[0].type != 5 || tokens[1].type != 1 || tokens[1].text != "As" ||
            tokens[2].type != 5 || tokens[2].text != "\"a\"" || tokens[3].type != 2 ||
            tokens[3].text != "'B''c'" || tokens[4].type != 3)
            throw std::runtime_error("wrong tokens");
        result.status = 0;
        result.data = std::make_unique<Item>();
        result.data->number = std::stoll(tokens[4].text) + *static_cast<int *>(info);
        result.consumed = 5;
    }
    return result;
}
struct Type {
    void *vptr = nullptr;
    uint8_t kind = 0, id = 14, physical = 9, immortal = 1;
    uint32_t refs = 0;
    std::string alias;
    void *extension = nullptr;
};
const Type bigint;
struct Value {
    const Type *type = &bigint;
    bool null = false;
    int64_t number = 0, hi = 0;
    std::shared_ptr<void> info;
};
struct Validity;
struct Buffer {
    virtual ~Buffer() = default;
    virtual void *data() = 0;
    virtual uint64_t capacity() const = 0;
    virtual void reset_capacity(uint64_t) = 0;
    virtual Validity &validity() = 0;
    virtual const Validity &validity() const = 0;
    virtual void set_size(uint64_t) = 0;
};
struct Vector { const Type *type; std::shared_ptr<Buffer> buffer; };
struct Chunk { std::vector<Vector> columns; std::optional<uint64_t> count; };
struct State : Item { bool done = false; };
struct Table {
    virtual ~Table() = default;
    std::string name = "inner", extra;
    char signature[104]{};
    std::unique_ptr<State> (*bind)(void *, std::vector<Value> **, std::vector<const Type *> &, std::vector<std::string> &)
        = [](void *, std::vector<Value> **args, std::vector<const Type *> &types, std::vector<std::string> &names) {
            auto state = std::make_unique<State>();
            state->number = (*args)->at(0).number;
            types.push_back(&bigint);
            names.push_back("id");
            return state;
        };
    void *reserved[4]{};
    void (*scan)(void *, State **, Chunk &) = [](void *, State **bind, Chunk &out) {
        out.count = (*bind)->done ? 0 : 1;
        auto &buffer = out.columns.at(0).buffer;
        buffer->set_size(*out.count);
        if (*out.count) *static_cast<int64_t *>(buffer->data()) = (*bind)->number;
        (*bind)->done = true;
    };
    char rest[240]{};
    std::shared_ptr<void> info;
    char tail[16]{};
};
struct Plan {
    Table table;
    std::vector<Value> parameters;
    std::unordered_map<std::string, int> modified;
    bool valid = true;
    uint8_t type = 2;
};
Plan plan(void *, void *client, std::unique_ptr<Item> item) {
    if (!item || !client) throw std::runtime_error("missing parse data");
    Plan result;
    if (item->number != 2) result.type = item->number == 3 ? 1 : 0;
    result.parameters.emplace_back().number = item->number;
    return result;
}

}

struct Statement {
    virtual ~Statement() = default;
    virtual std::string render() const { return "SELECT 43 AS id"; }
};

namespace {
struct Override {
    uint8_t status = 1;
    std::vector<std::unique_ptr<Statement>> statements;
    bool set = false;
    uint8_t kind = 0;
    std::string raw, message;
    std::unordered_map<std::string, std::string> extra;
};
Override replace(void *, const std::string &sql, const void *) {
    Override result;
    if (sql == "magic") {
        result.statements.push_back(std::make_unique<Statement>());
        result.status = 0;
    } else if (sql == "SELECT 7") {
        result.raw = "rejected by override";
        result.status = 2;
        result.set = true;
    }
    return result;
}
static_assert(sizeof(Override) == 160 && sizeof(Table) == 496 && sizeof(Plan) == 584 && sizeof(Parsed) == 72);
}

namespace duckdb {
struct Parser {
    std::vector<std::unique_ptr<Statement>> statements;
    char options[32];
    std::shared_ptr<int> grammar;
    EXPORT void ParseQuery(const std::string &sql);
};
void Parser::ParseQuery(const std::string &sql) {
    if (sql != "dialect_magic" || !grammar || *grammar != 42) throw std::runtime_error("invalid dialect input");
    statements.push_back(std::make_unique<Statement>());
}
}

extern "C" EXPORT void syntaxfixture_duckdb_cpp_init(duckdb::DatabaseInstance **loader) {
    auto &config = duckdb::DBConfig::GetConfig(**loader);
    duckdb::ParserExtension::Register(config, {reinterpret_cast<void (*)()>(parse),
        reinterpret_cast<void (*)()>(plan), reinterpret_cast<void (*)()>(replace), std::make_shared<int>(2)});
    duckdb::DialectExtension::Register(config, {std::make_shared<duckdb::DialectExtension>()});
    duckdb::GrammarExtension::Register(**loader, {std::make_shared<duckdb::GrammarExtension>()});
    auto extended = std::make_shared<duckdb::GrammarExtension>();
    extended->name = "extended";
    duckdb::GrammarExtension::Register(**loader, {std::move(extended)});
}

namespace {
Parsed another(void *info, const std::vector<Token> &tokens) {
    Parsed result;
    if (tokens.size() == 1 && tokens.front().text == "next_num") {
        result.status = 0;
        result.data = std::make_unique<Item>();
        result.data->number = ++*static_cast<int *>(info);
        result.consumed = 1;
    }
    return result;
}
Override second(void *, const std::string &sql, const void *) {
    if (sql == "SELECT 7" || sql == "second_magic") return replace(nullptr, "magic", nullptr);
    if (sql == "SELECT 8") return replace(nullptr, "SELECT 7", nullptr);
    return {};
}
}

extern "C" EXPORT void syntaxsecond_duckdb_cpp_init(duckdb::DatabaseInstance **loader) {
    auto &config = duckdb::DBConfig::GetConfig(**loader);
    duckdb::ParserExtension::Register(config, {reinterpret_cast<void (*)()>(another),
        reinterpret_cast<void (*)()>(plan), reinterpret_cast<void (*)()>(second), std::make_shared<int>(50)});
    auto dialect = std::make_shared<duckdb::DialectExtension>();
    dialect->name = "second_dialect";
    duckdb::DialectExtension::Register(config, {std::move(dialect)});
    auto grammar = std::make_shared<duckdb::GrammarExtension>();
    grammar->name = "second_stages";
    duckdb::GrammarExtension::Register(**loader, {std::move(grammar)});
}
