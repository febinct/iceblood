// Exercise both versions of the cast provider ABI without a DuckDB runtime.
#include "casts.hpp"
#include "custom_cast.hpp"
#include "vectors.hpp"
#include <cassert>
#include <limits>
#include <unordered_map>

using namespace ibcpp;
using namespace ibcpp::cast_abi;

namespace {
struct Hash {
    size_t operator()(const LogicalType &t) const { return t.id(); }
};
template<class T> using Types = std::unordered_map<LogicalType, T, Hash>;
template<class T> using Ids = std::unordered_map<uint8_t, T>;
template<class Result> struct Map {
    virtual ~Map() = default;
    struct Node {
        Result bound;
        Bind<Result> bind;
        int64_t cost;
    };
    Ids<Types<Ids<Types<Node>>>> entries;
};

int live = 0;
struct State {
    uint64_t n = 0;
    State() { ++live; }
    virtual ~State() { --live; }
};

template<class Result> Result bind_cast(Input &input, const LogicalType &source, const LogicalType &target) {
    assert(input.set && input.client && input.info);
    assert(source.id() == 13 && source.alias().empty() && target.alias() == "An_ID");
    Result bound;
    bound.data.reset(new State);
    bound.init = [](Local &params) {
        assert(params.data && params.client);
        return Owned(new State);
    };
    bound.function = [](const void *in, void *out, uint64_t count, Parameters &params) {
        assert(params.data && params.local && !params.strict && count <= 2048);
        auto &state = *static_cast<State *>(params.local);
        auto target = copy_type(out);
        assert(target.alias() == "An_ID");
        bool valid = true;
        for (uint64_t i = 0; i < count; ++i) {
            auto v = vector_value(in, i);
            if (!v.is_null && !v.data.lo) {
                if (!params.error) throw std::runtime_error("zero is invalid");
                *params.error = "zero is invalid";
                v.is_null = true;
                valid = false;
            }
            v.type = target;
            v.data.lo += ++state.n;
            set_vector_value(out, i, v);
        }
        return valid;
    };
    return bound;
}

template<class Result> Result provider(Input &input, const LogicalType &s, const LogicalType &t) {
    auto &map = *static_cast<Map<Result> *>(input.info);
    auto &node = map.entries.at(s.id()).at(s).at(t.id()).at(t);
    return node.bind(input, s, t);
}

template<class Result> void numeric_cast(bool patch) {
    Module m;
    auto bind = reinterpret_cast<Result (*)(void *, const LogicalType &, const LogicalType &)>(default_cast_binder(patch));
    auto target = make_type(m, IB_VARCHAR);
    auto check = [&](uint64_t tag, void *data, const std::string &expected) {
        auto bound = bind(nullptr, make_type(m, tag), target);
        assert(bound.function);
        uint8_t valid[] = {1, 0};
        ib_vector input{tag, data, valid};
        Chunk in(m, &input, 1, 2), out(m, std::vector<uint64_t>{IB_VARCHAR}, 2);
        Parameters params{};
        assert(bound.function(in.vector(), out.vector(), 2, params));
        assert(vector_value(out.vector(), 0).bytes() == expected);
        assert(vector_value(out.vector(), 1).is_null);
    };
    int64_t integer = INT64_MIN;
    check(IB_BIGINT, &integer, "-9223372036854775808");
    ib_wide value{uint64_t(-12), UINT64_MAX};
    check(IB_DECIMAL(38, 4), &value, "-0.0012");
    double n = 1.0 / 3;
    check(IB_FLOAT, &n, "0.33333334");
    n = -0.0;
    check(IB_DOUBLE, &n, "-0.0");
    n = std::numeric_limits<double>::infinity();
    check(IB_DOUBLE, &n, "inf");
    auto alias = make_type(m, IB_INTEGER);
    alias.set_alias("custom");
    assert(!bind(nullptr, alias, target).function);
    assert(!bind(nullptr, make_type(m, IB_INTEGER), make_type(m, IB_JSON)).function);
}

template<class Result> void check(bool patch) {
    CastRegistry casts;
    Module m;
    m.name = "cast_test";
    m.version = patch ? "v2.0.1" : "v2.0.0";
    load_catalog(m, [](void *) {});
    auto map = new Map<Result>;
    auto source = make_type(m, IB_INTEGER), target = make_type(m, IB_BIGINT);
    target.set_alias("An_ID");
    auto &node = map->entries[source.id()][source][target.id()][target];
    node.bind = bind_cast<Result>;
    node.cost = 9;
    casts.map = map;
    casts.providers.push_back({reinterpret_cast<CastBinder>(provider<Result>), Owned(map)});
    publish_casts(m, map, &casts, patch);
    uint64_t seen = 0;
    for (auto &f : m.functions) {
        if (f->desc.kind != IB_CAST && f->desc.kind != IB_TRY_CAST) continue;
        ++seen;
        assert(f->name == "cast__416e5f4944_10" && f->desc.argc == 1 && f->desc.result == IB_BIGINT);
        assert(f->args[0] == IB_INTEGER && f->desc.flags == IB_VOLATILE);
        constexpr size_t count = 2050;
        std::vector<uint8_t> valid(count, 1), written(count);
        std::vector<int64_t> input(count, 100), output(count);
        valid[1] = 0;
        input[2] = 0;
        ib_vector from{IB_INTEGER, input.data(), valid.data()}, to{IB_BIGINT, output.data(), written.data()};
        char error[IB_ERROR_SIZE]{};
        ib_call call{count, 1, &from, &to, nullptr, nullptr, f.get(), error, nullptr, nullptr};
        if (f->desc.kind == IB_CAST) {
            assert(!f->desc.scalar(&call) && std::string(error) == "zero is invalid");
        } else {
            assert(f->desc.scalar(&call));
            assert(written[0] && output[0] == 101 && !written[1] && !written[2] && written[3]);
            assert(written.back() && output.back() == 100 + count);
        }
        if (call.release) call.release(call.owner);
        assert(!live);
    }
    assert(seen == 2);
}
}

int main() {
    numeric_cast<Bound>(false);
    numeric_cast<Current>(true);
    check<Bound>(false);
    check<Current>(true);
}
