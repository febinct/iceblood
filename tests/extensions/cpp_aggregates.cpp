// Exercise a nullary extension aggregate through the Iceblood callbacks.
// The data and finalize-local objects are owned by the adapter.
#include "aggregates.hpp"
#include "context.hpp"
#include "config_services.hpp"
#include "types.hpp"
#include "registration.hpp"
#include <cassert>

using namespace ibcpp;
namespace {
int live = 0, destroyed = 0;
bool change_args = false, fail_init = false, fail_finalize = false;
struct Token {
    int value;
    explicit Token(int value) : value(value) { ++live; }
    virtual ~Token() { --live; }
};
using Owner = std::unique_ptr<Token>;

struct Definition {
    void *vptr = nullptr;
    std::string name, extra;
    std::vector<std::string> path;
    std::string empty;
    std::vector<void *> parameters;
    std::shared_ptr<void> kwargs;
    LogicalType result;
    uint8_t properties[16]{};
    uint64_t (*size)(void *);
    void (*init)(void *, void **, uint64_t);
    void (*update)(void *, void *, uint64_t, void *, uint64_t);
    void (*combine)(void *, void *, void *, uint64_t);
    void (*finalize)(void *, void *, void *, uint64_t, uint64_t);
    Owner (*local)(void *, Token *);
    void *reserved[4]{};
    Owner (*bind)(void *);
    void *unbind = nullptr;
    void (*destroy)(void *, void *, uint64_t);
    uint8_t tail[80]{};
    std::shared_ptr<void> info;
};
static_assert(sizeof(Definition) == 392);

template<class T> T *values(void *vector) {
    void *buffer = at<void *>(vector, 8);
    auto data = at<void *(*)(void *)>(at<void *>(buffer), 16);
    return static_cast<T *>(data(buffer));
}

// The bind context is cached in the function, spanning every group. It
// must not begin a transaction/query and commit it at extension unload.
struct BindState {
    virtual ~BindState() = default;
    virtual void query(void *) { assert(false); }
    virtual void end() { assert(false); }
    virtual void end(void *) { assert(false); }
    virtual void end(void *, void *) { assert(false); }
    virtual void transaction(void *, void *) { assert(false); }
};
struct Observer {
    int clients = 0;
    virtual ~Observer() = default;
    virtual void open(void *client) {
        ++clients;
        auto *registry = at<void *>(client, 56);
        using States = std::unordered_map<std::string, std::shared_ptr<void>>;
        at<States>(registry, 48)["bind"] = std::make_shared<BindState>();
        at<std::atomic<bool>>(registry, 120) = true;
    }
    virtual void close(void *) { --clients; }
};

// Exercise the overloads through registration under a different name, as
// when a package imports an engine aggregate into its own function set.
void totals() {
    Module m;
    m.name = "totals";
    m.version = "v2.0.1";
    load_catalog(m, [](void *) {});
    for (std::string name : {"sum", "count", "count_star"})
        publish(m, layout::aggregate, "copied_" + name, aggregate_definitions(name));
    assert(m.functions.size() == 10);
    for (auto &fn : m.functions) {
        const auto &f = fn->desc;
        auto count = fn->name != "copied_sum";
        auto tag = f.argc ? f.args[0] : 0;
        bool star = !f.argc;
        if (tag == IB_ANY) tag = IB_INTEGER;
        if (tag == IB_ANY_DECIMAL) tag = IB_DECIMAL(8, 2);
        ib_wide wide[]{{1, 0}, {0, 0}, {3, 0}};
        int64_t data[]{1, 0, -3};
        double real[]{1, 0, -0.5};
        uint8_t valid[]{1, 0, 0}, present = 0;
        if (tag == IB_BOOL) data[2] = 1;
        const bool large = tag == IB_HUGEINT || tag >= 0x10000;
        ib_vector arg{tag, data, valid};
        if (large) arg.data = wide;
        if (tag == IB_DOUBLE) arg.data = real;
        ib_call_with_types frame{};
        auto &call = frame.base;
        char error[IB_ERROR_SIZE]{};
        call.error = error;
        call.user = fn.get();
        call.argc = frame.present = f.argc;
        call.args = star ? nullptr : &arg;
        ib_wide answer{};
        auto output = (f.flags & IB_RESOLVE_SCALAR) ? IB_DECIMAL(38, 2) : f.result;
        ib_vector out{output, &answer, &present};
        call.out = &out;
        std::vector<std::max_align_t> left(1 + f.state_size / sizeof(std::max_align_t)), right(left.size());
        call.state = left.data();
        call.count = 1;
        assert(f.init(&call) && f.finalize(&call));
        assert(bool(present) == count && answer.lo == 0);
        call.count = 3;
        assert(f.update(&call));
        call.state = right.data();
        valid[2] = 1;
        assert(f.init(&call) && f.update(&call));
        call.state = left.data();
        call.other = right.data();
        assert(f.combine(&call));
        call.other = nullptr;
        call.count = 1;
        assert(f.finalize(&call) && present);
        if (count) assert(answer.lo == (star ? 6u : 3u));
        else if (tag == IB_DOUBLE) {
            double value;
            std::memcpy(&value, &answer.lo, sizeof(value));
            assert(value == 1.5);
        } else if (large) assert(answer.lo == 5 && !answer.hi);
        else if (tag == IB_BOOL) assert(answer.lo == 3 && !answer.hi);
        else assert(answer.lo == UINT64_MAX && answer.hi == UINT64_MAX);
        if (tag == IB_HUGEINT) {
            wide[0] = {UINT64_MAX, INT64_MAX};
            assert(!f.update(&call) && std::strstr(error, "overflow"));
        }
        assert(f.destroy(&call));
        call.state = right.data();
        assert(f.destroy(&call));
    }
}

void check() {
    Module m;
    m.name = "aggregate";
    m.version = "v2.0.0";
    load_catalog(m, [](void *) {});
    auto observer = std::make_shared<Observer>();
    add_callback(m, observer);
    auto raw = std::make_shared<Definition>();
    Function fn;
    fn.module = &m;
    fn.name = "rows_seen";
    fn.definition = raw;
    fn.desc.kind = IB_AGGREGATE;
    fn.desc.result = IB_BIGINT;
    fn.desc.user = &fn;
    raw->result = make_type(m, fn.desc.result);
    raw->bind = [](void *input) {
        assert(at<void *>(input));
        auto *bound = at<void *>(input, 32);
        assert(at<void *>(input, 8) == &at<uint8_t>(bound, 216));
        if (change_args) ++at<uint64_t>(bound, 328);
        return std::make_unique<Token>(7);
    };
    raw->size = [](void *input) {
        assert(at<Token *>(input, 8)->value == 7);
        return sizeof(uint64_t *);
    };
    raw->init = [](void *input, void **states, uint64_t n) {
        assert(n == 1 && at<Token *>(input, 8)->value == 7);
        assert(reinterpret_cast<uintptr_t>(states[0]) % 16 == 0);
        if (fail_init) throw std::runtime_error("init failed");
        at<uint64_t *>(states[0]) = nullptr;
    };
    raw->update = [](void *, void *input, uint64_t argc, void *states, uint64_t n) {
        assert(argc == 0 && n <= 2048);
        auto **rows = values<uint64_t **>(states);
        auto &a = at<Allocator>(at<void *>(input, 16), 32);
        auto &count = *rows[0];
        if (!count) {
            auto *p = a.allocate(a.private_data, 8);
            at<uint64_t>(p) = 0;
            count = reinterpret_cast<uint64_t *>(a.reallocate(a.private_data, p, 8, 4096));
            a.free(a.private_data, p, 8);
        }
        for (uint64_t i = 0; i < n; ++i) ++**rows[i];
    };
    raw->combine = [](void *, void *, void *, uint64_t) { assert(false); };
    raw->local = [](void *, Token *data) { return std::make_unique<Token>(data->value + 1); };
    raw->finalize = [](void *states, void *input, void *result, uint64_t n, uint64_t offset) {
        assert(n == 1 && offset == 0);
        assert(at<Token *>(input, 48)->value == 8 && live == 2);
        if (fail_finalize) throw std::runtime_error("finalize failed");
        *values<uint64_t>(result) = **values<uint64_t **>(states)[0];
    };
    raw->destroy = [](void *states, void *, uint64_t) {
        assert(**values<uint64_t **>(states)[0] == 2049);
        ++destroyed;
    };

    change_args = true;
    try {
        register_aggregate(m, fn, raw.get());
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), "changed"));
    }
    assert(!live && !observer->clients);
    change_args = false;
    register_aggregate(m, fn, raw.get());
    assert(observer->clients == 1);
    auto &f = fn.desc;
    char error[IB_ERROR_SIZE]{};
    ib_call call{};
    call.error = error;
    call.user = &fn;
    for (int phase = 0; phase < 3; ++phase) {
        fail_init = phase == 0;
        fail_finalize = phase == 1;
        std::vector<std::max_align_t> state(1 + f.state_size / sizeof(std::max_align_t));
        call.state = state.data();
        assert(f.init(&call) == !fail_init);
        if (fail_init) {
            assert(std::strcmp(error, "init failed") == 0 && !destroyed);
            continue;
        }
        call.count = 2049;
        assert(f.update(&call));
        uint64_t result = 0;
        uint8_t valid = 0;
        ib_vector output{IB_BIGINT, &result, &valid};
        call.out = &output;
        call.count = 1;
        assert(f.finalize(&call) == !fail_finalize && live == 1);
        if (fail_finalize) assert(std::strcmp(error, "finalize failed") == 0);
        else assert(valid && result == 2049);
        if (call.release) call.release(call.owner);
        call = {};
        call.error = error;
        call.user = &fn;
        call.state = state.data();
        assert(f.destroy(&call) && destroyed == phase);
    }
    fn.data.reset();
    assert(!observer->clients);
}
}

int main() {
    totals();
    check();
    assert(!live);
}
