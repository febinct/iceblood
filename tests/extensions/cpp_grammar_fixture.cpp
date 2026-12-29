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
struct PEGExpression {
    uint8_t type;
    alignas(8) uint32_t size;
    char payload[12];
    std::vector<PEGExpression> children;
};
struct TransformProcess;
struct PEGTransformer;
struct ParseResult;
template<class T> struct arena_deleter;
template<class T, class D, bool> struct unique_ptr;
using Transform = std::function<unique_ptr<TransformProcess, arena_deleter<TransformProcess>, true>(
    PEGTransformer &, ParseResult &)>;
using Cursor = std::function<bool(const PEGExpression &)>;
struct GrammarChange {
    uint8_t kind;
    std::string name, definition;
    Transform transform;
    Cursor cursor;
    std::function<void()> matcher;
    bool collapsible, suppress;
    EXPORT static GrammarChange AddRule(const std::string &, Transform = {}, bool = false);
    EXPORT static GrammarChange RemoveChoice(const std::string &, Cursor);
    EXPORT static GrammarChange ReplaceChoice(const std::string &, const std::string &, Cursor);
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
            [](const PEGExpression &item) {
                return item.type == 0 && item.size == 4 && std::string(item.payload, 4) == "CAST";
            })};
        if (name == "absent") return {GrammarChange::AddChoice("CastKeyword", "'positioned'",
            [](const PEGExpression &) { return false; })};
        if (name == "recursive") return {GrammarChange::AddRule("Loop <- Loop"),
            GrammarChange::AddChoice("CastKeyword", "Loop")};
        if (name == "phrases") {
            auto at = [](const PEGExpression &item) {
                return item.type == 0 && item.size == 3 && std::string(item.payload, 3) == "old";
            };
            return {GrammarChange::AddRule("Prefix <- 'old' / 'change'"),
                    GrammarChange::ReplaceChoice("Prefix", "'new'", at),
                    GrammarChange::AddChoice("Prefix", "'old'"),
                    GrammarChange::RemoveChoice("Prefix", at),
                    GrammarChange::PrependChoice("CastKeyword", "Prefix ('type' / 'value') 'of'?")};
        }
        return {GrammarChange::PrependChoice("TryCastKeyword", "'maybe_cast'")};
    }
    std::string name, description;
    EXPORT static void Register(DatabaseInstance &, shared_ptr<GrammarExtension>);
};
struct ParsedGrammar {
    EXPORT void AddRule(const std::string &, Transform = {}, bool = false);
    EXPORT void ReplaceRule(const std::string &, Transform = {});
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
        input.grammar.AddRule("StrictCast <- 'obsolete'");
        input.grammar.ReplaceRule("StrictCast <- 'coerce' / 'convert' 'strictly'");
        input.grammar.AddChoice("CastKeyword", "StrictCast");
        input.grammar.PrependChoice("TryCastKeyword", "'safe_coerce'");
    }
    std::string name;
    EXPORT static void Register(DBConfig &, shared_ptr<DialectExtension>);
};
}

extern "C" EXPORT void grammarfixture_duckdb_cpp_init(duckdb::DatabaseInstance **loader) {
    auto &config = duckdb::DBConfig::GetConfig(**loader);
    for (auto name : {"strict_casts", "try_casts", "conflict", "unknown", "cursor", "phrases", "recursive", "absent"}) {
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
    struct Arg { std::string name; void *expression; };
    using Predicate = bool (*)(void *);
    if (alias == "window_frame" || alias == "alter_frame") {
        struct Order { uint8_t direction, nulls; void *expression; };
        auto w = list.front();
        if (field<uint8_t>(w, 9) != 14 || field<uint8_t>(w, 8) != 110 || field<Path>(w, 56) != Path{"sum"} ||
            !field<Predicate>(field<void *>(w, 0), 24)(w) ||
            field<std::vector<Arg>>(w, 112).size() != 1 || field<std::vector<void *>>(w, 136).size() != 1 ||
            field<std::vector<Order>>(w, 160).size() != 1 || field<std::vector<Order>>(w, 160)[0].direction != 3 ||
            !field<void *>(w, 184) || field<uint8_t>(w, 195) != 5 || field<uint8_t>(w, 196) != 4 ||
            field<uint8_t>(w, 197) != 3 || !field<void *>(w, 200) || field<void *>(w, 208) ||
            field<std::vector<Order>>(w, 216).size() != 1 || !field<void *>(node, 216))
            throw std::runtime_error("invalid pre-bind window");
        auto &offset = field<std::string>(field<void *>(w, 200), 64);
        if (offset != "1") throw std::runtime_error("invalid pre-bind frame offset");
        if (alias == "window_frame") throw std::runtime_error("observed named window");
        offset = "2";
        return;
    }
    if (alias == "params" || alias == "alter_param") {
        auto sum = list.front();
        if (!field<bool>(stmt, 80) || field<uint8_t>(sum, 9) != 9 ||
            !field<Predicate>(field<void *>(sum, 0), 48)(sum))
            throw std::runtime_error("invalid pre-bind parameter metadata");
        auto &args = field<std::vector<Arg>>(sum, 120);
        if (args.size() != 2 || field<uint8_t>(args[0].expression, 9) != 15 ||
            field<uint8_t>(args[1].expression, 8) != 76 || field<std::string>(args[0].expression, 56) != "1" ||
            field<std::string>(args[1].expression, 56) != "2")
            throw std::runtime_error("invalid pre-bind parameters");
        if (alias == "params") throw std::runtime_error("observed parameters");
        field<std::string>(args[0].expression, 56) = "2";
        return;
    }
    if (alias == "recursive_expr") {
        using Entry = std::pair<std::string, void *>;
        auto &ctes = field<std::vector<Entry>>(node, 40);
        if (ctes.size() != 1 || field<uint8_t>(list.front(), 9) != 9)
            throw std::runtime_error("invalid pre-bind CTE");
        auto r = field<void *>(ctes[0].second, 72);
        auto &args = field<std::vector<Arg>>(list.front(), 120);
        if (!r || field<uint8_t>(r, 8) != 4 || field<std::string>(r, 120) != "x" || !field<bool>(r, 152) ||
            !field<void *>(r, 160) || !field<void *>(r, 168) || field<Path>(r, 176) != Path{"i"} ||
            args.size() != 2 || field<uint8_t>(args[1].expression, 9) != 17 ||
            field<uint8_t>(args[1].expression, 56) != 2 || !field<void *>(args[1].expression, 72))
            throw std::runtime_error("invalid recursive pre-bind tree");
        throw std::runtime_error("observed recursive lambda");
    }
    if (alias == "nested" || alias == "alter_arg") {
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
