#include "syntax.hpp"
#include "aliases.hpp"
#include "constants.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "tables.hpp"

#include <algorithm>
#include <charconv>
#include <unistd.h>

namespace ibcpp {
namespace {
using Shared = std::shared_ptr<void>;
using Owned = std::unique_ptr<void, Destroy>;
using Reply = std::optional<std::string>;
struct Token { std::string text; int type; };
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
std::vector<Token> unpack(const std::string &encoded) {
    std::vector<Token> tokens;
    auto pos = encoded.data(), end = pos + encoded.size();
    while (pos < end) {
        auto type = *pos++ - '0';
        size_t size = 0;
        auto length = std::from_chars(pos, end, size);
        if (type < 1 || type > 7 || type == 6 || !size || length.ec != std::errc() ||
            length.ptr == end || *length.ptr != ':' || size > size_t(end - length.ptr - 1))
            throw std::runtime_error("invalid statement token");
        pos = length.ptr + 1;
        std::string text(pos, size);
        if (type == 1 && !parser_keyword(type_key(text))) type = 5;
        tokens.push_back({std::move(text), type});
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
Reply active_pipeline(Syntax &, const std::string &, const std::vector<Token> &);

struct Syntax {
    Module &module;
    std::vector<ParserHook> parsers;
    std::vector<Shared> dialects;
    Names<Shared> grammars;
    // The next parser invocation invalidates an unopened statement.
    // A prepared scan consumes its opaque ticket exactly once.
    uint64_t ticket = 0;
    std::string table_name;
    std::shared_ptr<Function> pending;

    explicit Syntax(Module &m) : module(m), table_name("__ib_statement_" + m.name) {}

    Reply fallback(const std::string &selection, const std::string &payload) {
        auto tokens = unpack(payload);
        if (tokens.empty()) return {};
        if (auto sql = active_pipeline(*this, selection, tokens)) return sql;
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
            auto plan = std::shared_ptr<Plan>(new Plan(reinterpret_cast<Planner>(entry.plan)(
                entry.info.get(), context.client(), std::move(parsed.data))));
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
        if (!result.status) return render(result.statements);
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

Reply Syntax::selected(bool dialect, const std::string &key, const std::string &sql) {
    void *target = nullptr;
    std::vector<void *> rules;
    if (dialect) {
        for (auto &d : dialects) {
            if (IdentifierEqual{}(at<std::string>(d.get(), 8), key)) { target = d.get(); break; }
        }
        if (!target) return {};
    } else {
        rules = selected_rules(*this, key);
        if (rules.empty()) return {};
        if (!compiler(module) || !query_parser(module)) {
            // A recognized pipeline is lowered only on host parse failure.
            return sql.empty() ? Reply("available") : Reply{};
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

// GrammarExtension::GetChanges returns structured edits with owning
// std::function objects. Only the package's own PEG implementation may
// call their transformer and matcher factories.
struct Change {
    uint8_t kind;
    std::string name, definition;
    std::function<void()> transform, cursor, matcher;
    bool collapsible, suppress;
};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(sizeof(Change) == 176 && offsetof(Change, transform) == 72);
#pragma GCC diagnostic pop
using Changes = std::vector<Change> (*)(void *);

// Recognize a chain of query stages by its declared productions. An
// arbitrary PEG edit cannot be treated as a pipeline just because its
// delimiter occurs in the input.
bool query_pipeline(void *grammar) {
    auto changes = at<Changes>(at<void *>(grammar), 16)(grammar);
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
            for (auto &[pipeline, recipe] : rules)
                if (recipe == name + " " + stage + "*") return true;
        }
    }
    return false;
}

Reply pipeline(const std::vector<Token> &tokens) {
    std::vector<std::vector<std::string>> stages(1);
    int depth = 0;
    for (auto &token : tokens) {
        if (token.type == 7) {
            if (&token != &tokens.back()) return {};
            break;
        }
        if (token.text == "(" || token.text == "[" || token.text == "{") ++depth;
        if (token.text == ")" || token.text == "]" || token.text == "}") --depth;
        if (depth < 0) return {};
        if (!depth && token.type == 4 && token.text == "|>") {
            if (stages.size() >= 128) throw std::runtime_error("too many query pipeline stages");
            stages.emplace_back();
        } else stages.back().push_back(token.text);
    }
    if (stages.size() == 1 || depth || stages.front().empty()) return {};
    std::string sql;
    for (size_t i = 0; i < stages.size(); ++i) {
        auto &stage = stages[i];
        if (stage.empty()) throw std::runtime_error("missing query pipeline stage");
        auto op = type_key(stage.front());
        if (i) {
            if (op == "distinct" && stage.size() == 1) {
                sql = "SELECT DISTINCT * FROM (" + sql + ")";
                continue;
            }
            if (op != "select" && op != "where" && op != "group" && op != "having" &&
                op != "qualify" && op != "order" && op != "limit" && op != "offset") return {};
            sql = "FROM (" + sql + ")";
        }
        for (auto &word : stage) sql += " " + word;
    }
    return sql;
}

Reply active_pipeline(Syntax &state, const std::string &selection, const std::vector<Token> &tokens) {
    if (state.grammars.empty() || (compiler(state.module) && query_parser(state.module))) return {};
    if (selection == "-") return {};
    if (!selection.empty()) {
        if (selected_rules(state, selection).empty()) return {};
        return pipeline(tokens);
    }
    Context context(state.module, Context::Role::bind);
    auto *client = context.client();
    // A connection-open callback may have selected its own grammar.
    auto config = state.module.version == "v2.0.0" ? 80 : 104;
    for (auto &name : at<std::vector<std::string>>(client, config + 416))
        if (state.grammars.count(name)) return pipeline(tokens);
    return {};
}
}

Owned parse_statement(Module &m, void *client, const std::string &sql) {
    auto parse = query_parser(m);
    auto grammar = symbol<Shared (*)()>(m, "_ZN6duckdb15CompiledGrammar14DefaultGrammarEv");
    if (!parse || !grammar) return {};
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

void publish_syntax(Module &m, const std::vector<ParserHook> &parsers, const std::vector<Shared> &dialects,
                    const Names<Shared> &grammars) {
    if (parsers.empty() && dialects.empty() && grammars.empty()) return;
    auto state = std::make_shared<Syntax>(m);
    state->parsers = parsers;
    bool overrides = false, plans = false;
    for (auto &entry : parsers) {
        if (entry.parse && !entry.plan) m.skip(m.name, "parser extension has no plan callback");
        if (entry.parse && entry.plan) plans = true;
        if (entry.override_parser) overrides = true;
    }
    bool native = query_parser(m) && compiler(m);
    for (auto &[name, grammar] : grammars) {
        if (!grammar) throw std::runtime_error("null grammar extension");
        if (!native && !query_pipeline(grammar.get())) {
            m.skip(name, "grammar changes require a package-exported PEG parser");
            continue;
        }
        if (!native) m.skip(name, "only top-level SELECT, filter, ordering, grouping and DISTINCT pipeline stages");
        state->grammars.emplace(name, grammar);
    }
    if (!dialects.empty()) {
        if (query_parser(m) && dialect_compiler(m)) state->dialects = dialects;
        else m.skip(m.name, "dialect changes require a package-exported PEG parser");
    }
    if (parsers.empty() && state->grammars.empty() && state->dialects.empty()) return;
    m.syntax_state = state;
    if (plans) add_scan(m, state);
    add_hook(m, "syntax", [state, overrides](const std::string &action, const std::string &key, const std::string &payload) -> Reply {
        if (action == "setting") {
            if (overrides && key == "allow_parser_override_extension") return "Allow extensions to override the current parser.";
            if (!state->dialects.empty() && key == "current_dialect") return "SQL dialect for this connection.";
            if (!state->grammars.empty() && key == "active_grammar_extensions") return "Grammar extensions for this connection.";
            return {};
        }
        state->pending.reset();
        if (action == "before" && overrides) return state->before(key, payload);
        if (action == "dialect" || action == "grammars") return state->selected(action == "dialect", key, payload);
        if (action == "fallback") return state->fallback(key, payload);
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
    ibcpp::add_dialect(ibcpp::connection_module(db), std::move(ext.value));
}
}
