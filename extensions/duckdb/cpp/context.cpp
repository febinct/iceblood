#include "context.hpp"
#include "scan_filter_writer.hpp"
#include "profiling.hpp"
#include "expression_node.hpp"
#include "catalog.hpp"
#include "client_services.hpp"
#include "config_services.hpp"
#include "logging.hpp"
#include "constants.hpp"
#include "transactions.hpp"
#include "engine_services.hpp"
#include "filesystem.hpp"
#include "replacement.hpp"
#include "settings.hpp"
#include "types.hpp"
#include <atomic>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <unistd.h>

namespace ibcpp {
namespace {
uint8_t *checked(void *p) {
    if (!p) throw std::bad_alloc();
    return static_cast<uint8_t *>(p);
}
uint8_t *allocate(void *, uint64_t size) {
    return checked(std::malloc(size ? size : 1));
}
void release(void *, uint8_t *p, uint64_t) {
    std::free(p);
}
uint8_t *resize(void *, uint8_t *p, uint64_t, uint64_t size) {
    return checked(std::realloc(p, size ? size : 1));
}

using Shared = std::shared_ptr<void>;
using Weak = std::weak_ptr<void>;
using Index = std::optional<uint64_t>;
using Handles = std::vector<void *>;

// The registry is accessed inline by modules. Its map, lock and snapshot
// must all be constructed, even when no state has yet been registered.
struct Registry {
    std::mutex lock;
    std::unordered_map<std::string, Shared> states;
    Shared snapshot;
    std::atomic<bool> populated{false};
};

// Search entries gained a vector of parent schemas in 2.0.1. A package
// reads the default catalog directly from the second entry.
struct Schema {
    std::string catalog, name = "main";
    bool precedence = false;
};
struct NestedSchema : Schema {
    std::vector<std::string> parents;
};
static_assert(sizeof(Schema) == 72 && sizeof(NestedSchema) == 96);

template<class Entry> struct SearchPath {
    void *client;
    std::vector<Entry> paths, explicit_paths;
    SearchPath(void *context, const std::string &database, Module &module) : client(context), paths(3) {
        paths[0].catalog = "temp";
        paths[1].catalog = database;
        paths[2].catalog = "system";
        for (auto &name : extension_schemas(module)) {
            auto &entry = paths.emplace_back();
            entry.catalog = "system";
            entry.name = std::move(name);
        }
    }
};

// The package advances the generator itself. Both versions use PCG32's
// default stream and a mutable 64-bit state. Any initial state on that
// stream is valid, so seed it directly from the operating system.
struct RandomState {
    uint64_t increment = 1442695040888963407ULL;
    uint64_t word;
    RandomState() {
        if (getentropy(&word, sizeof(word)))
            throw std::runtime_error("cannot seed C++ extension random engine");
    }
};
struct RandomEngine {
    std::mutex lock;
    std::unique_ptr<RandomState> state = std::make_unique<RandomState>();
};
struct CurrentRandomEngine : RandomEngine {
    bool explicitly_seeded = false;
};
static_assert(sizeof(RandomEngine) == 56 && sizeof(CurrentRandomEngine) == 64);

template<class Engine> struct ClientData {
    Shared profiler, temporary;
    Names<Shared> prepared;
    std::unique_ptr<Engine> random = std::make_unique<Engine>();
    void *search_path = nullptr;
    std::string database;
    void *opener = nullptr, *files = nullptr, *buffers = nullptr, *query_log = nullptr;
};

struct ClientConfig {
    bool profiler = false;
    std::string format = "query_tree", path;
    std::vector<std::string> metrics{"*"};
    std::unordered_map<std::string, Value> rendering;
    const char *progress_disabled = nullptr;
    bool progress = false, print = true;
    int wait_ms = 2000;
    bool verify = false, replacements = true;
    std::vector<Shared> scans;
    uint64_t buffer_size = 10 << 20;
    Index memory_limit;
    std::function<void()> display;
    uint8_t coverage = 0;
    std::vector<std::pair<bool, Value>> settings;
    Names<Value> variables;
    std::function<void()> collector;
    std::optional<std::string> dialect;
    std::vector<std::string> grammars;
    Shared cached, connected;
};
static_assert(sizeof(ClientConfig) == 472);
static_assert(sizeof(ClientData<RandomEngine>) == 168 && sizeof(ClientData<CurrentRandomEngine>) == 168);

struct Error {
    bool set = false;
    uint8_t type = 0;
    std::string message, rendered;
    std::unordered_map<std::string, std::string> extra;
};
static_assert(sizeof(Error) == 128);

struct ClientPrefix {
    Weak self;
    Shared database;
    std::atomic<uint8_t> interrupt{0};
    Index deadline;
};
struct InternalClient : ClientPrefix {
    // Added in 2.0.1 for nested contexts.
    Shared parent;
    uint64_t depth = 0;
};
static_assert(sizeof(ClientPrefix) == 56 && sizeof(InternalClient) == 80);

template<class Prefix> struct Client : Prefix {
    std::unique_ptr<Registry> registry = std::make_unique<Registry>();
    Shared logger;
    ClientConfig config;
    using Data = ClientData<std::conditional_t<std::is_same_v<Prefix, ClientPrefix>, RandomEngine, CurrentRandomEngine>>;
    std::unique_ptr<Data> data = std::make_unique<Data>();
    void *transaction_owner = this;
    bool auto_commit = true, invalidate = false, rollback = false;
    void *transaction = nullptr;
    Error checkpoint;
    std::mutex lock;
    void *query = nullptr;
    std::atomic<double> progress{-1};
    std::atomic<uint64_t> rows{0}, total{0};
    uint64_t connection;
    uint8_t kind = 0;
    Weak attached;
    bool connected = false;

    // Owners follow the ABI fields. Release extension-defined state before
    // tearing down the services it could retain through a file handle.
    Shared path, opener, files, registration, active;
    ~Client() {
        registration.reset();
        // A prepared plan may own handles that borrow the client filesystem.
        data->prepared.clear();
        active.reset();
        registry.reset();
    }
};

template<class Prefix> Shared make_client(Module &module, Context::Role role, bool internal = false) {
    auto client = std::make_shared<Client<Prefix>>();
    client->self = client;
    client->kind = internal;
    auto &config = client->config;
    client->data->profiler = make_profiler(module, client.get(), role == Context::Role::connection,
                                           role == Context::Role::profile, config.profiler, config.format,
                                           config.metrics, client->query);
    client->database = Shared(module.catalog, module.db);
    client->logger = make_logger(module, false, client);
    if (module.files) {
        using Entry = std::conditional_t<std::is_same_v<Prefix, ClientPrefix>, Schema, NestedSchema>;
        auto database = refresh_catalog(module);
        client->path = std::make_shared<SearchPath<Entry>>(client.get(), database, module);
        client->data->search_path = client->path.get();
        client->data->database = database;
        client->data->temporary = make_temporary_catalog(module);
        client->opener = make_file_opener(module, client.get());
        client->data->opener = client->opener.get();
        client->files = make_filesystem(module, client->opener.get());
        client->data->files = client->files.get();
        // The client holds the database alive. Its allocator is shared
        // across all callback contexts and has no per-query spill state.
        client->data->buffers = at<Shared>(module.db, module.version == "v2.0.0" ? 1640 : 1696).get();
        if (role != Context::Role::connection) apply_session_settings(module, client.get());
        client->registration = track_client(module, client, client->connection);
        // Bind-only callbacks have no QueryScope. Query contexts instead
        // release the transaction at query end even when the client survives.
        if (role == Context::Role::bind) {
            client->active = make_transaction(module, client, client->data->temporary);
            client->transaction = client->active.get();
        }
    } else {
        static std::atomic<uint64_t> next{1};
        client->connection = next.fetch_add(1, std::memory_order_relaxed);
    }
    return client;
}

struct Thread {
    alignas(8) unsigned char profiler[104]{};
    Shared logger;
};
struct Execution {
    void *client;
    Thread *thread;
    void *pipeline;
};

using expression_node::Node;
using expression_node::CurrentNode;
using expression_node::Copyable;

template<class Base> struct Reference final : Copyable<Base> {
    uint64_t index;
    Reference(LogicalType type, uint64_t i) : Copyable<Base>(227, 36, type), index(i) {}
    std::string render() const override { return "#" + std::to_string(index); }
    bool equals(const Node &other) const override {
        return other.kind == 36 && this->result.info == other.result.info && index == at<uint64_t>(&other, 72);
    }
    std::unique_ptr<Node> copy() const override { return std::make_unique<Reference>(*this); }
};

// An aggregate binder runs before the executor has an input chunk.
// A physical BoundReference would dereference that absent chunk when
// a package tries EvaluateScalar on a nonconstant argument.
template<class Base> struct ColumnRef : Copyable<Base> {
    uint64_t table = 0, column, depth = 0;
    ColumnRef(LogicalType type, uint64_t i) : Copyable<Base>(228, 28, type), column(i) {}
    std::string render() const override { return "#" + std::to_string(column); }
    bool equals(const Node &other) const override {
        return other.kind == 28 && this->result == other.result && table == at<uint64_t>(&other, 72)
            && column == at<uint64_t>(&other, 80) && depth == at<uint64_t>(&other, 88);
    }
    std::unique_ptr<Node> copy() const override { return std::make_unique<ColumnRef>(*this); }
};
static_assert(sizeof(ColumnRef<Node>) == 96 && sizeof(ColumnRef<CurrentNode>) == 96);

template<class Base> struct Constant : Copyable<Base> {
    Value value;
    explicit Constant(const Value &v) : Copyable<Base>(75, 31, v.type), value(v) {}
    bool scalar() const override { return true; }
    std::string render() const override { return render_literal(value); }
    uint64_t hash() const override { return value.type.id(); }
    bool equals(const Node &other) const override {
        return other.kind == 31 && equal_literal(value, at<Value>(&other, 72));
    }
    void set_result(LogicalType type) override {
        if (!(type == value.type)) throw std::runtime_error("cannot change a C++ scalar literal type");
        this->result = type;
    }
    std::unique_ptr<Node> copy() const override { return std::make_unique<Constant>(*this); }
};
static_assert(sizeof(Constant<Node>) == 120 && sizeof(Constant<CurrentNode>) == 120);

template<class Base> struct FilterColumn final : ColumnRef<Base> {
    uint64_t tag;
    FilterColumn(LogicalType t, uint64_t i, uint64_t tag) : ColumnRef<Base>(t, i), tag(tag) {}
    std::unique_ptr<Node> copy() const override { return std::make_unique<FilterColumn>(*this); }
    void serialize(void *writer) const override { ScanFilterWriter(writer).column(this->column, this->alias, tag); }
};
template<class Base> struct FilterConstant final : Constant<Base> {
    uint64_t tag;
    FilterConstant(const Value &v, uint64_t tag) : Constant<Base>(v), tag(tag) {}
    std::unique_ptr<Node> copy() const override { return std::make_unique<FilterConstant>(*this); }
    void serialize(void *writer) const override { ScanFilterWriter(writer).constant(this->value, tag); }
};

struct CallData {
    alignas(8) unsigned char function[400]{};
    Handles arguments;
    void *bind = nullptr;
    bool is_operator = false;
    ~CallData() {
        // A bind callback may take ownership, replace or remove children.
        // Destroy precisely the entries left in the vector on return.
        for (auto p : arguments) delete static_cast<Node *>(p);
    }
};
static_assert(sizeof(CallData) == 440);

template<class Base> struct Call final : Copyable<Base> {
    CallData data;
    Function &fn;
    Literals literals;
    Call(Module &m, Function &f, const ib_call &call)
        : Copyable<Base>(141, 33, result_type(m, f)), fn(f), literals(m, f, call) {
        data.arguments.reserve(f.args.size());
        for (size_t i = 0; i < f.args.size(); ++i) {
            if (auto *v = literals.get(i)) data.arguments.push_back(new Constant<Base>(*v));
            else {
                auto type = argument_type(m, f, i, call);
                if (f.desc.kind == IB_AGGREGATE) data.arguments.push_back(new ColumnRef<Base>(type, i));
                else data.arguments.push_back(new Reference<Base>(type, i));
            }
        }
    }
    std::string render() const override {
        std::string s = fn.name + "(";
        for (size_t i = 0; i < data.arguments.size(); ++i) {
            if (i) s += ", ";
            s += static_cast<Node *>(data.arguments[i])->render();
        }
        return s + ")";
    }
    bool scalar() const override {
        for (auto *arg : data.arguments)
            if (!arg || !static_cast<Node *>(arg)->scalar()) return false;
        return true;
    }
    bool unstable() const override { return fn.desc.flags & IB_VOLATILE; }
    bool requires_rebind() const { return fn.desc.flags & IB_STATEMENT_STABLE; }
    bool propagates_nulls() const override { return !(fn.desc.flags & IB_CALLED_ON_NULL); }
    bool can_throw() const override { return true; }
    std::unique_ptr<Node> copy() const override {
        throw std::runtime_error("cannot copy a bound extension function");
    }
};

struct Executor {
    Handles expressions;
    void *chunk = nullptr;
    void *client;
    Handles states;
    uint8_t verification = 0;
};
struct Root {
    void *state;
    Executor *executor;
    bool in_try = false;
};
struct State {
    virtual ~State() = default;
    // Inputs are materialized flat. No dictionary cache survives a call.
    virtual void reset_dictionaries() {}
    Node *expr;
    Root *root;
    std::vector<std::unique_ptr<State>> children;
    std::vector<LogicalType> types;
    alignas(8) unsigned char intermediate[64]{};
    std::vector<bool> initialize;
    State(Node *expr, Root *root) : expr(expr), root(root) {}
};
static_assert(sizeof(State) == 176);
struct FunctionState : State {
    using State::State;
    void *local = nullptr;
    // The remaining dictionary and init-error fields are not accessed by
    // the adapter. Both supported layouts have the same public prefix.
    alignas(8) unsigned char tail[216]{};
};
}

std::unique_ptr<void, Destroy> filter_column(const Module &m, LogicalType type, uint64_t i, const std::string &name, uint64_t tag) {
    std::unique_ptr<Node> ref;
    if (m.version == "v2.0.0") ref = std::make_unique<FilterColumn<Node>>(type, i, tag);
    else ref = std::make_unique<FilterColumn<CurrentNode>>(type, i, tag);
    ref->alias = name;
    return std::unique_ptr<void, Destroy>(ref.release());
}
std::unique_ptr<void, Destroy> filter_constant(const Module &m, const Value &v, uint64_t tag) {
    std::unique_ptr<Node> expr;
    if (m.version == "v2.0.0") expr = std::make_unique<FilterConstant<Node>>(v, tag);
    else expr = std::make_unique<FilterConstant<CurrentNode>>(v, tag);
    return std::unique_ptr<void, Destroy>(expr.release());
}

std::unique_ptr<void, Destroy> make_column_ref(const Module &m, LogicalType type, uint64_t i, const std::string &name) {
    std::unique_ptr<Node> ref;
    if (m.version == "v2.0.0") ref = std::make_unique<ColumnRef<Node>>(type, i);
    else ref = std::make_unique<ColumnRef<CurrentNode>>(type, i);
    ref->alias = name;
    return std::unique_ptr<void, Destroy>(ref.release());
}

Allocator *allocator() {
    static Allocator heap{allocate, release, resize, nullptr};
    return &heap;
}

uint64_t connection_id(const Module &m, const void *client) {
    return at<uint64_t>(client, m.version == "v2.0.0" ? 792 : 816);
}

void *client_logger(const Module &m, const void *client) {
    return at<Shared>(client, m.version == "v2.0.0" ? 64 : 88).get();
}

Shared make_connection_client(Module &m, uint64_t &id, bool internal, void *parent) {
    const bool legacy = m.version == "v2.0.0";
    Shared base;
    if (parent) {
        if (!internal || legacy || at<Shared>(parent, 16).get() != m.db)
            throw std::runtime_error("invalid C++ connection parent");
        base = at<Shared>(parent, 56);
        if (!base) base = at<Weak>(parent).lock();
        if (!base) throw std::runtime_error("expired C++ connection parent");
    }
    auto client = legacy ? make_client<ClientPrefix>(m, Context::Role::connection, internal)
                         : make_client<InternalClient>(m, Context::Role::connection, internal);
    // CreateInternal(caller) attaches the base after the open callbacks.
    if (parent) {
        auto &nested = at<InternalClient>(client.get());
        nested.parent = std::move(base);
        nested.depth = at<uint64_t>(parent, 72) + 1;
    }
    id = connection_id(m, client.get());
    return client;
}

void close_connection_client(void *client) noexcept {
    // The Connection has closed even if an extension or prepared statement
    // retains a shared_ptr to its ClientContext.
    auto &m = connection_module(at<Shared>(client, 16).get());
    if (m.version == "v2.0.0") at<Client<ClientPrefix>>(client).registration.reset();
    else at<Client<InternalClient>>(client).registration.reset();
}

const ReplacementScans *client_replacements(const Module &m, void *client) {
    auto &config = m.version == "v2.0.0" ? at<Client<ClientPrefix>>(client).config
                                         : at<Client<InternalClient>>(client).config;
    return config.replacements ? &config.scans : nullptr;
}

struct Context::Impl {
    Shared client;
    Thread thread;
    Execution execution;
    Shared query_scope;
    Impl(Module &m, Role role)
        : client(m.version == "v2.0.0" ? make_client<ClientPrefix>(m, role) : make_client<InternalClient>(m, role)),
          execution{client.get(), &thread, nullptr} {
        thread.logger = make_logger(m, true, client);
        if (m.files && (role == Role::query || role == Role::profile)) query_scope = begin_callback_query(m, client.get());
    }
};
Context::Context(Module &m, Role role) : impl(std::make_unique<Impl>(m, role)) {}
void Context::fail(const char *message) noexcept {
    if (impl->query_scope) fail_callback_query(impl->query_scope, message);
}
Context::~Context() = default;
void *Context::client() { return impl->client.get(); }
void *Context::execution() { return &impl->execution; }

void Context::register_state(const std::string &key, std::shared_ptr<void> state) {
    auto &m = connection_module(at<Shared>(client(), 16).get());
    auto &r = m.version == "v2.0.0" ? *at<Client<ClientPrefix>>(client()).registry
                                    : *at<Client<InternalClient>>(client()).registry;
    std::lock_guard<std::mutex> guard(r.lock);
    if (!state || !r.states.emplace(key, std::move(state)).second)
        throw std::runtime_error("invalid or duplicate client state: " + key);
    std::atomic_store(&r.snapshot, Shared{});
    r.populated.store(true, std::memory_order_release);
}

struct Expression::Impl {
    std::unique_ptr<Node> expr;
    CallData *call;
    Literals &literals;
    Executor executor;
    Root root;
    FunctionState state;

    template<class Base> Impl(std::unique_ptr<Call<Base>> node, void *client)
        : expr(std::move(node)), call(&static_cast<Call<Base> *>(expr.get())->data),
          literals(static_cast<Call<Base> *>(expr.get())->literals),
          executor{{expr.get()}, nullptr, client, {&root}}, root{&state, &executor}, state(expr.get(), &root) {
        for (auto argument : call->arguments) {
            auto ref = static_cast<Node *>(argument);
            state.children.push_back(std::make_unique<State>(ref, &root));
            state.types.push_back(ref->result);
            state.initialize.push_back(false);
        }
    }
};
Expression::Expression(Module &m, Function &f) : Expression(m, f, ib_call{}) {}
Expression::Expression(Module &m, Function &f, const ib_call &call, Role role) : Context(m, role) {
    if (m.version == "v2.0.0")
        impl = std::make_unique<Impl>(std::make_unique<Call<Node>>(m, f, call), client());
    else
        impl = std::make_unique<Impl>(std::make_unique<Call<CurrentNode>>(m, f, call), client());
}
Expression::~Expression() = default;
void *Expression::state() { return &impl->state; }
void *Expression::expr() { return impl->expr.get(); }
void *Expression::bound_function() { return impl->call->function; }
std::vector<void *> &Expression::children() { return impl->call->arguments; }
bool Expression::arguments_unchanged() const {
    return arguments_unchanged(impl->call->arguments);
}
// A binder may consume trailing constants (for example, options that
// equal a function's defaults). It has already destroyed their expression
// nodes. Never dereference them while pruning the parallel state arrays.
bool Expression::accept_removed_constants(size_t remaining) {
    auto &state = impl->state;
    if (children().size() != remaining || remaining > state.children.size()) return false;
    for (size_t i = remaining; i < state.children.size(); ++i)
        if (!impl->literals.get(i)) return false;
    state.children.resize(remaining);
    state.types.resize(remaining);
    state.initialize.resize(remaining);
    return arguments_unchanged();
}
bool Expression::arguments_unchanged(const std::vector<void *> &args) const {
    // Checking just the vector would miss edits made through IndexMutable
    // or SetReturnType on the existing objects.
    const auto &state = impl->state;
    if (args.size() != state.children.size()) return false;
    for (size_t i = 0; i < args.size(); ++i) {
        auto *arg = static_cast<Node *>(args[i]);
        if (arg != state.children[i]->expr || !(arg->result == state.types[i])) return false;
        if (auto *v = impl->literals.get(i)) {
            if (arg->type != 75 || arg->kind != 31 || !same_literal(*v, at<Value>(arg, 72))) return false;
        } else if (arg->kind == 28) {
            if (arg->type != 228 || at<uint64_t>(arg, 72) || at<uint64_t>(arg, 80) != i || at<uint64_t>(arg, 88)) return false;
        } else if (arg->type != 227 || arg->kind != 36 || at<uint64_t>(arg, 72) != i) return false;
    }
    return true;
}
// A resolver sees the incoming types. Bind and local initialization see
// the cast expressions, including the new values of foldable arguments.
void Expression::cast_argument(size_t i, const LogicalType &target,
                               Value (*convert)(const Value &, const LogicalType &)) {
    auto *node = static_cast<Node *>(children().at(i));
    if (auto *value = impl->literals.get(i)) {
        auto cast = convert(*value, target);
        at<Value>(node, sizeof(Node)) = cast;
        impl->literals.replace(i, std::move(cast));
    }
    node->result = target;
    impl->state.types[i] = target;
}

std::unique_ptr<void, Destroy> make_constant_expression(const Module &m, const Value &value, const std::string &name) {
    std::unique_ptr<Node> expr;
    if (m.version == "v2.0.0") expr = std::make_unique<Constant<Node>>(value);
    else expr = std::make_unique<Constant<CurrentNode>>(value);
    expr->alias = name;
    return std::unique_ptr<void, Destroy>(expr.release());
}

const LogicalType &expression_type(const void *expr) {
    if (!expr) throw std::runtime_error("missing C++ scalar expression");
    return at<Node>(expr).result;
}

const Value *constant_value(const void *expr) {
    if (!expr || at<Node>(expr).type != 75 || at<Node>(expr).kind != 31) return nullptr;
    return &at<Value>(expr, sizeof(Node));
}

uint64_t reference_index(const void *expr) {
    if (!expr || at<Node>(expr).type != 227 || at<Node>(expr).kind != 36)
        throw std::runtime_error("unsupported C++ scalar replacement expression");
    return at<uint64_t>(expr, sizeof(Node));
}

void Expression::set_bind_info(void *p) { impl->call->bind = p; }
void Expression::set_local_state(void *p) { impl->state.local = p; }
}
