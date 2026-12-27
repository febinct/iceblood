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
