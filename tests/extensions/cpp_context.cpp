// Exercise the callback ABI without a DuckDB installation.
#include "context.hpp"
#include "types.hpp"
#include <cassert>
#include <mutex>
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
}
}

int main() {
    auto &heap = *allocator();
    auto *data = heap.allocate(heap.private_data, 16);
    data[15] = 42;
    data = heap.reallocate(heap.private_data, data, 16, 4096);
    assert(data[15] == 42);
    heap.free(heap.private_data, data, 4096);
    check(true);
    check(false);
}
