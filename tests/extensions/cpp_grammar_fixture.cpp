// Import only grammar editing services. No parser or PEG implementation.
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#define EXPORT __attribute__((visibility("default")))
namespace duckdb {
struct DatabaseInstance;
struct ClientContext;
struct DBConfig {
    EXPORT static DBConfig &GetConfig(DatabaseInstance &);
};
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
struct PEGExpression;
using Cursor = std::function<bool(const PEGExpression &)>;
struct GrammarChange {
    uint8_t kind;
    std::string name, definition;
    std::function<void()> transform;
    Cursor cursor;
    std::function<void()> matcher;
    bool collapsible, suppress;
    EXPORT static GrammarChange AddChoice(const std::string &, const std::string &, Cursor = {});
    EXPORT static GrammarChange PrependChoice(const std::string &, const std::string &, Cursor = {});
};
struct GrammarExtension {
    virtual ~GrammarExtension() = default;
    virtual std::vector<GrammarChange> changes() const {
        if (name == "strict_casts") return {GrammarChange::AddChoice("CastKeyword", "'convert_to'")};
        if (name == "conflict") return {GrammarChange::AddChoice("TryCastKeyword", "'convert_to'")};
        if (name == "unknown") return {GrammarChange::AddChoice("Statement", "'unknown'")};
        if (name == "cursor") return {GrammarChange::AddChoice("CastKeyword", "'positioned'",
            [](const PEGExpression &) { return true; })};
        return {GrammarChange::PrependChoice("TryCastKeyword", "'maybe_cast'")};
    }
    std::string name, description;
    EXPORT static void Register(DatabaseInstance &, shared_ptr<GrammarExtension>);
};
struct ParsedGrammar {
    EXPORT void AddChoice(const std::string &, const std::string &, const Cursor & = {});
    EXPORT void PrependChoice(const std::string &, const std::string &, const Cursor & = {});
};
struct GrammarChangesInput {
    ParsedGrammar &grammar;
    const ClientContext *client;
};
struct DialectExtension {
    virtual ~DialectExtension() = default;
    virtual void ApplyGrammarChanges(GrammarChangesInput &input) {
        if (!input.client) throw std::runtime_error("missing dialect client");
        if (name == "unsupported") {
            input.grammar.AddChoice("Statement", "'modify'");
            return;
        }
        input.grammar.AddChoice("CastKeyword", "'coerce'");
        input.grammar.PrependChoice("TryCastKeyword", "'safe_coerce'");
    }
    std::string name;
    EXPORT static void Register(DBConfig &, shared_ptr<DialectExtension>);
};
}

extern "C" EXPORT void grammarfixture_duckdb_cpp_init(duckdb::DatabaseInstance **loader) {
    auto &config = duckdb::DBConfig::GetConfig(**loader);
    for (auto name : {"strict_casts", "try_casts", "conflict", "unknown", "cursor"}) {
        auto grammar = std::make_shared<duckdb::GrammarExtension>();
        grammar->name = name;
        duckdb::GrammarExtension::Register(**loader, {std::move(grammar)});
    }
    for (auto name : {"alternate", "unsupported"}) {
        auto dialect = std::make_shared<duckdb::DialectExtension>();
        dialect->name = name;
        duckdb::DialectExtension::Register(config, {std::move(dialect)});
    }
}

// 2.0.1 pre-bind callback sees unbound names even for statements that
// will never get a logical plan. This fixture exports no Parser methods.
namespace duckdb {
struct PlannerExtension {
    void (*before)(void *, void *);
    void (*after)(), (*sql_value)();
    std::shared_ptr<void> info;
    EXPORT static void Register(DBConfig &, PlannerExtension);
};
}

namespace {
template<class T> T &field(void *p, size_t offset) {
    return *reinterpret_cast<T *>(static_cast<char *>(p) + offset);
}
void observe(void *, void *stmt) {
    if (field<uint8_t>(stmt, 8) != 1) throw std::runtime_error("expected SELECT");
    auto node = field<void *>(stmt, 120);
    if (field<uint8_t>(node, 8) == 2) {
        if (field<std::vector<void *>>(node, 128).size() != 2)
            throw std::runtime_error("invalid pre-bind UNION");
        return;
    }
    auto &list = field<std::vector<void *>>(node, 120);
    if (list.empty()) throw std::runtime_error("missing projection");
    auto &alias = field<std::string>(list.front(), 16);
    if (alias == "mutate") alias = "hidden";
    using Path = std::vector<std::string>;
    auto from = field<void *>(node, 144);
    if (alias == "nested" || alias == "alter_arg") {
        struct Arg { std::string name; void *expression; };
        auto arguments = [](void *call, const char *name, size_t count) -> std::vector<Arg> & {
            if (!call || field<uint8_t>(call, 9) != 9 || field<Path>(call, 56) != Path{name} ||
                field<std::vector<Arg>>(call, 120).size() != count)
                throw std::runtime_error("invalid pre-bind function");
            return field<std::vector<Arg>>(call, 120);
        };
        auto sum = arguments(list[0], "abs", 1)[0].expression;
        auto &args = arguments(sum, "+", 2);
        auto where = field<void *>(node, 152);
        if (!field<bool>(sum, 112) || field<uint8_t>(args[0].expression, 9) != 4 ||
            field<Path>(args[0].expression, 56) != Path{"t", "i"} || field<uint8_t>(args[1].expression, 9) != 7 ||
            field<std::string>(args[1].expression, 64) != "1" || field<uint8_t>(from, 8) != 5 ||
            field<Path>(from, 80) != Path{"i"} || !where || field<uint8_t>(where, 8) != 28 ||
            field<std::vector<void *>>(node, 16).size() != 2)
            throw std::runtime_error("invalid nested tree");
        arguments(field<void *>(from, 104), "range", 1);
        if (alias == "nested") throw std::runtime_error("observed nested query");
        field<std::string>(args[1].expression, 64) = "3";
        return;
    }
    if (alias != "observe") return;
    if (list.size() != 2 || field<uint8_t>(list[0], 9) != 4 ||
        field<Path>(list[0], 56) != Path{"t", "unbound"} ||
        field<uint8_t>(list[1], 9) != 7 || field<uint8_t>(list[1], 56) != 5 ||
        field<std::string>(list[1], 64) != "a'b" || field<uint8_t>(from, 8) != 1 ||
        field<std::string>(from, 16) != "t" || field<Path>(from, 112) != Path{"main", "unknown"})
        throw std::runtime_error("invalid pre-bind tree");
    throw std::runtime_error("observed unbound column");
}
}

extern "C" EXPORT void preobserve_duckdb_cpp_init(duckdb::DatabaseInstance **loader) {
    auto &config = duckdb::DBConfig::GetConfig(**loader);
    duckdb::PlannerExtension::Register(config, {observe, nullptr, nullptr, {}});
}
