#include "syntax.hpp"
#include "aliases.hpp"
#include "constants.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "grammar_keywords.hpp"
#include "grammar_graph.hpp"
#include "pragma.hpp"
#include "operator.hpp"
#include "parser.hpp"
#include "tables.hpp"

#include <algorithm>
#include <charconv>
#include <string_view>
#include <unistd.h>

// Only packages importing these services pass their dialect edits through
// this collector. A privately linked ParsedGrammar needs its own parser.
namespace duckdb {
struct TransformProcess;
struct PEGTransformer;
struct ParseResult;
template<class T> struct arena_deleter;
template<class T, class D, bool> struct unique_ptr;
using Transform = std::function<unique_ptr<TransformProcess, arena_deleter<TransformProcess>, true>(
    PEGTransformer &, ParseResult &)>;
struct GrammarChange {
    uint8_t kind;
    std::string name, definition;
    Transform transform;
    Cursor cursor;
    std::function<void()> matcher;
    bool collapsible, suppress;
    __attribute__((visibility("default"))) static GrammarChange AddRule(const std::string &, Transform, bool);
    __attribute__((visibility("default"))) static GrammarChange ReplaceRule(const std::string &, Transform);
    __attribute__((visibility("default"))) static GrammarChange RemoveChoice(const std::string &, Cursor);
    __attribute__((visibility("default"))) static GrammarChange ReplaceChoice(
        const std::string &, const std::string &, Cursor);
    __attribute__((visibility("default"))) static GrammarChange SetTransformProcess(
        const std::string &, Transform, bool, bool);
    __attribute__((visibility("default"))) static GrammarChange AddChoice(
        const std::string &, const std::string &, Cursor);
    __attribute__((visibility("default"))) static GrammarChange PrependChoice(
        const std::string &, const std::string &, Cursor);
};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(sizeof(GrammarChange) == 176 && offsetof(GrammarChange, transform) == 72);
#pragma GCC diagnostic pop

GrammarChange GrammarChange::AddRule(const std::string &rule, Transform transform, bool suppress) {
    return {0, ibcpp::grammar::peg::Reader{rule}.head(), rule, std::move(transform), {}, {}, false, suppress};
}
GrammarChange GrammarChange::ReplaceRule(const std::string &rule, Transform transform) {
    auto change = AddRule(rule, std::move(transform), false);
    change.kind = 5;
    return change;
}
GrammarChange GrammarChange::RemoveChoice(const std::string &name, Cursor cursor) {
    return {3, name, {}, {}, std::move(cursor), {}, false, false};
}
GrammarChange GrammarChange::ReplaceChoice(const std::string &name, const std::string &choice, Cursor cursor) {
    return {4, name, choice, {}, std::move(cursor), {}, false, false};
}
GrammarChange GrammarChange::SetTransformProcess(const std::string &name, Transform transform, bool collapse, bool suppress) {
    return {6, name, {}, std::move(transform), {}, {}, collapse, suppress};
}
GrammarChange GrammarChange::AddChoice(const std::string &name, const std::string &choice, Cursor cursor) {
    return {1, name, choice, {}, std::move(cursor), {}, false, false};
}
GrammarChange GrammarChange::PrependChoice(const std::string &name, const std::string &choice, Cursor cursor) {
    return {2, name, choice, {}, std::move(cursor), {}, false, false};
}
struct ParsedGrammar {
    std::vector<GrammarChange> edits;
    __attribute__((visibility("default"))) void AddRule(const std::string &, Transform, bool);
    __attribute__((visibility("default"))) void ReplaceRule(const std::string &, Transform);
    __attribute__((visibility("default"))) void RemoveChoice(const std::string &, const Cursor &);
    __attribute__((visibility("default"))) void ReplaceChoice(const std::string &, const std::string &, const Cursor &);
    __attribute__((visibility("default"))) void SetTransformProcess(const std::string &, Transform, bool, bool);
    __attribute__((visibility("default"))) void AddChoice(const std::string &, const std::string &, const Cursor &);
    __attribute__((visibility("default"))) void PrependChoice(const std::string &, const std::string &, const Cursor &);
};
void ParsedGrammar::AddRule(const std::string &rule, Transform transform, bool suppress) {
    edits.push_back(GrammarChange::AddRule(rule, std::move(transform), suppress));
}
void ParsedGrammar::ReplaceRule(const std::string &rule, Transform transform) {
    edits.push_back(GrammarChange::ReplaceRule(rule, std::move(transform)));
}
void ParsedGrammar::RemoveChoice(const std::string &name, const Cursor &cursor) {
    edits.push_back(GrammarChange::RemoveChoice(name, cursor));
}
void ParsedGrammar::ReplaceChoice(const std::string &name, const std::string &choice, const Cursor &cursor) {
    edits.push_back(GrammarChange::ReplaceChoice(name, choice, cursor));
}
void ParsedGrammar::SetTransformProcess(const std::string &name, Transform transform, bool collapse, bool suppress) {
    edits.push_back(GrammarChange::SetTransformProcess(name, std::move(transform), collapse, suppress));
}
void ParsedGrammar::AddChoice(const std::string &name, const std::string &choice, const Cursor &cursor) {
    edits.push_back(GrammarChange::AddChoice(name, choice, cursor));
}
void ParsedGrammar::PrependChoice(const std::string &name, const std::string &choice, const Cursor &cursor) {
    edits.push_back(GrammarChange::PrependChoice(name, choice, cursor));
}
}

namespace ibcpp {
namespace {
using Shared = std::shared_ptr<void>;
using Owned = std::unique_ptr<void, Destroy>;
using Reply = std::optional<std::string>;
using Token = grammar::Token;
struct Parsed {
    uint8_t status;
    Owned data;
    std::string error;
    std::optional<uint64_t> location;
    int64_t consumed;
};
using Parse = Parsed (*)(void *, const std::vector<Token> &);
static_assert(sizeof(Token) == 40 && sizeof(Parsed) == 72 && offsetof(Parsed, consumed) == 64);

// One byte of TokenType, a decimal byte count and ':', then that many
// source bytes. Word tokens still need the package's keyword classification.
std::vector<Token> unpack(std::string_view encoded) {
    std::vector<Token> tokens;
    auto pos = encoded.data(), end = pos + encoded.size();
    while (pos < end) {
        auto type = *pos++ - '0';
        bool adjacent = type == 8;
        if (adjacent) type = 4;
        size_t size = 0;
        auto length = std::from_chars(pos, end, size);
        if (type < 1 || type > 7 || type == 6 || !size || length.ec != std::errc() ||
            length.ptr == end || *length.ptr != ':' || size > size_t(end - length.ptr - 1))
            throw std::runtime_error("invalid statement token");
        pos = length.ptr + 1;
        std::string text(pos, size);
        if (type == 1 && !parser_keyword(type_key(text))) type = 5;
        if (adjacent && text != "?") throw std::runtime_error("invalid adjacent parameter");
        tokens.push_back({std::move(text), type, adjacent});
        pos += size;
    }
    return tokens;
}

// ParserExtensionPlanResult is returned by value. The TableFunction at
// the head owns its signature and callback info. Invoke its complete (not
// deleting) destructor, as this is an inline member of a larger object.
struct Table {
    alignas(8) unsigned char bytes[496];
    ~Table() { at<void (*)(void *)>(at<void *>(bytes))(bytes); }
};
struct Modified { uint64_t oid; std::optional<uint64_t> version; uint64_t flags; };
struct Plan {
    Table table;
    std::vector<Value> arguments;
    Names<Modified> modified;
    bool transaction;
    uint8_t result;
};
using Planner = Plan (*)(void *, void *, Owned);
static_assert(sizeof(Plan) == 584 && offsetof(Plan, result) == 577);

struct Options {
    uint8_t identifier_case = 0;
    bool integer_division = false;
    uint8_t regex = 0;
    uint64_t max_depth = 1000;
    void *extensions = nullptr;
    uint8_t mode = 0;
    Shared grammar;
    void *client = nullptr;
};
struct Override {
    uint8_t status;
    std::vector<Owned> statements;
    HookError error;
};
using Replace = Override (*)(void *, const std::string &, Options &);
static_assert(sizeof(Options) == 56 && offsetof(Options, grammar) == 32 && sizeof(Override) == 160);

std::string render(const std::vector<Owned> &statements) {
    if (statements.size() != 1 || !statements.front())
        throw std::runtime_error("a parser extension must return one statement");
    auto *stmt = statements.front().get();
    using Render = std::string (*)(void *);
    auto sql = at<Render>(at<void *>(stmt), 16)(stmt);
    if (sql.empty() || sql.find('\0') != sql.npos)
        throw std::runtime_error("invalid statement from parser extension");
    return sql;
}

struct Syntax;
Reply lower(Syntax &, bool, const std::string &, const std::vector<Token> &, bool before = false,
            std::string_view source = {});
struct ImportedDialect {
    Shared owner;
    void operator()(void *) { owner.reset(); }
};
using Changes = std::vector<duckdb::GrammarChange>;
struct Edits {
    uint8_t pipeline = 0;
    unsigned actions = 0;
    Names<std::string> casts;
    std::shared_ptr<const grammar::peg::Program> graph, commands;
};

struct Syntax {
    Module &module;
    std::vector<ParserHook> parsers;
    std::vector<Shared> dialects;
    Names<Shared> grammars;
    Names<Edits> grammar_edits, dialect_edits;
    // The next parser invocation invalidates an unopened statement.
    // A prepared scan consumes its opaque ticket exactly once.
    uint64_t ticket = 0;
    std::string table_name;
    std::shared_ptr<Function> pending;

    explicit Syntax(Module &m) : module(m), table_name("__ib_statement_" + m.name) {}

    Reply fallback(bool dialect, const std::string &selection, const std::string &payload) {
        auto first = payload.data(), end = first + payload.size();
        size_t size = 0;
        auto length = std::from_chars(first, end, size);
        if (length.ec != std::errc() || length.ptr == end || *length.ptr != ':' ||
            size > size_t(end - length.ptr - 1)) throw std::runtime_error("invalid statement source");
        auto source = length.ptr + 1;
        auto tokens = unpack(std::string_view(source + size, end - (source + size)));
        if (tokens.empty()) return {};
        if (auto sql = lower(*this, dialect, selection, tokens, false, std::string_view(source, size))) return sql;
        for (const auto &entry : parsers) {
            if (!entry.parse) continue;
            auto parsed = reinterpret_cast<Parse>(entry.parse)(entry.info.get(), tokens);
            if (parsed.consumed < 0)
                return "!" + std::to_string(parsed.location.value_or(0)) + ":" + parsed.error;
            if (!parsed.consumed) continue;
            auto claimed = uint64_t(parsed.consumed);
            if (claimed > tokens.size()) throw std::runtime_error("parser extension consumed too many tokens");
            for (size_t i = claimed; i < tokens.size(); ++i)
                if (tokens[i].type != 7) throw std::runtime_error("parser extension left unconsumed tokens");
            if (!entry.plan) throw std::runtime_error("parser extension has no plan callback");
            Context context(module, Context::Role::bind);
            std::shared_ptr<Plan> plan;
            try {
                plan.reset(new Plan(reinterpret_cast<Planner>(entry.plan)(
                    entry.info.get(), context.client(), std::move(parsed.data))));
            } catch (const std::exception &) {
                if (auto sql = bind_operator(module, context.client(), entry, std::string(source, size))) return sql;
                throw;
            }
            if (!plan->modified.empty()) throw std::runtime_error("writable parser extension plans are unsupported");
            if (plan->arguments.size() > IB_MAX_DYNAMIC_ARGS || plan->result > 2)
                throw std::runtime_error("invalid parser extension plan");
            if (plan->result == 2) throw std::runtime_error("parser extension NOTHING results are unsupported");
            if (plan->result == 1) throw std::runtime_error("parser extension CHANGED_ROWS results are unsupported");
            auto fn = std::make_shared<Function>();
            fn->module = &module;
            fn->name = at<std::string>(&plan->table, 8);
            fn->definition = std::shared_ptr<const void>(plan, &plan->table);
            // Values belong to the package. Feed the table binder concrete
            // defaults instead of round-tripping their types through SQL.
            for (auto &arg : plan->arguments) {
                if (arg.type.id() == 103) throw std::runtime_error("parser extension cannot pass a TABLE argument");
                fn->args.push_back(IB_ANY);
                fn->defaults.push_back(&arg);
                fn->declared.push_back(&arg.type);
            }
            fn->table.base.positional = fn->args.size();
            register_table(module, *fn, &plan->table);
            if (getentropy(&ticket, sizeof(ticket))) throw std::runtime_error("cannot allocate parser ticket");
            ticket &= INT64_MAX;
            pending = std::move(fn);
            return "SELECT * FROM " + table_name + "(" + std::to_string(ticket) + "::BIGINT)";
        }
        return {};
    }

    Reply before(const std::string &mode, const std::string &sql);
    Reply selected(bool dialect, const std::string &key, const std::string &sql);
};

// A parser can return a table definition which was never registered by
// name. Bind and execute it with the normal dynamic table adapter. No raw
// object addresses or extension state cross the worker connection.
struct Scan {
    std::shared_ptr<Function> function;
    void *cursor = nullptr;
};
template<bool open> int32_t start(ib_call *call) {
    return guarded(call, [&] {
        auto &fn = at<Function>(call->user);
        auto &syntax = at<Syntax>(fn.data.get());
        if (!syntax.pending || call->argc != 1 || !call->args || call->args[0].type != IB_BIGINT ||
            !*call->args[0].valid || at<uint64_t>(call->args[0].data) != syntax.ticket)
            throw std::runtime_error("expired parser extension statement");
        auto scan = std::make_unique<Scan>();
        scan->function = open ? std::move(syntax.pending) : syntax.pending;
        auto &table = *scan->function;
        uint64_t present = 0;
        ib_call inner = *call;
        inner.user = &table;
        inner.argc = table.args.size();
        inner.args = nullptr;
        inner.state = open ? &scan->cursor : nullptr;
        inner.other = &present;
        auto ok = (open ? table.desc.init : table.desc.scalar)(&inner);
        call->owner = inner.owner;
        call->release = inner.release;
        if (!ok) throw std::runtime_error(inner.error);
        if (open) at<Scan *>(call->state) = scan.release();
    });
}

int32_t fetch(ib_call *call) {
    auto &scan = *at<Scan *>(call->state);
    ib_call inner = *call;
    inner.state = &scan.cursor;
    inner.user = scan.function.get();
    auto status = scan.function->desc.update(&inner);
    call->count = inner.count;
    call->owner = inner.owner;
    call->release = inner.release;
    return status;
}

int32_t close(ib_call *call) {
    std::unique_ptr<Scan> scan(std::exchange(at<Scan *>(call->state), nullptr));
    if (!scan) return 1;
    ib_call inner = *call;
    inner.state = &scan->cursor;
    inner.user = scan->function.get();
    return scan->function->desc.destroy(&inner);
}

void add_scan(Module &m, const std::shared_ptr<Syntax> &syntax) {
    auto fn = std::make_unique<Function>();
    fn->module = &m;
    fn->data = syntax;
    fn->name = syntax->table_name;
    fn->args = {IB_BIGINT};
    fn->table.base.positional = 1;
    fn->desc.kind = IB_TABLE;
    fn->desc.flags = IB_DYNAMIC_SCHEMA;
    fn->desc.state_size = sizeof(Scan *);
    fn->desc.scalar = start<false>;
    fn->desc.init = start<true>;
    fn->desc.update = fetch;
    fn->desc.destroy = close;
    m.add(std::move(fn));
}

// If the package exports its own parser, it can apply arbitrary grammar
// changes without sharing any grammar or AST nodes with Iceblood.
using Compile = Shared (*)(const std::vector<void *> &);
using Dialect = Shared (*)(void *, const void *);
struct Parser {
    std::vector<Owned> statements;
    Options options;
    Shared grammar;
};
using ParseQuery = void (*)(Parser *, const std::string &);
static_assert(sizeof(Parser) == 96);
template<class F> F symbol(Module &m, const char *name) {
    return reinterpret_cast<F>(package_symbol(m, name));
}
ParseQuery query_parser(Module &m) {
    return symbol<ParseQuery>(m, "_ZN6duckdb6Parser10ParseQueryERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE");
}
Compile compiler(Module &m) {
    return symbol<Compile>(m, "_ZN6duckdb15CompiledGrammar6CreateERKNS_6vectorISt17reference_wrapperINS_16GrammarExtensionEELb1ESaIS4_EEE");
}
Dialect dialect_compiler(Module &m) {
    return symbol<Dialect>(m, "_ZN6duckdb16DialectExtension18GetCompiledGrammarERKNS_13ClientContextE");
}
Reply Syntax::before(const std::string &mode, const std::string &sql) {
    Context context(module, Context::Role::bind);
    Options opt;
    opt.client = context.client();
    opt.extensions = at<void *>(module.db, module.version == "v2.0.0" ? 1600 : 1656);
    opt.mode = mode == "STRICT" ? 2 : 1;
    auto base = symbol<Shared (*)()>(module, "_ZN6duckdb15CompiledGrammar14DefaultGrammarEv");
    if (base) opt.grammar = base();
    Reply last;
    for (const auto &entry : parsers) {
        if (!entry.override_parser) continue;
        auto result = reinterpret_cast<Replace>(entry.override_parser)(entry.info.get(), sql, opt);
        if (!result.status) {
            auto rendered = render(result.statements);
            if (module.name == "yardstick") {
                auto warn = [&](const std::string &message) { grammar::yardstick_warning(module, message); };
                if (auto inner = grammar::yardstick_query(rendered, warn)) return inner;
            }
            return rendered;
        }
        if (result.status > 2) throw std::runtime_error("invalid parser override result");
        // The host must let later packages claim even after a strict error.
        if (result.status == 2 && opt.mode == 2)
            last = "!0:" + (result.error.raw.empty() ? result.error.message : result.error.raw);
        else last = "?";
    }
    return last;
}

// A compiled grammar can contain package-owned matchers. Its rules must
// all live in the same worker, in the order supplied by the connection.
std::vector<void *> selected_rules(const Syntax &state, const std::string &key) {
    std::vector<void *> selected;
    size_t pos = 0;
    while (pos < key.size()) {
        auto end = key.find('\n', pos);
        auto it = state.grammars.find(key.substr(pos, end - pos));
        if (it == state.grammars.end()) return {};
        auto *ptr = it->second.get();
        if (std::find(selected.begin(), selected.end(), ptr) != selected.end())
            throw std::runtime_error("duplicate grammar extension " + it->first);
        selected.push_back(ptr);
        if (end == key.npos) break;
        pos = end + 1;
    }
    return selected;
}

bool cast_choices(const Changes &changes, Edits &out) {
    try {
        return grammar::peg::Phrases{}.compile(changes, out.casts);
    } catch (const grammar::peg::Invalid &) {
        return false; // May require an extension's private grammar.
    }
}

void append(Edits &out, const Edits &next) {
    if ((out.actions | next.actions) & grammar::semantic && (out.actions | next.actions) & grammar::dax)
        throw std::runtime_error("conflicting SHOW SEMANTIC grammars");
    if (next.graph) out.graph = next.graph;
    if (next.commands) out.commands = next.commands;
    out.actions |= next.actions;
    out.pipeline |= next.pipeline;
    for (auto &[word, canonical] : next.casts) {
        auto it = out.casts.emplace(word, canonical);
        if (!it.second && it.first->second != canonical)
            throw std::runtime_error("conflicting grammar keyword " + word);
    }
}

Edits selected_edits(const Syntax &state, const std::vector<void *> &rules) {
    Edits edits;
    for (auto *rule : rules) append(edits, state.grammar_edits.at(at<std::string>(rule, 8)));
    return edits;
}

std::string scalar_rewrite(Module &, const std::string &, const std::string &);

Reply Syntax::selected(bool dialect, const std::string &key, const std::string &sql) {
    void *target = nullptr;
    std::vector<void *> rules;
    if (dialect) {
        for (auto &d : dialects) {
            if (IdentifierEqual{}(at<std::string>(d.get(), 8), key)) { target = d.get(); break; }
        }
        if (!target) return {};
        if (module.name == "genzql" && type_key(key) == "genzql_unc" &&
            (!dialect_compiler(module) || !query_parser(module))) {
            if (sql.empty()) {
                for (auto &fn : module.functions) {
                    if (fn->name == "translate_for_unc" && fn->desc.kind == IB_SCALAR && fn->desc.scalar &&
                        fn->desc.result == IB_VARCHAR && fn->args.size() == 1 && fn->args.front() == IB_VARCHAR)
                        return "available";
                }
                throw std::runtime_error("missing genzql translator");
            }
            return scalar_rewrite(module, "translate_for_unc", sql);
        }
        if (!dialect_compiler(module) || !query_parser(module)) {
            if (!sql.empty()) return {};
            if (!dialect_edits.count(key)) {
                Context context(module, Context::Role::bind);
                duckdb::ParsedGrammar grammar;
                struct Input { duckdb::ParsedGrammar &grammar; void *client; } input{grammar, context.client()};
                using Apply = void (*)(void *, Input &);
                at<Apply>(at<void *>(target), 16)(target, input);
                Edits edits;
                if (!cast_choices(grammar.edits, edits))
                    throw std::runtime_error("dialect changes require a package-exported PEG parser");
                dialect_edits.emplace(key, std::move(edits));
            }
            return "available";
        }
    } else {
        rules = selected_rules(*this, key);
        if (rules.empty()) return {};
        if (!compiler(module) || !query_parser(module)) {
            if (!sql.empty()) return {}; // Apply edits only on host parse failure.
            selected_edits(*this, rules); // Check conflicts before committing SET.
            return "available";
        }
    }
    Context context(module, Context::Role::bind);
    auto offset = module.version == "v2.0.0" ? 80 : 104;
    Parser parser{};
    auto &opt = parser.options;
    opt.client = context.client();
    if (dialect) {
        opt.grammar = dialect_compiler(module)(target, opt.client);
        at<Reply>(opt.client, offset + 376) = key;
    } else {
        auto &active = at<std::vector<std::string>>(opt.client, offset + 416);
        active.clear();
        for (auto *rule : rules) active.push_back(at<std::string>(rule, 8));
        opt.grammar = compiler(module)(rules);
        at<Shared>(opt.client, offset + 440) = opt.grammar;
    }
    if (!opt.grammar) throw std::runtime_error("failed to compile selected SQL grammar");
    if (sql.empty()) return "available"; // Validate before committing SET.
    query_parser(module)(&parser, sql);
    return render(parser.statements);
}

// Recognize a chain of query stages by its declared productions. An
// arbitrary PEG edit cannot be treated as a pipeline just because its
// delimiter occurs in the input.
enum StageFlag : uint8_t {
    basic = 1, query_stage = 2, extend_stage = 4, set_stage = 8, drop_stage = 16,
    rename_stage = 32, delimited = 64, copy_stage = 128
};
uint8_t query_pipeline(const Changes &changes) {
    std::unordered_map<std::string, std::string> rules;
    for (auto &change : changes) {
        if (change.kind != 0 && change.kind != 5) continue;
        auto prefix = change.name + " <- ";
        if (change.definition.compare(0, prefix.size(), prefix) == 0)
            rules[change.name] = change.definition.substr(prefix.size());
    }
    for (auto &[name, body] : rules) {
        if (body != "WithClause? SelectSetOpChain ResultModifiers?") continue;
        for (auto &[stage, operation] : rules) {
            if (operation.compare(0, 5, "'|>' ") != 0 || !rules.count(operation.substr(5))) continue;
            auto choices = " / " + rules.at(operation.substr(5)) + " / ";
            for (auto &[pipeline, recipe] : rules) {
                if (recipe != name + " " + stage + "*") continue;
                uint8_t supported = basic;
                for (auto &[rule, definition] : rules) {
                    if (definition == "'|' " + pipeline + " '|'") supported |= delimited;
                    if (choices.find(" / " + rule + " / ") == choices.npos) continue;
                    if (definition == "'EXTEND' TargetList WindowClause?") supported |= extend_stage;
                    if (definition.rfind("'SET' List(", 0) == 0) supported |= set_stage;
                    if (definition.rfind("'DROP' List(", 0) == 0) supported |= drop_stage;
                    if (definition.rfind("'RENAME' List(", 0) == 0) supported |= rename_stage;
                    if (definition == "'COPY'? 'TO' CopyFileName CopyOptions?") supported |= copy_stage;
                    if (definition.find(" ResultModifiers?") != definition.npos) supported |= query_stage;
                }
                return supported;
            }
        }
    }
    return 0;
}

using Stage = std::vector<std::string>;
using Stages = std::vector<Stage>;

// Subexpressions and quoted names are already atomic. A stage changes
// all its columns at once, so SET a=b, b=a sees both original columns.
std::string star_edits(const Stage &stage, const std::string &op) {
    std::string text = op == "set" ? "REPLACE (" : op == "rename" ? "RENAME (" : "EXCLUDE (";
    auto invalid = [&] { throw std::runtime_error("invalid " + op + " pipeline stage"); };
    if (stage.size() < 2) invalid();
    for (size_t i = 1; i < stage.size();) {
        if (i > 1) text += ", ";
        auto &name = stage[i++];
        if (name == ",") invalid();
        if (op == "set") {
            if (i == stage.size() || stage[i++] != "=" || i == stage.size() || stage[i] == ",") invalid();
            while (i < stage.size() && stage[i] != ",") text += " " + stage[i++];
            text += " AS " + name;
        } else {
            text += name;
            if (op == "rename") {
                if (i < stage.size() && type_key(stage[i]) == "as") ++i;
                if (i == stage.size() || stage[i] == ",") invalid();
                text += " AS " + stage[i++];
            }
        }
        if (i < stage.size() && stage[i++] != ",") invalid();
    }
    return text + ")";
}

// WITH belongs to the whole chain. Each parenthesized group is already
// one token, including CTE column lists, USING KEY lists and CTE bodies.
size_t pipeline_with(const Stage &source) {
    if (source.empty() || type_key(source.front()) != "with") return 0;
    size_t i = 1;
    auto take = [&](const char *word) {
        if (i == source.size() || type_key(source[i]) != word) return false;
        ++i;
        return true;
    };
    auto group = [&] {
        if (i == source.size() || source[i].front() != '(') return false;
        ++i;
        return true;
    };
    take("recursive");
    do {
        if (i == source.size()) return 0;
        ++i; // CTE name
        group();
        if (take("using") && (!take("key") || !group())) return 0;
        if (!take("as")) return 0;
        take("not");
        take("materialized");
        if (!group()) return 0;
    } while (take(","));
    return i;
}

Reply pipeline(Stages &stages, uint8_t supported, bool &changed, bool top = false) {
    auto &source = stages.front();
    // Only the host reads the PREPARE name, parameter list and destination.
    bool prepared = top && (supported & query_stage) && stages.size() > 1 && source.size() > 3 &&
                    type_key(source.front()) == "prepare" && type_key(source[2]) == "as";
    if (prepared) source.erase(source.begin(), source.begin() + 3);
    if ((supported & delimited) && !stages.front().empty() && stages.front().front() == "|") {
        if (stages.back().empty() || stages.back().back() != "|" ||
            (stages.size() == 1 && stages.front().size() < 3)) return {};
        stages.back().pop_back();
        stages.front().erase(stages.front().begin());
        changed = true;
    }
    std::string prefix, alias, sql;
    if (stages.size() > 1) {
        auto count = pipeline_with(source);
        if (count >= source.size()) return {};
        for (size_t j = 0; j < count; ++j) prefix += source[j] + " ";
        source.erase(source.begin(), source.begin() + count);
    }
    for (size_t i = 0; i < stages.size(); ++i) {
        auto &stage = stages[i];
        if (stage.empty()) {
            if (stages.size() == 1) return "";
            throw std::runtime_error("missing query pipeline stage");
        }
        auto op = type_key(stage.front());
        if (i) {
            if ((op == "to" || op == "copy") && (supported & copy_stage)) {
                if (!top || i + 1 != stages.size())
                    throw std::runtime_error("COPY TO requires the final stage of a top-level pipeline");
                // Return only a query. The host reparses the original TO
                // clause, so a worker cannot supply an output destination.
                return "@copy:" + prefix + sql;
            }
            // FROM first preserves the source order of positional parameters.
            sql = "FROM (" + sql + ")";
            if (op == "as") {
                // A standalone AS stage gives subsequent stages a qualifier.
                // The column list is applied once. An inline AS scopes only
                // the current FROM and ends any previously carried alias.
                bool alone = stage.size() == 2 || (stage.size() == 3 && stage[2].front() == '(');
                alias = alone ? " AS " + stage[1] : "";
            } else sql += alias;
            if (op == "distinct" && stage.size() == 1) {
                sql += " SELECT DISTINCT *";
                continue;
            }
            if (op == "extend" && (supported & extend_stage)) {
                if (stage.size() == 1) throw std::runtime_error("invalid extend pipeline stage");
                sql += " SELECT *,";
                for (size_t j = 1; j < stage.size(); ++j) sql += " " + stage[j];
                continue;
            }
            if ((op == "set" && (supported & set_stage)) || (op == "drop" && (supported & drop_stage)) ||
                (op == "rename" && (supported & rename_stage))) {
                sql += " SELECT * " + star_edits(stage, op);
                continue;
            }
            if (op != "select" && op != "where" && op != "group" && op != "having" &&
                op != "qualify" && op != "order" && op != "limit" && op != "offset") {
                if (!(supported & query_stage)) return {};
                // The host parser consumes the whole FROM tail, including
                // joins, their predicates and any set-operation modifiers.
                if (op != "as" && op != "join" && op != "inner" && op != "left" && op != "right" &&
                    op != "full" && op != "outer" && op != "cross" && op != "semi" && op != "anti" &&
                    op != "natural" && op != "asof" && op != "positional" && op != "," && op != "pivot" &&
                    op != "unpivot" && op != "using" && op != "tablesample" && op != "window" &&
                    op != "union" && op != "intersect" && op != "except" && op != "fetch") return {};
            }
        }
        bool sample_tail = false;
        for (auto &word : stage) {
            if (i && (supported & query_stage)) {
                // A stage may end in TABLESAMPLE after the SELECT list or
                // filters, where host SQL spells it USING SAMPLE.
                auto key = type_key(word);
                if (key == "select" || key == "where" || key == "group" || key == "having" ||
                    key == "qualify" || key == "window") sample_tail = true;
                if (key == "union" || key == "intersect" || key == "except") sample_tail = false;
                if (sample_tail && key == "tablesample") {
                    sql += " USING SAMPLE";
                    continue;
                }
            }
            sql += " " + word;
        }
    }
    return (prepared ? "@prepare:" : "") + prefix + sql;
}

// Group delimiters before splitting a chain. A CTE, scalar subquery or
// table subquery has its own stages. AS inside a nested group doesn't
// turn a call in its parent into a cast.
struct Group {
    char close = 0;
    Stages stages{1};
    bool has_as = false;
};

Reply rewrite(const Edits &edits, const std::vector<Token> &tokens) {
    std::vector<Group> stack(1);
    bool changed = false;
    size_t separators = 0;
    for (auto &token : tokens) {
        auto &word = token.text;
        if (token.type == 7) {
            if (&token != &tokens.back()) return {};
            break;
        }
        auto &group = stack.back();
        if (word == "(" || word == "[" || word == "{") {
            if (stack.size() >= 128) return {};
            stack.emplace_back();
            stack.back().close = word == "(" ? ')' : word == "[" ? ']' : '}';
        } else if (word == ")" || word == "]" || word == "}") {
            if (group.close != word[0]) return {};
            auto sql = pipeline(group.stages, edits.pipeline, changed);
            if (!sql) return {};
            auto &outer = stack[stack.size() - 2].stages.back();
            if (word == ")" && group.has_as && !edits.casts.empty()) {
                std::string phrase;
                auto matched = edits.casts.end();
                auto first = outer.size();
                for (auto i = first; i && phrase.size() <= 256;) {
                    --i;
                    if (outer[i].size() > 128 || (i && outer[i - 1] == ".")) break;
                    phrase = outer[i] + (phrase.empty() ? "" : " ") + phrase;
                    auto found = edits.casts.find(phrase);
                    if (found != edits.casts.end()) {
                        matched = found;
                        first = i;
                    }
                }
                if (matched != edits.casts.end()) {
                    outer.resize(first);
                    outer.push_back(matched->second);
                    changed = true;
                }
            }
            auto open = word == ")" ? "(" : word == "]" ? "[" : "{";
            outer.push_back(open + *sql + " " + word);
            stack.pop_back();
        } else if (edits.pipeline && token.type == 4 && word == "|>") {
            if (group.close && group.close != ')') return {};
            if (++separators >= 128) throw std::runtime_error("too many query pipeline stages");
            group.stages.emplace_back();
            changed = true;
        } else {
            if (token.type == 1 && type_key(word) == "as") group.has_as = true;
            group.stages.back().push_back(word);
        }
    }
    if (stack.size() != 1) return {};
    auto sql = pipeline(stack.front().stages, edits.pipeline, changed, true);
    if (!changed) return {};
    return sql;
}

#include "grammar_packages.hpp"

// Use the package's SQL translator, including its tokenizer and transform
// callbacks. The host accepts only one read-only statement as the result.
std::string scalar_rewrite(Module &module, const std::string &name, const std::string &sql) {
    for (auto &fn : module.functions) {
        if (fn->name != name || fn->desc.kind != IB_SCALAR || fn->desc.result != IB_VARCHAR ||
            fn->args.size() != 1 || fn->args.front() != IB_VARCHAR || !fn->desc.scalar ||
            (fn->desc.flags & (IB_VARIADIC | IB_EXPRESSION_NAMES))) continue;
        ib_string input{sql.data(), sql.size()}, result{};
        uint8_t given = 1, valid = 0;
        ib_vector arg{IB_VARCHAR, &input, &given}, out{IB_VARCHAR, &result, &valid};
        uint64_t literal = 1;
        char error[IB_ERROR_SIZE]{};
        struct Frame {
            ib_call_with_types data{};
            ~Frame() { if (data.base.release) data.base.release(data.base.owner); }
        } frame;
        frame.data.present = 1;
        auto &call = frame.data.base;
        call = {1, 1, &arg, &out, nullptr, &literal, fn.get(), error, nullptr, nullptr};
        if (!fn->desc.scalar(&call)) throw std::runtime_error(error);
        if (call.count != 1 || !valid || !result.data || !result.size || result.size > (1u << 29) ||
            std::memchr(result.data, 0, result.size))
            throw std::runtime_error("invalid grammar rewrite from " + name);
        return std::string(result.data, result.size);
    }
    throw std::runtime_error("missing SQL rewriter " + name);
}

Reply lower_actions(Module &module, unsigned actions, const std::vector<Token> &tokens) {
    if (actions & grammar::semantic) {
        if (auto sql = semantic_statement(module, tokens)) return sql;
    }
    if (!(actions & grammar::dax)) return grammar::lower(actions, tokens);
    auto sql = grammar::dax_statement(tokens);
    if (!sql) return grammar::lower(actions, tokens);
    auto rewritten = scalar_rewrite(module, "dax_sql_rewrite", *sql);
    if (rewritten == *sql) return grammar::lower(actions, tokens);
    return rewritten;
}

Reply lower(Syntax &state, bool dialect, const std::string &selection, const std::vector<Token> &tokens,
            bool before, std::string_view source) {
    if (dialect) {
        auto it = state.dialect_edits.find(selection);
        if (it == state.dialect_edits.end()) return {};
        if (it->second.actions) return grammar::lower(it->second.actions, tokens);
        return rewrite(it->second, tokens);
    }
    if (state.grammar_edits.empty() || selection == "-") return {};
    auto apply = [&](const Edits &edits) -> Reply {
        if (edits.commands && !before) {
            grammar::Input in(tokens);
            grammar::peg::Match match{*edits.commands, in};
            if (in.end && match.rule("BoilstreamStatement", 0) == in.end &&
                match.rule("BoilstreamHelp", 1) == 2 && in.key(0) == "boilstream") {
                if (in.end != 2) throw std::runtime_error("boilstream_help: expected 0 string arguments");
                return pragma_query(state.module, "boilstream_help");
            }
        }
        if (edits.graph) {
            grammar::Input in(tokens);
            if (before) {
                if (auto sql = grammar::graph_tables(in, *edits.graph)) return sql;
            } else if (auto sql = grammar::graph_source(in, source)) return sql;
        }
        return before ? lower_actions(state.module, edits.actions, tokens) : rewrite(edits, tokens);
    };
    if (!selection.empty()) {
        auto rules = selected_rules(state, selection);
        if (rules.empty()) return {};
        auto edits = selected_edits(state, rules);
        if (before && (edits.actions & grammar::yardstick)) {
            grammar::Input in(tokens);
            if (in.end && in.query(0)) {
                auto sql = state.before("FALLBACK", in.join(0, in.end));
                if (sql && *sql != "?") return sql;
            }
        }
        return apply(edits);
    }
    // A connection-open callback may have selected its own grammar.
    Context context(state.module, Context::Role::bind);
    auto config = state.module.version == "v2.0.0" ? 80 : 104;
    auto &names = at<std::vector<std::string>>(context.client(), config + 416);
    if (names.empty()) return {};
    Edits edits;
    for (auto &name : names) {
        auto it = state.grammar_edits.find(name);
        if (it == state.grammar_edits.end()) return {};
        append(edits, it->second);
    }
    return apply(edits);
}
}

bool has_statement_parser(Module &m) {
    return query_parser(m) && package_symbol(m, "_ZN6duckdb15CompiledGrammar14DefaultGrammarEv");
}

Owned parse_statement(Module &m, void *client, const std::string &sql) {
    auto parse = query_parser(m);
    auto grammar = symbol<Shared (*)()>(m, "_ZN6duckdb15CompiledGrammar14DefaultGrammarEv");
    if (!parse || !grammar) return simple_select(sql);
    Parser parser{};
    parser.options.client = client;
    parser.options.grammar = grammar();
    if (!parser.options.grammar) return {};
    try {
        parse(&parser, sql);
    } catch (const std::exception &) {
        // A host query outside the package's grammar has no package AST.
        return {};
    }
    if (parser.statements.size() != 1) return {};
    return std::move(parser.statements.front());
}

namespace {
// Only associate a SQL transform with productions attached at their
// declared entry points. A homonymous, unreachable rule has no effect.
bool package_rules(const std::string &name, const Changes &changes, Edits &edits) {
    bool graph = type_key(name) == "quack_weave";
    if (!graph && type_key(name) != "boilstream") return false;
    auto program = std::make_shared<grammar::peg::Program>();
    auto has = [&](int kind, const std::string &rule, const std::string &definition) {
        return std::any_of(changes.begin(), changes.end(), [&](auto &change) {
            return change.kind == kind && change.name == rule && change.definition == definition;
        });
    };
    if (graph) {
        if (!has(2, "Statement", "QwStandalone") || !has(2, "InnerTableRef", "QwGraphTable") ||
            !has(0, "QwStandalone", "QwStandalone <- 'MATCH' QwGraphToken+") ||
            !has(7, "QwGraphToken", "") ||
            !has(0, "QwGraphTable", "QwGraphTable <- 'GRAPH_TABLE' '(' Identifier 'MATCH' QwPgqVertex "
                                   "QwPgqStep* WhereClause? 'COLUMNS' '(' TargetList ')' ')' TableAlias?") ||
            !has(0, "QwPgqVertex", "QwPgqVertex <- '(' Identifier ':' Identifier ')'") ||
            !has(0, "QwPgqEdge", "QwPgqEdge <- '[' Identifier ':' Identifier ']'") ||
            !has(0, "QwPgqStep", "QwPgqStep <- '-' QwPgqEdge '->' QwPgqVertex")) return false;
    } else if (!has(2, "Statement", "BoilstreamStatement") ||
               !has(0, "BoilstreamCommand", "BoilstreamCommand <- 'BOILSTREAM' BoilstreamVerb StringLiteral*") ||
               !has(0, "BoilstreamHelp", "BoilstreamHelp <- 'HELP'")) return false;
    try {
        for (auto &change : changes)
            if (change.kind == 0) program->apply(change);
    } catch (const grammar::peg::Invalid &) {
        return false;
    }
    if (graph) edits.graph = std::move(program);
    else edits.commands = std::move(program);
    return true;
}
}

void publish_syntax(Module &m, const std::vector<ParserHook> &parsers, const std::vector<Shared> &dialects,
                    const Names<Shared> &grammars) {
    if (parsers.empty() && dialects.empty() && grammars.empty()) return;
    auto state = std::make_shared<Syntax>(m);
    state->parsers = parsers;
    bool overrides = false, plans = false, token_edits = false;
    for (auto &entry : parsers) {
        if (entry.parse && !entry.plan) m.skip(m.name, "parser extension has no plan callback");
        if (entry.parse && entry.plan) plans = true;
        if (entry.override_parser) overrides = true;
    }
    bool native = query_parser(m) && compiler(m);
    for (auto &[name, grammar] : grammars) {
        if (!grammar) throw std::runtime_error("null grammar extension");
        if (!native) {
            using GetChanges = Changes (*)(void *);
            auto changes = at<GetChanges>(at<void *>(grammar.get()), 16)(grammar.get());
            Edits edits;
            edits.pipeline = query_pipeline(changes);
            if (!edits.pipeline && (edits.actions = grammar::recognize(changes, name))) {
                token_edits = true;
                if (edits.actions & grammar::semantic) m.skip(name, "explicit semantic_view queries and local definitions only, catalog binding required");
                else if (edits.actions & grammar::dax) m.skip(name, "read-only semantic metadata and model queries only");
                else if (edits.actions & grammar::scenario) m.skip(name, "local scenario registry operations and single-mutation WHAT IF require catalog support, no ATTACH or MERGE");
                else if (edits.actions & grammar::similarity) m.skip(name, "selected similarity expressions, metadata, material searches and BOM queries only");
                else if (edits.actions & grammar::yardstick) m.skip(name, "only single-query Yardstick parser overrides");
                else if (edits.actions & (grammar::amox | grammar::onnx)) m.skip(name, "implicit GIVEN names require a host-renderable expression");
                else if (edits.actions & grammar::forecast_call) m.skip(name, "computed TIMESTRAL_FORECAST partition keys require a host-renderable expression");
                else if (!(edits.actions & grammar::interval)) m.skip(name, "MCP, decision tree DDL and semantic expressions nested beyond 32 levels");
            } else if (!edits.pipeline && package_rules(name, changes, edits)) {
                if (edits.graph) {
                    token_edits = true;
                    m.skip(name, "only parameter-free MATCH and GRAPH_TABLE with property projections and simple filters");
                } else m.skip(name, "only BOILSTREAM HELP, no authentication, registration or catalog commands");
            } else if (!edits.pipeline && !cast_choices(changes, edits)) {
                m.skip(name, "grammar changes require a package-exported PEG parser");
                continue;
            }
            state->grammar_edits.emplace(name, std::move(edits));
        }
        state->grammars.emplace(name, grammar);
    }
    for (auto &dialect : dialects) {
        if (query_parser(m) && dialect_compiler(m)) state->dialects.push_back(dialect);
        else if (m.name == "genzql" && type_key(at<std::string>(dialect.get(), 8)) == "genzql_unc") {
            // translate_for_unc compiles only the tolerant dialect. Strict
            // genzql additionally checks the original grammar spans.
            state->dialects.push_back(dialect);
        } else if (std::get_deleter<ImportedDialect>(dialect)) {
            m.skip(at<std::string>(dialect.get(), 8), "only finite CAST and TRY_CAST keyword productions in imported dialects");
            state->dialects.push_back(dialect);
        } else if ((m.name == "anofox_scenario" || m.name == "anofox_similarity") &&
                   state->grammar_edits.count(at<std::string>(dialect.get(), 8))) {
            // These packages publish the same productions as an opt-in
            // grammar and as a dialect. Never pass them a private PEG tree.
            auto &name = at<std::string>(dialect.get(), 8);
            state->dialect_edits[name] = state->grammar_edits.at(name);
            state->dialects.push_back(dialect);
        } else if (m.name == "anofox_decide" && type_key(at<std::string>(dialect.get(), 8)) == "decide") {
            // Its ApplyGrammarChanges expects its own private ParsedGrammar.
            // Use the public SQL compiler functions for the read-only forms.
            token_edits = true;
            state->dialect_edits["decide"].actions = grammar::decide_sql;
            state->dialects.push_back(dialect);
            m.skip("decide", "DECIDE supports SELECT templates and simple semantic join sources");
        } else m.skip(m.name, "dialect changes require a package-exported PEG parser");
    }
    if (parsers.empty() && state->grammars.empty() && state->dialects.empty()) return;
    m.syntax_state = state;
    if (plans) add_scan(m, state);
    add_hook(m, "syntax", [state, overrides, token_edits](const std::string &action, const std::string &key, const std::string &payload) -> Reply {
        if (action == "token_edits" && token_edits) return "available";
        if (action == "lower_dialect" && token_edits && state->dialect_edits.count(key) &&
            state->dialect_edits.at(key).actions) return lower(*state, true, key, unpack(payload), true);
        if (action == "lower" && token_edits) return lower(*state, false, key, unpack(payload), true);
        if (action == "setting") {
            if (overrides && key == "allow_parser_override_extension") return "Allow extensions to override the current parser.";
            if (!state->dialects.empty() && key == "current_dialect") return "SQL dialect for this connection.";
            if (!state->grammars.empty() && key == "active_grammar_extensions") return "Grammar extensions for this connection.";
            return {};
        }
        state->pending.reset();
        if (action == "before" && overrides) return state->before(key, payload);
        if (action == "dialect" || action == "grammars") return state->selected(action == "dialect", key, payload);
        if (action == "fallback" || action == "dialect_fallback")
            return state->fallback(action == "dialect_fallback", key, payload);
        return {};
    });
}
}

// Dynamically linked packages share the registry populated directly by
// statically linked packages. The caller passes the shared owner by value.
namespace duckdb {
struct DBConfig;
struct DatabaseInstance;
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
struct GrammarExtension {
    __attribute__((visibility("default"))) static void Register(DatabaseInstance &, shared_ptr<GrammarExtension>);
};
struct DialectExtension {
    __attribute__((visibility("default"))) static void Register(DBConfig &, shared_ptr<DialectExtension>);
};
void GrammarExtension::Register(DatabaseInstance &db, shared_ptr<GrammarExtension> ext) {
    if (!ext.value) throw std::runtime_error("null grammar extension");
    auto name = ibcpp::at<std::string>(ext.value.get(), 8);
    ibcpp::add_grammar(ibcpp::connection_module(&db), name, std::move(ext.value));
}
void DialectExtension::Register(DBConfig &config, shared_ptr<DialectExtension> ext) {
    if (!ext.value) throw std::runtime_error("null dialect extension");
    auto *db = reinterpret_cast<unsigned char *>(&config) - 16;
    // Tag only the dynamic registration path. A package that populated the
    // registry itself may dereference its private ParsedGrammar layout.
    auto *raw = ext.value.get();
    ibcpp::add_dialect(ibcpp::connection_module(db), {raw, ibcpp::ImportedDialect{std::move(ext.value)}});
}
}
