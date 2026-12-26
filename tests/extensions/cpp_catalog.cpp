// Exercise registration through the public entry point with the package ABI.
#include "catalog.hpp"
#include "types.hpp"
#include <cassert>

using namespace ibcpp;
namespace {
struct Transaction { uint64_t fields[5]; };
struct Lookup { uint8_t kind = 2; std::vector<std::string> path; };
struct CreateType {
    char prefix[9]{};
    uint8_t kind = 8;
    char other[254]{};
    std::vector<std::string> path{"main", "custom"};
};
static_assert(offsetof(CreateType, path) == 264);

template<class T> T method(void *object, size_t slot) {
    return at<T>(at<void *>(object), slot * sizeof(void *));
}

template<class F> void fails(F &&fn, const char *reason) {
    try {
        fn();
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), reason));
        return;
    }
    assert(false);
}

int destroyed;
struct ProviderInfo {
    virtual ~ProviderInfo() { ++destroyed; }
};
struct Provider {
    void (*bind)();
    std::unique_ptr<ProviderInfo> info;
};

template<bool patch> void install(void *loader) {
    assert(at<std::string>(loader, 8) == "catalog_test");
    assert(at<std::string>(loader, 104) == "main");
    auto *db = at<void *>(loader);
    assert(at<std::weak_ptr<void>>(db).lock().get() == db);
    auto *manager = at<void *>(db, patch ? 1712 : 1656);
    auto *system = at<void *>(manager, 8);
    auto *catalog = at<void *>(system, 392);
    assert(at<void *>(catalog, 8) == system && at<void *>(system, 272) == db);

    using Find = void *(*)(void *, Transaction, const Lookup &, uint8_t);
    auto find = method<Find>(catalog, 9);
    auto *schema = find(catalog, {}, {2, {"MaIn"}}, 0);
    assert(schema && at<void *>(schema, 256) == catalog);
    assert(!find(catalog, {}, {2, {"other"}}, 1));
    fails([&] { find(catalog, {}, {2, {"other"}}, 0); }, "schema");
    fails([&] { find(catalog, {}, {26, {"main"}}, 0); }, "invalid");

    // The caller gets no catalog entry for a skipped custom type.
    CreateType type;
    using Create = void *(*)(void *, Transaction, CreateType &);
    auto create_type = method<Create>(schema, patch ? 31 : 30);
    assert(!create_type(schema, {}, type));

    struct Setting { bool changed; Value value; };
    auto &settings = at<std::vector<Setting>>(db, patch ? 1336 : 1280);
    for (auto i : {16, 17}) {
        const auto &s = settings.at(i);
        assert(s.changed && !s.value.is_null && s.value.type.id() == 10 && s.value.data.lo == 0);
    }
    auto *files = at<void *>(db, patch ? 1864 : 1808);
    fails([&] { method<void (*)()>(files, 2)(); }, "filesystem");

    // A provider can outlive the temporary loader, including on an exception.
    auto *types = at<void *>(db, patch ? 1632 : 1576);
    auto *casts = at<void *>(types, 8);
    at<std::vector<Provider>>(casts, 24).push_back({nullptr, std::make_unique<ProviderInfo>()});
    if (!patch) throw std::runtime_error("entry point failed");
}

void check(bool patch) {
    int before = destroyed;
    std::weak_ptr<void> owner;
    {
        Module m;
        m.name = "catalog_test";
        m.version = patch ? "v2.0.1" : "v2.0.0";
        if (patch) load_catalog(m, install<true>);
        else fails([&] { load_catalog(m, install<false>); }, "entry point failed");
        assert(m.db && m.functions.empty() && destroyed == before);
        owner = m.catalog;
        assert(!owner.expired());
    }
    assert(owner.expired() && destroyed == before + 1);
}
}

int main() {
    check(false);
    check(true);
    Module unsupported;
    unsupported.version = "v2.1.0";
    fails([&] { load_catalog(unsupported, install<true>); }, "unsupported");
    assert(!unsupported.db);
}
