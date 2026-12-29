// Exercise the database services through the layouts seen by a packaged extension.
#include "catalog.hpp"
#include "config_services.hpp"
#include "context.hpp"
#include "engine_services.hpp"
#include "hooks.hpp"
#include "types.hpp"
#include "tables.hpp"
#include <atomic>
#include <cassert>
#include <map>
#include <unordered_map>

namespace duckdb {
struct DatabaseInstance;
struct ExtensionCallbackManager;
struct Identifier { std::string name; };
struct ExtensionOption : ibcpp::Option {};
struct IndexType {
    std::string name;
    void (*callbacks[7])(){};
    std::shared_ptr<void> info;
    void (*plan)() = nullptr, (*create)() = nullptr;
};
struct IndexTypeSet {
    IndexType *FindByName(const std::string &);
    void RegisterIndexType(const IndexType &);
};
struct DBConfig {
    static DBConfig &GetConfig(DatabaseInstance &);
    IndexTypeSet &GetIndexTypes();
    ExtensionCallbackManager &GetCallbackManager();
    void AddExtensionOption(const Identifier &, ExtensionOption);
    bool TryGetExtensionOption(const Identifier &, ExtensionOption &) const;
};
struct ParserExtension : ibcpp::ParserHook {
    static void Register(DBConfig &, ParserExtension);
};
template<class T> struct ExtensionCallbackIteratorHelper {
    const std::vector<T> &entries;
    std::shared_ptr<void> owner;
    ~ExtensionCallbackIteratorHelper();
};
struct ExtensionCallbackManager {
    bool HasParserExtensions() const;
    ExtensionCallbackIteratorHelper<ParserExtension> ParserExtensions() const;
};
}

using namespace ibcpp;
namespace {
using Shared = std::shared_ptr<void>;
using Weak = std::weak_ptr<void>;
template<class T> using Map = std::unordered_map<std::string, T>;
template<class T> T method(void *object, size_t slot) {
    return at<T>(at<void *>(object), slot * sizeof(void *));
}

// The package implements AddExtensionOption and RegisterSecretFunction itself.
// Its map nodes must stay alive after the loader returns.
using IndexType = duckdb::IndexType;
using IndexTypes = std::map<std::string, IndexType>;
struct SecretType {
    std::string name;
    void (*deserialize)();
    std::string provider, extension;
};
struct Provider {
    std::string type, name;
    void (*create)();
    Map<LogicalType> parameters;
};
struct Providers {
    std::string name;
    Map<Provider> functions;
};
static_assert(sizeof(IndexType) == 120 && offsetof(IndexType, info) == 88);
static_assert(sizeof(SecretType) == 104 && sizeof(Providers) == 88 && sizeof(Provider) == 128);

struct Transport {
    virtual ~Transport() = default;
    virtual std::string name() const { return "fixture"; }
    virtual uint8_t policy() const { return 0; }
};
struct Publication {
    Shared transport;
    uint8_t policy;
    uint64_t epoch, connection;
    bool poisoned;
};
using Publications = std::vector<std::unique_ptr<Publication>>;
static_assert(sizeof(Publication) == 48);

void check_transport(void *manager, uint64_t epoch, const std::string &name) {
    assert(manager && at<uint64_t>(manager, 256) == epoch);
    auto *util = at<Publications>(manager, 48).at(epoch)->transport.get();
    assert(util && method<std::string (*)(void *)>(util, 2)(util) == name);
    assert(at<uint64_t>(manager, 72) > 0 && at<bool>(manager, 272)); // initialized capacity
    assert(!at<bool>(manager, 248)); // pool open
}

constexpr size_t setting_index = 256;
using Slots = std::vector<std::pair<bool, Value>>;

template<bool patch> void install(void *loader) {
    auto *db = at<void *>(loader);
    Module types;
    auto &options = at<Names<Option>>(db, patch ? 1360 : 1304);
    auto &option = options["service_limit"];
    option.type = make_type(types, IB_BIGINT);
    option.index = setting_index;
    option.value.type = option.type;
    option.value.is_null = false;
    option.value.data.lo = 42;
    option.info = std::make_shared<int>(1);

    auto *indexes = at<void *>(db, patch ? 1648 : 1592);
    assert(indexes);
    auto &index = at<IndexTypes>(indexes, 48)["demo"];
    index.name = "demo";
    index.info = std::make_shared<int>(2);
    auto &registry = duckdb::DBConfig::GetConfig(at<duckdb::DatabaseInstance>(db)).GetIndexTypes();
    assert(registry.FindByName("DEMO") == &index);
    assert(!registry.FindByName("Other"));
    IndexType custom;
    custom.name = "Other";
    custom.info = std::make_shared<int>(3);
    custom.plan = [] {};
    registry.RegisterIndexType(custom);
    auto *found = registry.FindByName("OTHER");
    assert(found && found->info == custom.info && found->plan == custom.plan);
    custom.name = "other";
    custom.info.reset();
    try {
        registry.RegisterIndexType(custom);
        assert(false);
    } catch (const std::runtime_error &err) {
        assert(std::strstr(err.what(), "duplicate index type"));
    }
    assert(registry.FindByName("other") == found && *std::static_pointer_cast<int>(found->info) == 3);

    auto *secrets = at<void *>(db, 96);
    assert(secrets && at<void *>(secrets, 344) == db);
    auto &providers = at<Map<Providers>>(secrets, 56);
    auto &kinds = at<Map<SecretType>>(secrets, 112);
    assert(kinds.emplace("demo", SecretType{"demo", nullptr, "fixture", "services"}).second);
    auto &set = providers["demo"];
    set.name = "demo";
    set.functions["fixture"] = Provider{"demo", "fixture", nullptr, {{"limit", option.type}}};

    // A provider published during loading remains current after registration.
    auto *http = at<void *>(db, patch ? 1672 : 1616);
    check_transport(http, 0, "Built-In");
    auto &providers_http = at<Publications>(http, 48);
    providers_http.push_back(std::make_unique<Publication>(Publication{std::make_shared<Transport>(), 0, 1, 0, false}));
    at<uint64_t>(http, 256) = 1;

    auto *cache = at<void *>(db, patch ? 1744 : 1688);
    assert(cache);
    auto &entries = at<Map<Shared>>(cache, 144);
    assert(entries.emplace("service_cache", std::make_shared<int>(73)).second);
}

void check_secrets(void *db) {
    auto *secrets = at<void *>(db, 96);
    auto &kind = at<Map<SecretType>>(secrets, 112).at("demo");
    auto &provider = at<Map<Providers>>(secrets, 56).at(kind.name).functions.at(kind.provider);
    assert(provider.type == "demo" && provider.parameters.at("limit").id() == 14);
    auto enabled = method<bool (*)(void *)>(secrets, 4);
    assert(!enabled(secrets) && !at<bool>(secrets, 336));
    try {
        method<void (*)(void *, bool)>(secrets, 2)(secrets, true);
        assert(false);
    } catch (const std::runtime_error &) {
        assert(!enabled(secrets) && !at<bool>(secrets, 336));
    }
}

// DuckDB's reference hash stores a cached hash code in each libstdc++ node.
struct Hash {
    size_t operator()(void *p) const { return std::hash<void *>{}(p); }
};
using Connections = std::unordered_map<void *, Weak, Hash>;

template<bool patch> void check_clients(Module &m) {
    auto *manager = at<void *>(m.db, patch ? 1752 : 1696);
    assert(manager);
    auto &clients = at<Connections>(manager, 48);
    auto &count = at<std::atomic<uint64_t>>(manager, 104);
    assert(!count && clients.empty());
    Value value;
    assert(lookup_setting(m, "missing", value) == 3);
    for (auto key : {"autoinstall_known_extensions", "autoload_known_extensions"}) {
        assert(lookup_setting(m, key, value) == 0);
        assert(!value.is_null && value.type.id() == 10 && value.data.lo == 0);
    }
    assert(lookup_setting(m, "SERVICE_LIMIT", value) == 0);
    assert(!value.is_null && value.type.id() == 14 && value.data.lo == 42);
    auto &global = at<Slots>(m.db, patch ? 1336 : 1280);
    global.resize(setting_index + 1);
    value.data.lo = 50;
    global[setting_index] = {true, value};
    Weak session;
    {
        Context a(m);
        session = clients.at(a.client());
        assert(count == 1 && session.lock().get() == a.client());
        auto &local = at<Slots>(a.client(), patch ? 368 : 344);
        local.resize(setting_index + 1);
        value.data.lo = 61;
        local[setting_index] = {true, value};
        {
            Context b(m);
            assert(count == 2 && clients.at(b.client()).lock().get() == b.client());
            constexpr size_t id = patch ? 816 : 792;
            assert(at<uint64_t>(a.client(), id) != at<uint64_t>(b.client(), id));
            assert(lookup_setting(m, "service_limit", value, b.client()) == 0 && value.data.lo == 50);
            assert(lookup_setting(m, "service_limit", value, a.client()) == 1 && value.data.lo == 61);
        }
        assert(count == 1 && clients.size() == 1 && !session.expired());
    }
    assert(!count && clients.empty() && session.expired());
}

struct SettingInfo {
    size_t resets = 0;
    virtual ~SettingInfo() = default;
    virtual void set(void *, uint8_t scope, Value &v, bool reset) {
        assert(scope == 2 || scope == 3);
        assert(v.data.lo % 2 == 0);
        if (v.data.lo == 100) throw std::runtime_error("rejected");
        if (v.data.lo == 102) v.type = make_type(Module{}, IB_DOUBLE);
        if (reset) ++resets;
        ++v.data.lo;
    }
};

void adjust(void *, uint8_t scope, Value &v) {
    assert(scope == 0 || scope == 2 || scope == 3);
    v.data.lo *= 2;
}

template<bool patch> void check_settings(Module &m) {
    auto &config = duckdb::DBConfig::GetConfig(at<duckdb::DatabaseInstance>(m.db));
    duckdb::ExtensionOption option;
    auto info = std::make_shared<SettingInfo>();
    option.type = make_type(m, IB_BIGINT);
    option.scope = 2;
    option.set = reinterpret_cast<void (*)()>(adjust);
    option.value.type = option.type;
    option.value.is_null = false;
    option.value.data.lo = 4;
    option.info = info;
    config.AddExtensionOption({"Paint"}, option);
    config.AddExtensionOption({"PAINT"}, {});
    assert(config.TryGetExtensionOption({"paint"}, option));
    assert(option.index == (patch ? 145 : 141) && option.info == info);
    auto settings = registered_settings(m);
    assert(settings.size() == 2 && settings[0].first == "Paint" && settings[1].first == "service_limit");
    assert(settings[0].second.info == info && settings[1].second.index == setting_index);
    settings[0].second.value.data.lo = 8;
    assert(config.TryGetExtensionOption({"paint"}, option) && option.value.data.lo == 4);
    Context a(m), b(m);
    Value value = option.value, result;
    set_option(m, a.client(), option, 3, &value);
    value.data.lo = 7;
    set_option(m, a.client(), option, 0, &value);
    assert(lookup_setting(m, "paint", result, a.client()) == 1 && result.data.lo == 15);
    assert(lookup_setting(m, "paint", result, b.client()) == 0 && result.data.lo == 9);
    value.data.lo = 50;
    try {
        set_option(m, a.client(), option, 2, &value);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(!std::strcmp(e.what(), "rejected"));
    }
    value.data.lo = 51;
    try {
        set_option(m, a.client(), option, 2, &value);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), "declared type"));
    }
    assert(lookup_setting(m, "paint", result, a.client()) == 1 && result.data.lo == 15);
    set_option(m, a.client(), option, 2, nullptr);
    assert(lookup_setting(m, "paint", result, a.client()) == (patch ? 0 : 1) && result.data.lo == 9);
    set_option(m, a.client(), option, 3, nullptr);
    assert(lookup_setting(m, "paint", result, b.client()) == 0 && result.data.lo == (patch ? 4 : 9));
    value.data.lo = 6;
    set_option(m, b.client(), option, 3, &value);
    assert(lookup_setting(m, "paint", result, a.client()) == (patch ? 0 : 1));
    assert(result.data.lo == (patch ? 13 : 9));
    assert(info->resets == 2);
    value.data.lo = 10;
    try {
        set_option(m, a.client(), option, 3, &value, [](uint8_t scope, const Value *adjusted) {
            assert(scope == 3 && adjusted && adjusted->data.lo == 21);
            throw std::runtime_error("reply too large");
        });
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(!std::strcmp(e.what(), "reply too large"));
    }
    assert(lookup_setting(m, "paint", result, b.client()) == 0 && result.data.lo == 13);
    for (bool global : {true, false}) {
        option.session = !global;
        option.global = global;
        try {
            set_option(m, a.client(), option, global ? 2 : 3, &value);
            assert(false);
        } catch (const std::runtime_error &e) {
            assert(std::strstr(e.what(), global ? "globally" : "per session"));
        }
    }
    option.global = true;
    option.index = 17;
    try {
        set_option(m, a.client(), option, 3, &value);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), "unregistered"));
    }
    assert(lookup_setting(m, "autoload_known_extensions", result) == 0 && result.data.lo == 0);
}

void check_parsers(Module &m) {
    auto &config = duckdb::DBConfig::GetConfig(at<duckdb::DatabaseInstance>(m.db));
    auto &manager = config.GetCallbackManager();
    assert(!manager.HasParserExtensions());
    duckdb::ParserExtension parser{};
    struct Token { std::string text; int type; };
    struct ParseResult {
        uint8_t type = 1;
        std::unique_ptr<void, Destroy> data;
        std::string error;
        std::optional<uint64_t> location;
        int64_t consumed = 0;
    };
    static_assert(sizeof(Token) == 40 && sizeof(ParseResult) == 72);
    using Parse = ParseResult (*)(void *, const std::vector<Token> &);
    Parse parse = [](void *info, const std::vector<Token> &tokens) {
        ParseResult result;
        if (tokens.at(0).text == "fixture") {
            result.consumed = -1;
            result.type = 2;
            result.error = std::to_string(*static_cast<int *>(info));
        }
        return result;
    };
    parser.parse = reinterpret_cast<void (*)()>(parse);
    parser.info = std::make_shared<int>(42);
    duckdb::ParserExtension::Register(config, parser);
    auto first = manager.ParserExtensions();
    assert(manager.HasParserExtensions() && first.entries.size() == 1);
    parser.info = std::make_shared<int>(77);
    duckdb::ParserExtension::Register(config, std::move(parser));
    auto current = manager.ParserExtensions();
    assert(first.entries.size() == 1 && current.entries.size() == 2);
    auto call = [&](auto &entry) {
        auto result = reinterpret_cast<Parse>(entry.parse)(entry.info.get(), {{"fixture", 5}});
        assert(result.type == 2 && result.consumed == -1);
        return result.error;
    };
    assert(call(first.entries[0]) == "42" && call(current.entries[1]) == "77");
}

// 2.0.1 inserts StatementBegin and both StatementEnd overloads before
// TransactionBegin. Use separate virtual tables so the wrong slot fails.
struct State {
    std::string &events;
    explicit State(std::string &events) : events(events) {}
    virtual ~State() { events += 'd'; }
    virtual void query(void *) { events += 'q'; }
    virtual void end() { assert(false); }
    virtual void end(void *) { assert(false); }
    virtual void end(void *, HookError *error) { events += error ? 'E' : 'e'; }
};
struct Statement : State {
    using State::State;
    virtual void start(void *) { events += 's'; }
    virtual void finish(void *) { assert(false); }
    virtual void finish(void *, HookError *error) { events += error ? 'F' : 'f'; }
};
template<class Base> struct Transaction : Base {
    using Base::Base;
    virtual void begin(void *tx, void *client) {
        assert(at<void *>(tx) == client);
        this->events += 't';
    }
    virtual void commit(void *, void *) { this->events += 'c'; }
    virtual void rollback(void *, void *) { assert(false); }
    virtual void rollback(void *, void *, HookError *error) {
        assert(error && error->set && !error->raw.empty());
        this->events += 'r';
    }
};
template<bool patch> struct ClientHook {
    std::string events;
    bool fail = false;
    virtual ~ClientHook() = default;
    virtual void open(void *client) {
        if (fail) throw std::runtime_error("open failed");
        events += 'o';
        auto *registry = at<void *>(client, patch ? 80 : 56);
        using Base = std::conditional_t<patch, Statement, State>;
        at<Map<Shared>>(registry, 48)["test"] = std::make_shared<Transaction<Base>>(events);
        at<std::atomic<bool>>(registry, 120) = true;
    }
    virtual void close(void *) { events += 'x'; }
};

void failed_scan(Module &m) {
    using Owned = std::unique_ptr<void, Destroy>;
    struct Table {
        char prefix[40]{};
        std::string extra;
        char signature[104]{};
        Owned (*bind)(void *, void *, std::vector<LogicalType> &, std::vector<std::string> &);
        void *reserved[4]{};
        void (*scan)(void *, void *, void *);
        char other[240]{};
        Shared info;
        char scheduling[16]{};
    };
    static_assert(sizeof(Table) == 496 && offsetof(Table, scan) == 216);
    auto table = std::make_shared<Table>();
    table->bind = [](void *, void *, std::vector<LogicalType> &types, std::vector<std::string> &names) {
        names.push_back("id");
        types.push_back(make_type(Module{}, IB_BIGINT));
        return Owned{};
    };
    table->scan = [](void *, void *, void *) { throw std::runtime_error("scan failure"); };
    Function fn;
    fn.module = &m;
    fn.definition = table;
    register_table(m, fn, table.get());
    void *cursor = nullptr;
    uint64_t mask = 0;
    ib_table_schema schema{};
    char error[IB_ERROR_SIZE]{};
    ib_call call{};
    call.error = error;
    call.user = &fn;
    call.other = &mask;
    call.state = &cursor;
    call.out = reinterpret_cast<ib_vector *>(&schema);
    assert(fn.desc.init(&call) && schema.count == 1);
    call.count = 1;
    uint64_t result = 0;
    uint8_t valid = 0;
    ib_vector output{IB_BIGINT, &result, &valid};
    call.out = &output;
    assert(!fn.desc.update(&call) && !std::strcmp(error, "scan failure"));
    error[0] = 0;
    assert(fn.desc.destroy(&call) && !cursor);
}

template<bool patch> void check_private_connection(Module &m) {
    using Event = void (*)(void *, void *);
    using Tx = void (*)(void *, void *, void *);
    auto *callbacks = at<void *>(m.db, patch ? 1656 : 1600);
    auto registry = at<Shared>(callbacks, 48);
    auto *guard = at<std::vector<Shared>>(registry.get(), 232).at(0).get();
    auto rejects = [](auto call, const char *message) {
        try {
            call();
            assert(false);
        } catch (const std::runtime_error &e) {
            assert(std::strstr(e.what(), message));
        }
    };
    Weak retained;
    auto before = private_query_attempts();
    {
        Context connection(m, Context::Role::bind);
        auto *client = connection.client();
        auto *states = at<void *>(client, patch ? 80 : 56);
        auto &snapshot = at<Shared>(states, 104);
        snapshot = std::make_shared<std::vector<Shared>>();
        auto open = [&] { method<Event>(guard, 2)(guard, client); };
        open();
        assert(!snapshot && at<std::atomic<bool>>(states, 120));
        auto &entries = at<Map<Shared>>(states, 48);
        assert(entries.size() == 1);
        retained = entries.begin()->second;
        auto *state = retained.lock().get();
        rejects(open, "duplicate private connection");
        assert(entries.size() == 1 && state == entries.begin()->second.get());
        auto *transaction = at<void *>(client, patch ? 600 : 576);
        assert(private_query_attempts() == before);
        assert(transaction && !at<std::atomic<bool>>(transaction, 72));
        rejects([&] { method<Tx>(state, patch ? 9 : 6)(state, transaction, client); }, "private DuckDB query");
        assert(at<std::atomic<bool>>(transaction, 72) && !at<std::string>(transaction, 80).empty());
        rejects([&] { run_catalog_callback(m, client, [] { assert(false); }); }, "invalid C++ catalog transaction");
        assert(!at<std::atomic<bool>>(m.db, patch ? 1816 : 1760));
        method<Event>(guard, 3)(guard, client);
        // A retained client remains guarded even after its connection closes.
        assert(!retained.expired());
        rejects([&] { method<Event>(state, 2)(state, client); }, "private DuckDB query");
        if (patch) rejects([&] { method<Event>(state, 6)(state, client); }, "private DuckDB query");
    }
    assert(retained.expired());
    assert(private_query_attempts() == before + (patch ? 3 : 2));
}

void check_metadata_bind() {
    using Event = void (*)(void *, void *);
    using Tx = void (*)(void *, void *, void *);
    struct Transaction {
        void *client = nullptr;
        uint64_t start = 0, id = 0;
        std::mutex lock;
        std::atomic<bool> invalid{false};
        std::string error;
        std::byte padding[120]{};
        std::vector<void *> opened;
        void *modified = nullptr;
        bool read_only = false;
    };
    static_assert(offsetof(Transaction, invalid) == 72 && offsetof(Transaction, read_only) == 264);
    Module m;
    m.version = "v2.0.1";
    m.name = "semantic_layer";
    m.package_version = "a361b69211";
    m.standalone_cpp = true;
    load_catalog(m, [](void *) {});
    Function fn;
    fn.module = &m;
    fn.name = "__semantic_view_create";
    fn.args = {IB_BLOB, IB_VARCHAR};
    auto &registry = at<Shared>(at<void *>(m.db, 1656), 48);
    auto previous = registry;
    auto *guard = at<std::vector<Shared>>(previous.get(), 232).at(0).get();
    enum Phase { empty, implicit, query, statement, parser, planner, storage, retained, dependency, other };
    for (auto phase : {empty, implicit, query, statement, parser, planner, storage, retained, dependency, other}) {
        m.standalone_cpp = phase != dependency;
        fn.name = phase == other ? "other" : "__semantic_view_create";
        auto before = private_query_attempts();
        Transaction tx;
        std::unique_ptr<Context> leaked;
        try {
            bind_catalog_metadata(fn, [&] {
                auto connection = std::make_unique<Context>(m, Context::Role::connection);
                auto *client = tx.client = connection->client();
                method<Event>(guard, 2)(guard, client);
                auto &states = at<Map<Shared>>(at<void *>(client, 80), 48);
                auto *state = states.at("iceblood.private_connection").get();
                at<bool>(client, 592) = phase == implicit;
                at<void *>(client, 600) = &tx;
                method<Tx>(state, 9)(state, &tx, client);
                assert(tx.read_only && !tx.invalid && registry != previous);
                if (phase == query || phase == statement) method<Event>(state, phase == query ? 2 : 6)(state, client);
                if (phase == parser) {
                    auto &mode = at<decltype(Settings::settings)>(client, 368).at(5);
                    assert(mode.first && mode.second.bytes() == "STRICT");
                    auto &hook = at<std::vector<ParserHook>>(registry.get(), 24).at(0);
                    using Parse = ParserOverride (*)(void *, const std::string &, ParserOptions &);
                    ParserOptions options;
                    reinterpret_cast<Parse>(hook.override_parser)(nullptr, "select 1", options);
                }
                if (phase == planner) {
                    using Plan = void (*)(void *, void *);
                    auto *planner = at<void *>(registry.get(), 104);
                    at<Plan>(planner)(nullptr, nullptr);
                }
                if (phase == retained) {
                    leaked = std::move(connection);
                    return;
                }
                if (phase == storage) tx.opened.push_back(m.db);
                at<void *>(client, 600) = nullptr;
                method<Tx>(state, 10)(state, &tx, client);
                method<Event>(guard, 3)(guard, client);
            });
            assert(phase == empty);
        } catch (const std::runtime_error &e) {
            assert(phase != empty && std::strstr(e.what(), "private DuckDB query execution"));
            if (phase == implicit || phase == dependency || phase == other || phase == retained) assert(tx.invalid);
        }
        assert(previous == registry && private_query_attempts() == before + (phase != empty));
    }
}

template<bool patch> void check_state(Module &m) {
    auto hook = std::make_shared<ClientHook<patch>>();
    add_callback(m, hook);
    {
        Context connection(m, Context::Role::connection);
        auto *client = connection.client();
        run_catalog_callback(m, client, [&] {
            auto *transaction = at<void *>(client, patch ? 600 : 576);
            assert(transaction);
            run_catalog_callback(m, client, [&] { assert(at<void *>(client, patch ? 600 : 576) == transaction); });
        });
        assert(hook->events == "otc");
        try {
            run_catalog_callback(m, client, [] { throw std::runtime_error("registration failure"); });
            assert(false);
        } catch (const std::runtime_error &e) {
            assert(!std::strcmp(e.what(), "registration failure"));
        }
        assert(!at<void *>(client, patch ? 600 : 576));
    }
    assert(hook->events == "otctrxd");
    hook->events.clear();
    { Context success(m); }
    assert(hook->events == (patch ? "otqsfcexd" : "otqcexd"));
    hook->events.clear();
    try {
        Context failure(m);
        throw std::runtime_error("aborted");
    } catch (const std::runtime_error &e) {
        assert(!std::strcmp(e.what(), "aborted"));
    }
    assert(hook->events == (patch ? "otqsFrExd" : "otqrExd"));
    hook->events.clear();
    failed_scan(m);
    assert(hook->events == (patch ? "otqsFrExd" : "otqrExd"));
    hook->events.clear();
    auto bad = std::make_shared<ClientHook<patch>>();
    bad->fail = true;
    add_callback(m, bad);
    try {
        Context rejected(m);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(!std::strcmp(e.what(), "open failed"));
    }
    auto *manager = at<void *>(m.db, patch ? 1752 : 1696);
    assert(!at<std::atomic<uint64_t>>(manager, 104) && at<Connections>(manager, 48).empty());
    assert(hook->events == "oxd" && bad->events.empty());
}

template<bool patch> void check(bool fail) {
    Weak option, index, cached, logger, transport;
    {
        Module m;
        m.name = "services";
        m.version = patch ? "v2.0.1" : "v2.0.0";
        try {
            if (fail) load_catalog(m, [](void *loader) {
                install<patch>(loader);
                throw std::runtime_error("fixture error");
            });
            else load_catalog(m, install<patch>);
            assert(!fail);
        } catch (const std::runtime_error &e) {
            assert(fail && !std::strcmp(e.what(), "fixture error"));
        }
        option = at<Names<Option>>(m.db, patch ? 1360 : 1304).at("service_limit").info;
        auto &registry = duckdb::DBConfig::GetConfig(at<duckdb::DatabaseInstance>(m.db)).GetIndexTypes();
        index = registry.FindByName("Demo")->info;
        auto *cache = at<void *>(m.db, patch ? 1744 : 1688);
        cached = at<Map<Shared>>(cache, 144).at("service_cache");
        auto *logs = at<void *>(m.db, patch ? 1880 : 1824);
        assert(logs && at<void *>(logs, 232) == m.db);
        logger = at<Shared>(logs, 200);
        auto *log = logger.lock().get();
        assert(log && !method<bool (*)(void *, const char *, uint8_t)>(log, 2)(log, "fixture", 30));
        auto *http = at<void *>(m.db, patch ? 1672 : 1616);
        transport = at<Publications>(http, 48).at(1)->transport;
        assert(!transport.expired());
        if (!fail) {
            auto descriptor = std::find_if(m.functions.begin(), m.functions.end(), [](auto &f) {
                return f->desc.kind == IB_HOOK && f->name == "index";
            });
            assert(descriptor != m.functions.end());
            auto &request = *static_cast<Hook *>((*descriptor)->data.get());
            assert(!request("create", "absent", ""));
            assert(request("create", "DEMO", "") == "incomplete index build callbacks");
            assert(request("create", "other", "") == "the physical index plan requires native DuckDB table storage");
            check_transport(http, 1, "fixture");
            assert(http_provider(m) == transport.lock().get());
            check_secrets(m.db);
            check_clients<patch>(m);
            check_settings<patch>(m);
            check_parsers(m);
            check_private_connection<patch>(m);
            check_state<patch>(m);
        }
        assert(!option.expired() && !index.expired() && !cached.expired());
        assert(*std::static_pointer_cast<int>(cached.lock()) == 73);
    }
    assert(option.expired() && index.expired() && cached.expired() && logger.expired() && transport.expired());
}
}

static void check_index_storage(const std::string &owner) {
    Module m;
    m.name = owner;
    m.version = "v2.0.1";
    load_catalog(m, [](void *loader) {
        auto *db = at<void *>(loader);
        auto &registry = duckdb::DBConfig::GetConfig(at<duckdb::DatabaseInstance>(db)).GetIndexTypes();
        IndexType index;
        index.name = "RTREE";
        index.plan = [] { assert(false); };
        registry.RegisterIndexType(index);
        index.name = "DUCKIR_VSS";
        index.plan = nullptr;
        for (auto &callback : index.callbacks) callback = [] { assert(false); };
        registry.RegisterIndexType(index);
    });
    auto descriptor = std::find_if(m.functions.begin(), m.functions.end(), [](auto &f) {
        return f->desc.kind == IB_HOOK && f->name == "index";
    });
    assert(descriptor != m.functions.end());
    auto &request = *static_cast<Hook *>((*descriptor)->data.get());
    assert((request("create", "rtree", "") == "native:rtree") == (owner == "spatial"));
    assert((request("create", "duckir_vss", "") == "native:duckir_vss") == (owner == "duckir"));
}

int main() {
    check_metadata_bind();
    check_index_storage("duckir");
    check_index_storage("spatial");
    for (bool fail : {false, true}) {
        check<false>(fail);
        check<true>(fail);
    }
}
