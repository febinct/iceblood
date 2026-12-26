// Exercise the system catalog transaction through the package ABI.
#include "context.hpp"
#include <atomic>
#include <cassert>
#include <unordered_map>

using namespace ibcpp;
namespace {
using Shared = std::shared_ptr<void>;
using Weak = std::weak_ptr<void>;
using Counter = std::atomic<uint64_t>;

template<class T> T method(void *object, size_t slot) {
    return at<T>(at<void *>(object), slot * sizeof(void *));
}

template<class F> void blocked(F fn) {
    try {
        fn();
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), "read-only"));
    }
}

struct AddressHash {
    size_t operator()(void *p) const { return std::hash<void *>{}(p); }
};
struct Reference {
    int state;
    void *transaction;
};
struct Snapshot {
    uint64_t id, bound;
};

void check(bool legacy) {
    Module module;
    module.name = "transactions";
    module.version = legacy ? "v2.0.0" : "v2.0.1";
    load_catalog(module, [](void *) {});
    auto *databases = at<void *>(module.db, legacy ? 1656 : 1712);
    auto *system = at<Shared>(databases, 8).get();
    auto *manager = at<void *>(system, 400);
    assert(manager && at<void *>(manager, 8) == system);
    assert(!method<bool (*)(void *)>(manager, 6)(manager));
    Weak owner;
    {
        Context first(module), second(module);
        auto *client = first.client();
        auto offset = legacy ? 576 : 600;
        auto *meta = at<void *>(client, offset);
        auto *other = at<void *>(second.client(), offset);
        assert(meta && other && meta != other);
        assert(at<void *>(meta) == client && at<void *>(other) == second.client());
        assert(at<int64_t>(meta, 8) > 0 && at<uint64_t>(meta, 16) != at<uint64_t>(other, 16));
        assert(at<Counter>(meta, 120) != at<Counter>(other, 120));
        assert(!at<void *>(meta, 256) && at<bool>(meta, 264));
        assert(!at<void *>(meta, 432)); // No transaction-scoped secret storage.
        auto &opened = at<std::vector<void *>>(meta, 232);
        assert(opened.size() == 2 && opened.front() == system);
        using Registry = std::unordered_map<void *, Reference, AddressHash>;
        auto &registry = at<Registry>(meta, 176);
        assert(registry.size() == 2 && registry.at(system).state == 0);
        auto *temp = opened.back();
        assert(at<std::string>(temp, 32) == "temp");
        auto *temp_tx = registry.at(temp).transaction;
        assert(at<void *>(temp_tx, 8) == at<void *>(temp, 400) && at<bool>(temp_tx, 40));
        auto *tx = registry.at(system).transaction;
        assert(tx && tx != at<Registry>(other, 176).at(system).transaction);
        assert(at<void *>(tx, 8) == manager);
        owner = at<Weak>(tx, 16);
        assert(owner.lock().get() == client);
        assert(at<Counter>(tx, 32) == at<Counter>(meta, 120) && at<bool>(tx, 40));
        assert(!method<bool (*)(void *)>(tx, 4)(tx));
        auto snapshot = method<Snapshot (*)(void *)>(tx, 5)(tx);
        assert(snapshot.bound == 1 && snapshot.id == 0);

        blocked([&] { method<void (*)(void *)>(tx, 2)(tx); });
        blocked([&] { method<void (*)(void *, uint64_t)>(tx, 3)(tx, 1); });
        blocked([&] { method<void *(*)(void *, void *)>(manager, 2)(manager, client); });
        blocked([&] { method<void (*)(void *, void *, bool)>(manager, 5)(manager, client, true); });
        assert(at<bool>(tx, 40) && at<bool>(meta, 264));
    }
    assert(owner.expired());
}
}

int main() {
    check(true);
    check(false);
}
