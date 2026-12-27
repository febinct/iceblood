// Exercise the callback ABI without a DuckDB installation.
#include "context.hpp"
#include "client_services.hpp"
#include "config_services.hpp"
#include "engine_services.hpp"
#include "http.hpp"
#include "types.hpp"
#include <atomic>
#include <cassert>
#include <mutex>
#include <type_traits>
#include <unordered_map>

using namespace ibcpp;
namespace {
template<class T> T method(void *object, size_t slot) {
    return at<T>(at<void *>(object), slot * sizeof(void *));
}
struct Destroy {
    void operator()(void *p) const { method<void (*)(void *)>(p, 1)(p); }
};
using Owned = std::unique_ptr<void, Destroy>;
using Shared = std::shared_ptr<void>;
using Weak = std::weak_ptr<void>;

using Accessor = void *(*)(void *);
void check_opener(void *files, Module &module, void *client, void *logger) {
    assert(files && files != module.files.get());
    assert(method<Accessor>(files, 64)(files) == module.files.get());
    auto *opener = method<Accessor>(files, 65)(files);
    assert(opener && at<void *>(opener, 8) == (client ? client : module.db));
    assert(method<Accessor>(opener, 4)(opener) == client);
    assert(method<Accessor>(opener, 5)(opener) == module.db);
    assert(logger && method<Accessor>(opener, 7)(opener) == logger);
    using Get = uint8_t (*)(void *, const std::string &, Value &);
    using GetForFile = uint8_t (*)(void *, const std::string &, Value &, void *);
    Value v;
    assert(method<Get>(opener, 3)(opener, "missing", v) == 3);
    assert(method<Get>(opener, 3)(opener, "autoload_known_extensions", v) == 0);
    assert(!v.is_null && v.type.id() == 10 && v.data.lo == 0);
    struct File { std::string path; Shared options; } file{"sample", {}};
    assert(method<GetForFile>(opener, 2)(opener, "autoinstall_known_extensions", v, &file) == 0);
    assert(!v.is_null && v.type.id() == 10 && v.data.lo == 0);
    auto *provider = method<Accessor>(opener, 6)(opener);
    assert(provider);
    using Initialize = std::unique_ptr<http::Params> (*)(void *, void *, void *);
    auto params = method<Initialize>(provider, 6)(provider, opener, &file);
    assert(params);
    auto &settings = params->settings(module.version == "v2.0.0");
    assert(settings.db == module.db && settings.provider == provider);
    assert(settings.logger.get() == (client ? logger : nullptr));
}

void check_http(Module &m, void *client, void *other, bool legacy) {
    // The opener borrows the current transport, not its predecessor at
    // database construction. Each call owns a snapshot of the settings.
    auto *db_files = at<void *>(m.db, legacy ? 1808 : 1864);
    auto *opener = method<Accessor>(db_files, 65)(db_files);
    auto *provider = method<Accessor>(opener, 6)(opener);
    auto initialize = [&](void *ctx) {
        auto *data = at<void *>(ctx, legacy ? 552 : 576);
        auto *local = at<void *>(data, 136);
        assert(method<Accessor>(local, 6)(local) == provider);
        using Initialize = std::unique_ptr<http::Params> (*)(void *, void *, void *);
        return method<Initialize>(provider, 6)(provider, local, nullptr);
    };

    using Slots = std::vector<std::pair<bool, Value>>;
    auto &proxy = at<std::string>(m.db, 16 + 104 + 624);
    auto &global = at<Slots>(m.db, legacy ? 1280 : 1336);
    auto user = legacy ? 90u : 92u;
    global.resize(user + 1);
    Value value;
    value.type = make_type(m, IB_VARCHAR);
    value.set_bytes("fixture-user");
    global[user] = {true, value};
    value.set_bytes("fixture-password");
    global[user - 1] = {true, value};
    if (!legacy) {
        auto &local = at<Slots>(client, 368);
        local.resize(95);
        value = Value{};
        value.is_null = false;
        value.type = make_type(m, IB_BOOL);
        local[93] = {true, value};
        value.type = make_type(m, IB_UBIGINT);
        value.data.lo = 123;
        local[94] = {true, value};
    }
    proxy = "http://proxy.invalid:4567";
    auto first = initialize(client);
    proxy.clear();
    auto second = initialize(other);
    auto &a = first->settings(legacy);
    auto &b = second->settings(legacy);
    assert(a.logger && b.logger && a.logger != b.logger);
    assert(a.proxy == "proxy.invalid" && a.proxy_port == 4567);
    assert(a.proxy_user == "fixture-user" && a.proxy_password == "fixture-password");
    assert(b.proxy.empty() && !b.proxy_port && b.proxy_user.empty() && b.proxy_password.empty());
    if (!legacy) {
        auto &local = static_cast<http::CurrentParams &>(*first);
        auto &defaults = static_cast<http::CurrentParams &>(*second);
        assert(!local.quota_throttled && local.throttled_wait_ms == 123);
        assert(defaults.quota_throttled && !defaults.throttled_wait_ms);
    }
    proxy = "proxy.invalid:70000";
    try {
        initialize(client);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), "proxy port"));
    }
    proxy.clear();
}

void check_services(bool legacy) {
    Module module;
    module.name = "client";
    module.version = legacy ? "v2.0.0" : "v2.0.1";
    load_catalog(module, [](void *) {});
    auto *logs = at<void *>(module.db, legacy ? 1824 : 1880);
    check_opener(at<void *>(module.db, legacy ? 1808 : 1864), module, nullptr, at<Shared>(logs, 200).get());
    Shared retained;
    {
        Context ctx(module);
        retained = at<Weak>(ctx.client()).lock();
    }
    // The client owns the wrapper even after the callback context goes away.
    auto *client = retained.get();
    assert(!at<void *>(client, legacy ? 576 : 600));
    auto *data = at<void *>(client, legacy ? 552 : 576);
    auto *files = at<void *>(data, 144);
    assert(method<Accessor>(files, 65)(files) == at<void *>(data, 136));
    check_opener(files, module, client, at<Shared>(client, legacy ? 64 : 88).get());
    auto *buffers = at<void *>(data, 152);
    assert(buffers && buffers == at<Shared>(module.db, legacy ? 1640 : 1696).get());
    assert(method<uint64_t (*)(void *)>(buffers, 15)(buffers) == 0);
    auto *heap = method<Allocator *(*)(void *)>(buffers, 23)(buffers);
    assert(heap == allocator());
    auto *block = heap->allocate(heap->private_data, 16);
    block[15] = 42;
    block = heap->reallocate(heap->private_data, block, 16, 4096);
    assert(block[15] == 42);
    heap->free(heap->private_data, block, 4096);

    Context other(module);
    check_http(module, client, other.client(), legacy);
    auto *other_data = at<void *>(other.client(), legacy ? 552 : 576);
    assert(at<void *>(other_data, 152) == buffers);
    // OperatorProfiler reads both flags even when a package creates its
    // own ThreadContext. Live I/O counters still belong to one client.
    auto profiler = at<Shared>(data);
    auto second_profiler = at<Shared>(other_data);
    assert(profiler && second_profiler && profiler != second_profiler);
    assert(at<void *>(profiler.get()) == client && at<void *>(second_profiler.get()) == other.client());
    assert(!at<bool>(profiler.get(), legacy ? 360 : 520));
    assert(!at<bool>(at<void *>(profiler.get()), legacy ? 80 : 104));
    assert(!at<std::atomic<bool>>(profiler.get(), 8).load());
    auto bytes_read = legacy ? 152 : 160;
    assert(at<std::atomic<uint64_t>>(profiler.get(), bytes_read).fetch_add(32) == 0);
    assert(at<std::atomic<uint64_t>>(second_profiler.get(), bytes_read).load() == 0);
    // DatabaseManager::GetDatabases(context) appends this slot to its result.
    auto temp = at<Shared>(data, 16);
    assert(temp && temp != at<Shared>(other_data, 16));
    assert(at<std::string>(temp.get(), 32) == "temp" && at<int>(temp.get(), 408) == 3);
    assert(at<Weak>(temp.get(), 256).lock() == temp);
    auto *catalog = at<void *>(temp.get(), 392);
    assert(catalog && at<void *>(catalog, 8) == temp.get());
    assert(method<std::string (*)(void *)>(catalog, 7)(catalog) == "iceblood");
    assert(at<void *>(at<void *>(temp.get(), 400), 8) == temp.get());
    auto *engine = at<void *>(data, 88);
    auto *second = at<void *>(other_data, 88);
    assert(engine && second && engine != second);
    std::lock_guard<std::mutex> guard(at<std::mutex>(engine));
    auto *state = at<void *>(engine, 48);
    auto *other_state = at<void *>(second, 48);
    assert(state && other_state && state != other_state);
    assert(at<uint64_t>(state) == 1442695040888963407ULL);
    const auto saved = at<uint64_t>(other_state, 8);
    at<uint64_t>(state, 8) = ~saved;
    assert(at<uint64_t>(other_state, 8) == saved);
    if (!legacy) assert(!at<bool>(engine, 56) && !at<bool>(second, 56));

    auto *search = at<void *>(data, 96);
    assert(at<void *>(search) == client);
    auto *entries = at<void *>(search, 8);
    const size_t stride = legacy ? 72 : 96;
    assert(at<std::string>(entries) == "temp");
    assert(at<std::string>(entries, stride) == "system");
    assert(at<std::string>(entries, stride * 2) == "system");
    assert(at<std::string>(data, 104) == "system");
}

// Statement events precede transaction events only in 2.0.1.
struct QueryEvents {
    std::string events;
    virtual ~QueryEvents() = default;
    virtual void query(void *) { events += 'q'; }
    virtual void end() { assert(false); }
    virtual void end(void *) { assert(false); }
    virtual void end(void *, HookError *error) { events += error ? 'E' : 'e'; }
};
struct StatementEvents : QueryEvents {
    virtual void statement(void *) { events += 's'; }
    virtual void finish(void *) { assert(false); }
    virtual void finish(void *, HookError *error) { events += error ? 'F' : 'f'; }
};
template<bool patch> struct TransactionEvents : std::conditional_t<patch, StatementEvents, QueryEvents> {
    virtual void begin(void *tx, void *client) {
        assert(tx && at<void *>(client, patch ? 600 : 576) == tx);
        this->events += 't';
    }
    virtual void commit(void *tx, void *client) {
        assert(tx && !at<void *>(client, patch ? 600 : 576));
        this->events += 'c';
    }
    virtual void rollback(void *, void *) { assert(false); }
    virtual void rollback(void *, void *, HookError *) { this->events += 'r'; }
};
template<bool patch> struct NestedHook {
    std::shared_ptr<TransactionEvents<patch>> state = std::make_shared<TransactionEvents<patch>>();
    virtual ~NestedHook() = default;
    virtual void open(void *client) {
        auto *registry = at<void *>(client, patch ? 80 : 56);
        at<std::unordered_map<std::string, Shared>>(registry, 48)["nested"] = state;
        at<std::atomic<bool>>(registry, 120) = true;
    }
    virtual void close(void *) {}
};

template<bool patch> void check_nested_queries() {
    Module m;
    m.name = "nested";
    m.version = patch ? "v2.0.1" : "v2.0.0";
    load_catalog(m, [](void *) {});
    auto hook = std::make_shared<NestedHook<patch>>();
    add_callback(m, hook);
    for (auto role : {Context::Role::bind, Context::Role::query}) {
        auto &events = hook->state->events;
        events.clear();
        {
            Context outer(m, role);
            auto &client = at<duckdb::ClientContext>(outer.client());
            auto *original = &duckdb::MetaTransaction::Get(client);
            for (const char *error : {"", "nested failure"}) {
                auto nested = begin_callback_query(m, outer.client());
                end_callback_query(nested, *error ? error : nullptr);
                assert(&duckdb::MetaTransaction::Get(client) == original);
            }
        }
        if (role == Context::Role::bind)
            assert(events == (patch ? "qsfeqsFE" : "qeqE"));
        else
            assert(events == (patch ? "tqsqsfeqsFEfce" : "tqqeqEce"));
    }
}

struct Observer {
    bool legacy;
    std::vector<uint64_t> opened, closed;
    explicit Observer(bool legacy) : legacy(legacy) {}
    virtual ~Observer() = default;
    virtual void open(void *client) {
        auto &context = at<duckdb::ClientContext>(client);
        auto &db = duckdb::DatabaseInstance::GetDatabase(context);
        auto &manager = duckdb::ConnectionManager::Get(db);
        assert(manager.GetConnectionCount() == opened.size());
        assert(at<uint8_t>(client, legacy ? 800 : 824) == !opened.empty());
        assert(!at<void *>(client, legacy ? 576 : 600));
        if (!legacy) assert(!at<Shared>(client, 56) && !at<uint64_t>(client, 72));
        opened.push_back(at<uint64_t>(client, legacy ? 792 : 816));
    }
    virtual void close(void *client) {
        assert(at<Weak>(client).lock().get() == client);
        closed.push_back(at<uint64_t>(client, legacy ? 792 : 816));
    }
};

void check_connections(bool legacy) {
    Module m;
    m.name = "connections";
    m.version = legacy ? "v2.0.0" : "v2.0.1";
    load_catalog(m, [](void *) {});
    auto hook = std::make_shared<Observer>(legacy);
    add_callback(m, hook);
    auto &db = at<duckdb::DatabaseInstance>(m.db);
    auto &manager = db.GetConnectionManager();
    auto &current = at<std::atomic<uint64_t>>(&manager, 112);
    // A package using its private AssignConnectionId runs between two
    // imported connections and must not consume the next client's ID.
    uint64_t first, second;
    auto root = make_connection_client(m, first);
    auto other = current.fetch_add(1) + 1;
    auto nested = make_connection_client(m, second, true, legacy ? nullptr : root.get());
    assert(first + 1 == other && second == other + 1);
    assert((hook->opened == std::vector<uint64_t>{first, second}));
    assert(manager.GetConnectionCount() == 2);
    auto self = at<Weak>(root.get()).lock();
    assert(self == root && !root.owner_before(self) && !self.owner_before(root));

    auto &client = at<duckdb::ClientContext>(root.get());
    assert(&duckdb::ConnectionManager::Get(client) == &manager);
    assert(&db.GetDatabaseManager() == at<void *>(m.db, legacy ? 1656 : 1712));
    auto &data = duckdb::ClientData::Get(client);
    assert(&data == at<void *>(root.get(), legacy ? 552 : 576));
    assert(&duckdb::ClientConfig::GetConfig(client) == &at<duckdb::ClientConfig>(root.get(), legacy ? 80 : 104));
    auto &temp = *at<duckdb::AttachedDatabase *>(&data, 16);
    auto &catalog = *at<duckdb::Catalog *>(&temp, 392);
    auto &other_data = duckdb::ClientData::Get(at<duckdb::ClientContext>(nested.get()));
    auto &foreign = *at<duckdb::AttachedDatabase *>(&other_data, 16);
    uint64_t query;
    {
        auto scope = begin_callback_query(m, root.get());
        auto &tx = duckdb::MetaTransaction::Get(client);
        query = tx.GetActiveQuery();
        auto &local = duckdb::Transaction::Get(client, temp);
        assert(tx.IsReadOnly() && local.IsReadOnly());
        assert(&local == &duckdb::Transaction::Get(client, catalog));
        assert(!duckdb::Transaction::TryGet(client, foreign));
        try {
            duckdb::Transaction::Get(client, foreign);
            assert(false);
        } catch (const std::runtime_error &e) {
            assert(std::strstr(e.what(), "outside"));
        }
        end_callback_query(scope, "aborted");
        assert(!at<void *>(root.get(), legacy ? 576 : 600));
    }
    {
        auto scope = begin_callback_query(m, root.get());
        assert(duckdb::MetaTransaction::Get(client).GetActiveQuery() != query);
    }
    try {
        duckdb::MetaTransaction::Get(client);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), "no active"));
    }
    if (!legacy) {
        assert(at<Shared>(nested.get(), 56) == root && at<uint64_t>(nested.get(), 72) == 1);
        uint64_t third;
        auto child = make_connection_client(m, third, true, nested.get());
        assert(at<Shared>(child.get(), 56) == root && at<uint64_t>(child.get(), 72) == 2);
        close_connection_client(child.get());
        assert(hook->closed == std::vector<uint64_t>{third});
    }
    close_connection_client(root.get());
    root.reset();
    assert(hook->closed.back() == first && manager.GetConnectionCount() == 1);
    assert(manager.GetConnectionList() == std::vector<Shared>{nested});
    assert(&duckdb::ClientData::Get(client) == &data);
    close_connection_client(nested.get());
    assert(hook->closed.back() == second && hook->closed.size() == hook->opened.size());
    assert(manager.GetConnectionList().empty() && !manager.GetConnectionCount());
}

void check(bool legacy) {
    Module module;
    module.version = legacy ? "v2.0.0" : "v2.0.1";
    module.catalog = std::make_shared<int>(42);
    module.db = module.catalog.get();
    Function fn;
    fn.name = "f";
    fn.args = {IB_INTEGER, IB_VARCHAR};
    fn.desc.result = IB_BIGINT;
    fn.desc.flags = IB_VOLATILE | IB_CALLED_ON_NULL;

    Weak cached, session;
    {
        Expression e(module, fn);
        auto *state = e.state();
        auto *expr = e.expr();
        assert(at<void *>(state, 8) == expr);
        auto *root = at<void *>(state, 16);
        assert(at<void *>(root) == state);
        auto *executor = at<void *>(root, 8);
        assert(at<void *>(executor, 32) == e.client());
        assert(at<void *>(e.execution()) == e.client());
        assert(at<void *>(e.execution(), 8));
        assert(!at<void *>(e.execution(), 16));
        assert(at<Shared>(e.client(), 16).get() == module.db);
        session = at<Weak>(e.client());
        assert(session.lock().get() == e.client());
        auto *registry = at<void *>(e.client(), legacy ? 56 : 80);
        auto &states = at<std::unordered_map<std::string, Shared>>(registry, sizeof(std::mutex));
        states["cache"] = std::make_shared<int>(1);
        cached = states.at("cache");

        assert(at<uint8_t>(expr, 8) == 141 && at<uint8_t>(expr, 9) == 33);
        assert(at<LogicalType>(expr, 56).id() == make_type(module, IB_BIGINT).id());
        assert(e.bound_function() == &at<uint8_t>(expr, 72));
        assert(&at<std::vector<void *>>(expr, 472) == &e.children());
        assert(e.children().size() == 2);
        using Render = std::string (*)(void *);
        using Flag = bool (*)(void *);
        assert(method<Render>(expr, 8)(expr) == "f(#0, #1)");
        assert(method<Flag>(expr, 13)(expr)); // volatile
        assert(!method<Flag>(expr, 15)(expr)); // called on null
        auto &types = at<std::vector<LogicalType>>(state, 48);
        assert(types.size() == 2);
        for (size_t i = 0; i < e.children().size(); ++i) {
            auto *child = e.children()[i];
            assert(at<uint8_t>(child, 8) == 227 && at<uint8_t>(child, 9) == 36);
            assert(at<uint64_t>(child, 72) == i);
            assert(at<LogicalType>(child, 56).id() == make_type(module, fn.args[i]).id());
            assert(types[i].id() == at<LogicalType>(child, 56).id());
            assert(!method<Flag>(child, 16)(child)); // column references are not foldable
        }
        int bind, local;
        e.set_bind_info(&bind);
        e.set_local_state(&local);
        assert(at<void *>(expr, 496) == &bind);
        assert(at<void *>(state, 176) == &local);

        // A binder may replace a child before the adapter rejects the change.
        auto *first = e.children()[0];
        assert(e.arguments_unchanged());
        at<LogicalType>(first, 56) = make_type(module, IB_INTEGER);
        assert(e.arguments_unchanged());
        at<LogicalType>(first, 56) = make_type(module, IB_DATE);
        assert(!e.arguments_unchanged());
        at<LogicalType>(first, 56) = make_type(module, IB_INTEGER);
        at<uint64_t>(first, 72) = 1;
        assert(!e.arguments_unchanged());
        at<uint64_t>(first, 72) = 0;
        auto copy = method<Owned (*)(void *)>(first, legacy ? 18 : 19)(first);
        assert(copy.get() != first && method<Render>(copy.get(), 8)(copy.get()) == "#0");
        assert(method<bool (*)(void *, void *)>(first, 10)(first, copy.get()));
        Destroy{}(first);
        e.children()[0] = copy.release();
        assert(!e.arguments_unchanged());
    }
    assert(cached.expired() && session.expired());
    fn.desc.kind = IB_AGGREGATE;
    Expression aggregate(module, fn, ib_call{}, Context::Role::bind);
    assert(aggregate.arguments_unchanged());
    auto second = aggregate.children().at(1);
    assert(at<uint8_t>(second, 8) == 228 && at<uint8_t>(second, 9) == 28);
    assert(!method<bool (*)(void *)>(second, 16)(second));
    assert(at<uint64_t>(second, 72) == 0 && at<uint64_t>(second, 80) == 1 && at<uint64_t>(second, 88) == 0);
    at<uint64_t>(second, 80) = 0;
    assert(!aggregate.arguments_unchanged());
}
}

int main() {
    check_nested_queries<true>();
    check_nested_queries<false>();
    check_connections(true);
    check_connections(false);
    check_services(true);
    check_services(false);
    check(true);
    check(false);
}
