// Exercise the database services through the layouts seen by a packaged extension.
#include "catalog.hpp"
#include "config_services.hpp"
#include "context.hpp"
#include "types.hpp"
#include <atomic>
#include <cassert>
#include <map>
#include <unordered_map>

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
struct IndexType {
    std::string name;
    void (*callbacks[7])(){};
    Shared info;
    void (*plan)() = nullptr, (*create)() = nullptr;
};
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

void check_offline(void *manager, void *db) {
    assert(manager && at<uint64_t>(manager, 256) == 0);
    auto *util = at<Publications>(manager, 48).at(0)->transport.get();
    assert(util && method<std::string (*)(void *)>(util, 2)(util) == "none");
    using Initialize = std::unique_ptr<void, Destroy> (*)(void *, void *, const std::string &);
    try {
        method<Initialize>(util, 4)(util, db, "fixture");
        assert(false);
    } catch (const std::runtime_error &) {
    }
}

constexpr size_t setting_index = 256;
using Slots = std::vector<std::pair<bool, Value>>;

template<bool patch> void install(void *loader) {
    auto *db = at<void *>(loader);
    Module types;
    auto &options = at<Map<Option>>(db, patch ? 1360 : 1304);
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

    auto *secrets = at<void *>(db, 96);
    assert(secrets && at<void *>(secrets, 344) == db);
    auto &providers = at<Map<Providers>>(secrets, 56);
    auto &kinds = at<Map<SecretType>>(secrets, 112);
    assert(kinds.emplace("demo", SecretType{"demo", nullptr, "fixture", "services"}).second);
    auto &set = providers["demo"];
    set.name = "demo";
    set.functions["fixture"] = Provider{"demo", "fixture", nullptr, {{"limit", option.type}}};

    // Even if an extension publishes a transport, it must never be selected for a query.
    auto *http = at<void *>(db, patch ? 1672 : 1616);
    check_offline(http, db);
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
        option = at<Map<Option>>(m.db, patch ? 1360 : 1304).at("service_limit").info;
        auto *indexes = at<void *>(m.db, patch ? 1648 : 1592);
        index = at<IndexTypes>(indexes, 48).at("demo").info;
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
            check_offline(http, m.db);
            assert(at<bool>(http, 248)); // pool closed
            check_secrets(m.db);
            check_clients<patch>(m);
        }
        assert(!option.expired() && !index.expired() && !cached.expired());
        assert(*std::static_pointer_cast<int>(cached.lock()) == 73);
    }
    assert(option.expired() && index.expired() && cached.expired() && logger.expired() && transport.expired());
}
}

int main() {
    for (bool fail : {false, true}) {
        check<false>(fail);
        check<true>(fail);
    }
}
