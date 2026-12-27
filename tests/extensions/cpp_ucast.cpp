// Exercise both versions of the cast provider ABI without a DuckDB runtime.
#include "casts.hpp"
#include "aliases.hpp"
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

template<class Result> void integer_cast(bool patch) {
    Module m;
    auto bind = reinterpret_cast<Result (*)(void *, const LogicalType &, const LogicalType &)>(default_cast_binder(patch));
    auto check = [&](uint64_t from, uint64_t to, ib_wide value, bool fits, ib_wide expected = {}) {
        auto bound = bind(nullptr, make_type(m, from), make_type(m, to));
        assert(bound.function);
        Chunk in(m, std::vector<uint64_t>{from}, 3), out(m, std::vector<uint64_t>{to}, 3);
        auto type = make_type(m, from);
        set_vector_value(in.vector(), 0, Value{type, false, value});
        set_vector_value(in.vector(), 1, Value{type});
        set_vector_value(in.vector(), 2, Value{type, false, {7, 0}});
        std::string error;
        Parameters params{};
        params.error = &error;
        assert(bound.function(in.vector(), out.vector(), 3, params) == fits);
        assert(error.empty() == fits);
        auto first = vector_value(out.vector(), 0);
        assert(first.is_null != fits);
        if (fits) assert(first.data.lo == expected.lo && first.data.hi == expected.hi);
        assert(vector_value(out.vector(), 1).is_null);
        assert(vector_value(out.vector(), 2).data.lo == 7);
        if (!fits) {
            params.error = nullptr;
            try {
                bound.function(in.vector(), out.vector(), 1, params);
                assert(false);
            } catch (const std::runtime_error &e) {
                assert(std::strstr(e.what(), "out of range"));
            }
        }
    };
    check(IB_INTEGER, IB_BIGINT, {uint64_t(INT32_MIN), 0}, true, {uint64_t(INT32_MIN), 0});
    check(IB_UINTEGER, IB_BIGINT, {UINT32_MAX, 0}, true, {UINT32_MAX, 0});
    check(IB_SMALLINT, IB_HUGEINT, {UINT64_MAX, 0}, true, {UINT64_MAX, UINT64_MAX});
    check(IB_UBIGINT, IB_HUGEINT, {UINT64_MAX, 0}, true, {UINT64_MAX, 0});
    check(IB_UBIGINT, IB_BIGINT, {UINT64_MAX, 0}, false);
    check(IB_INTEGER, IB_UTINYINT, {UINT64_MAX, 0}, false);
    check(IB_BIGINT, IB_TINYINT, {128, 0}, false);
    check(IB_BIGINT, IB_TINYINT, {uint64_t(-129), 0}, false);
    check(IB_UHUGEINT, IB_HUGEINT, {0, uint64_t(1) << 63}, false);
    check(IB_HUGEINT, IB_UBIGINT, {0, 1}, false);
    auto alias = make_type(m, IB_BIGINT);
    alias.set_alias("opaque");
    assert(!bind(nullptr, make_type(m, IB_INTEGER), alias).function);
}

struct Transaction { uint64_t words[5]; };
struct Lookup { uint8_t kind; std::vector<std::string> path; };
struct Create {
    char padding[9]{};
    uint8_t kind = 8, conflict = 0;
    bool temporary = true, internal = true;
    char other[251]{};
    std::vector<std::string> path{"main", "Coordinate"};
    std::string empty;
    LogicalType type;
    void *query = nullptr;
    TypeConstructors constructors;
};
static_assert(offsetof(Create, type) == 320);

template<bool patch> void install(void *loader) {
    auto *db = at<void *>(loader);
    auto *manager = at<void *>(db, patch ? 1712 : 1656);
    auto *catalog = at<void *>(at<void *>(manager, 8), 392);
    auto schema_for = at<void *(*)(void *, Transaction, const Lookup &, uint8_t)>(at<void *>(catalog), 9 * 8);
    auto *schema = schema_for(catalog, {}, {2, {"main"}}, 0);
    auto create = at<void *(*)(void *, Transaction, Create &)>(at<void *>(schema), (patch ? 31 : 30) * 8);
    Module storage;
    Create info;
    info.type = make_type(storage, storage.shape(IB_STRUCT, {{"ordinate", IB_INTEGER}}));
    info.type.set_alias("Coordinate");
    assert(create(schema, {}, info));
}

template<class Result> void named_struct(bool patch) {
    struct Bare {
        void *vptr = nullptr;
        uint8_t kind = 1, id = 100, physical = 24, immortal = 1;
        uint32_t refs = 0;
        std::string alias;
        void *extension = nullptr;
    } bare, plain;
    bare.alias = "Coordinate";
    CastRegistry casts;
    Module m;
    m.name = "cast_test";
    m.version = patch ? "v2.0.1" : "v2.0.0";
    load_catalog(m, patch ? install<true> : install<false>);
    auto map = new Map<Result>;
    auto source = make_type(m, IB_INTEGER);
    LogicalType target(reinterpret_cast<TypeInfo *>(&bare));
    auto &node = map->entries[source.id()][source][target.id()][target];
    node.bind = [](Input &, const LogicalType &, const LogicalType &key) {
        assert(key.alias() == "Coordinate" && !key.child_count());
        Result bound;
        bound.function = [](const void *in, void *out, uint64_t count, Parameters &) {
            auto type = copy_type(out);
            assert(type.alias() == "Coordinate" && type.child_count() == 1 && count == 1);
            Value result{type};
            result.set_children({vector_value(in, 0)});
            set_vector_value(out, 0, result);
            return true;
        };
        return bound;
    };
    node.cost = -1;
    LogicalType anonymous(reinterpret_cast<TypeInfo *>(&plain));
    auto &reverse = map->entries[target.id()][target][anonymous.id()][anonymous];
    reverse.bind = [](Input &, const LogicalType &source, const LogicalType &target) {
        assert(source.alias() == "Coordinate" && target.alias().empty() && !target.child_count());
        Result bound;
        bound.function = [](const void *in, void *out, uint64_t count, Parameters &) {
            auto type = copy_type(out);
            assert(type.alias().empty() && type.child_count() == 1 && count == 1);
            auto input = vector_value(in, 0);
            assert(input.type.alias() == "Coordinate");
            Value result{type};
            result.set_children({input.children().at(0)});
            set_vector_value(out, 0, result);
            return true;
        };
        return bound;
    };
    reverse.cost = -1;
    casts.map = map;
    casts.providers.push_back({reinterpret_cast<CastBinder>(provider<Result>), Owned(map)});
    publish_casts(m, map, &casts, patch);
    uint64_t seen = 0;
    for (auto &fn : m.functions) {
        if (fn->desc.kind != IB_CAST && fn->desc.kind != IB_TRY_CAST) continue;
        ++seen;
        int64_t value = 17;
        uint8_t valid = 1, written = 0;
        ib_string packed{};
        std::string bytes(1, 1);
        bytes.append(reinterpret_cast<const char *>(&value), sizeof(value));
        ib_string nested{bytes.data(), bytes.size()};
        ib_vector from{IB_INTEGER, &value, &valid}, to{fn->desc.result, &packed, &written};
        if (fn->args[0] != IB_INTEGER) from = {fn->args[0], &nested, &valid};
        char error[IB_ERROR_SIZE]{};
        ib_call call{1, 1, &from, &to, nullptr, nullptr, fn.get(), error, nullptr, nullptr};
        assert(fn->desc.scalar(&call) && written);
        assert(make_value(m, to).children().at(0).data.lo == 17);
        call.release(call.owner);
    }
    assert(seen == 4);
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
    integer_cast<Bound>(false);
    integer_cast<Current>(true);
    named_struct<Bound>(false);
    named_struct<Current>(true);
    check<Bound>(false);
    check<Current>(true);
}
