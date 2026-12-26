#include "context.hpp"
#include "types.hpp"
#include <atomic>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>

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

struct DisabledLogger {
    virtual ~DisabledLogger() = default;
    virtual bool enabled(const char *, uint8_t) { return false; }
    virtual void flush() {}
    virtual bool thread_safe() { return true; }
    virtual bool configurable() { return false; }
    virtual void configure(void *) { throw std::runtime_error("cannot configure extension logging"); }
    virtual const void *config() { throw std::runtime_error("extension logging is disabled"); }
    virtual void write(const char *, uint8_t, const char *) { throw std::runtime_error("extension logging is disabled"); }
    void *manager = nullptr;
};

struct ClientData {
    Shared profiler, temporary;
    std::unordered_map<std::string, Shared> prepared;
    void *random = nullptr, *search_path = nullptr;
    std::string database;
    void *file_services[4]{};
};

struct ClientConfig {
    bool profiler = false;
    std::string format = "query_tree", path;
    std::vector<std::string> metrics{"*"};
    std::unordered_map<std::string, Value> rendering;
    const char *progress_disabled = nullptr;
    bool progress = false, print = true;
    int wait_ms = 2000;
    bool verify = false, replacements = false;
    std::vector<Shared> scans;
    uint64_t buffer_size = 10 << 20;
    Index memory_limit;
    std::function<void()> display;
    uint8_t coverage = 0;
    std::vector<std::pair<bool, Value>> settings;
    std::unordered_map<std::string, Value> variables;
    std::function<void()> collector;
    std::optional<std::string> dialect;
    std::vector<std::string> grammars;
    Shared cached, connected;
};
static_assert(sizeof(ClientConfig) == 472 && sizeof(ClientData) == 168);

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
    Shared logger = std::make_shared<DisabledLogger>();
    ClientConfig config;
    std::unique_ptr<ClientData> data = std::make_unique<ClientData>();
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
};

template<class Prefix> Shared make_client(Module &module) {
    auto client = std::make_shared<Client<Prefix>>();
    client->self = client;
    client->database = Shared(module.catalog, module.db);
    static std::atomic<uint64_t> next{1};
    client->connection = next.fetch_add(1, std::memory_order_relaxed);
    return client;
}

struct Thread {
    alignas(8) unsigned char profiler[104]{};
    std::unique_ptr<DisabledLogger> logger = std::make_unique<DisabledLogger>();
};
struct Execution {
    void *client;
    Thread *thread;
    void *pipeline;
};

// The bind API takes an owning vector of expressions. Arguments here are
// physical column references: Iceblood does not supply a constant-expression
// tree or source locations, even for SQL literals.
struct Node {
    uint8_t type, kind;
    std::string alias;
    uint32_t start = UINT32_MAX, length = 0;
    LogicalType result;
    void *stats = nullptr;

    Node(uint8_t type, uint8_t kind, LogicalType result) : type(type), kind(kind), result(result) {}
    virtual ~Node() = default;
    virtual bool aggregate() const { return false; }
    virtual bool window() const { return false; }
    virtual bool subquery() const { return false; }
    virtual bool scalar() const { return false; }
    virtual bool parameter() const { return false; }
    virtual std::string name() const { return alias.empty() ? render() : alias; }
    virtual std::string render() const = 0;
    virtual uint64_t hash() const { return std::hash<std::string>{}(render()); }
    virtual bool equals(const Node &other) const { return this == &other; }
    virtual void verify() const {
        if (!result.info) throw std::runtime_error("untyped extension expression");
    }
    virtual void set_result(LogicalType t) { result = t; }
    virtual bool unstable() const { return false; }
    virtual bool consistent() const { return !unstable(); }
    virtual bool propagates_nulls() const { return true; }
    virtual bool foldable() const { return scalar() && !unstable(); }
    virtual bool can_throw() const { return false; }
};
static_assert(sizeof(Node) == 72);

// RequiresRebind was inserted immediately before Copy in 2.0.1.
struct CurrentNode : Node {
    using Node::Node;
    virtual bool requires_rebind() const { return false; }
};
template<class Base> struct Copyable : Base {
    using Base::Base;
    virtual std::unique_ptr<Node> copy() const = 0;
    virtual void serialize(void *) const { throw std::runtime_error("cannot serialize extension expressions"); }
};

template<class Base> struct Reference final : Copyable<Base> {
    uint64_t index;
    Reference(LogicalType type, uint64_t i) : Copyable<Base>(227, 36, type), index(i) {}
    std::string render() const override { return "#" + std::to_string(index); }
    bool equals(const Node &other) const override {
        return other.kind == 36 && this->result.info == other.result.info && index == at<uint64_t>(&other, 72);
    }
    std::unique_ptr<Node> copy() const override { return std::make_unique<Reference>(*this); }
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
    Call(Module &m, Function &f) : Copyable<Base>(141, 33, make_type(m, f.desc.result)), fn(f) {
        data.arguments.reserve(f.args.size());
        for (auto type : f.args)
            data.arguments.push_back(new Reference<Base>(make_type(m, type), data.arguments.size()));
    }
    std::string render() const override {
        std::string s = fn.name + "(";
        for (size_t i = 0; i < data.arguments.size(); ++i) {
            if (i) s += ", ";
            s += static_cast<Node *>(data.arguments[i])->render();
        }
        return s + ")";
    }
    bool scalar() const override { return data.arguments.empty(); }
    bool unstable() const override { return fn.desc.flags & IB_VOLATILE; }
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

Allocator *allocator() {
    static Allocator heap{allocate, release, resize, nullptr};
    return &heap;
}

struct Context::Impl {
    Shared client;
    Thread thread;
    Execution execution;
    explicit Impl(Module &m)
        : client(m.version == "v2.0.0" ? make_client<ClientPrefix>(m) : make_client<InternalClient>(m)),
          execution{client.get(), &thread, nullptr} {}
};
Context::Context(Module &m) : impl(std::make_unique<Impl>(m)) {}
Context::~Context() = default;
void *Context::client() { return impl->client.get(); }
void *Context::execution() { return &impl->execution; }

struct Expression::Impl {
    std::unique_ptr<Node> expr;
    CallData *call;
    Executor executor;
    Root root;
    FunctionState state;

    template<class Base> Impl(std::unique_ptr<Call<Base>> node, void *client)
        : expr(std::move(node)), call(&static_cast<Call<Base> *>(expr.get())->data),
          executor{{expr.get()}, nullptr, client, {&root}}, root{&state, &executor}, state(expr.get(), &root) {
        for (auto argument : call->arguments) {
            auto ref = static_cast<Node *>(argument);
            state.children.push_back(std::make_unique<State>(ref, &root));
            state.types.push_back(ref->result);
            state.initialize.push_back(false);
        }
    }
};
Expression::Expression(Module &m, Function &f) : Context(m) {
    if (m.version == "v2.0.0")
        impl = std::make_unique<Impl>(std::make_unique<Call<Node>>(m, f), client());
    else
        impl = std::make_unique<Impl>(std::make_unique<Call<CurrentNode>>(m, f), client());
}
Expression::~Expression() = default;
void *Expression::state() { return &impl->state; }
void *Expression::expr() { return impl->expr.get(); }
void *Expression::bound_function() { return impl->call->function; }
std::vector<void *> &Expression::children() { return impl->call->arguments; }
bool Expression::arguments_unchanged() const {
    // Checking just the vector would miss edits made through IndexMutable
    // or SetReturnType on the existing objects.
    const auto &args = impl->call->arguments;
    const auto &state = impl->state;
    if (args.size() != state.children.size()) return false;
    for (size_t i = 0; i < args.size(); ++i) {
        auto *arg = static_cast<Node *>(args[i]);
        if (arg != state.children[i]->expr || arg->type != 227 || arg->kind != 36 ||
            !(arg->result == state.types[i]) || at<uint64_t>(arg, 72) != i)
            return false;
    }
    return true;
}
void Expression::set_bind_info(void *p) { impl->call->bind = p; }
void Expression::set_local_state(void *p) { impl->state.local = p; }
}
