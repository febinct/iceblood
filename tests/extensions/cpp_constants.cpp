// Exercise the versioned expression ABI as a scalar bind callback would.
#include "context.hpp"
#include "constants.hpp"
#include <limits>
#include <cassert>

using namespace ibcpp;
namespace {
template<class F> F method(void *p, size_t slot) {
    return at<F>(at<void *>(p), slot * sizeof(void *));
}
using Flag = bool (*)(void *);
using Copy = std::unique_ptr<void, Destroy> (*)(void *);
using Render = std::string (*)(void *);
using Equal = bool (*)(void *, void *);

template<class F> void rejects(F fn) {
    try {
        fn();
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("expected invalid scalar literal metadata");
}

void check(bool legacy) {
    Module m;
    m.version = legacy ? "v2.0.0" : "v2.0.1";
    m.catalog = std::make_shared<int>(42);
    m.db = m.catalog.get();
    Function fn;
    fn.name = "test";
    fn.args = {IB_INTEGER, IB_VARCHAR, IB_BIGINT, IB_INTEGER};
    fn.desc.result = IB_INTEGER;

    uint8_t valid[] = {1, 1}, invalid[] = {0, 0};
    int64_t numbers[] = {-42, -42};
    char text[] = "a'b";
    ib_string strings[] = {{text, 3}, {text, 3}};
    ib_vector args[] = {{IB_INTEGER, numbers, valid}, {IB_VARCHAR, strings, valid},
                        {IB_BIGINT, nullptr, invalid}, {IB_INTEGER, numbers, valid}};
    uint64_t mask = 7;
    ib_call call{};
    call.count = 2;
    call.argc = 4;
    call.args = args;
    call.other = &mask;
    Expression expr(m, fn, call);
    assert(expr.arguments_unchanged());
    assert(!method<Flag>(expr.expr(), 16)(expr.expr()));
    auto &children = expr.children();
    for (size_t i = 0; i < 3; ++i) {
        auto *p = children[i];
        assert(at<uint8_t>(p, 8) == 75 && at<uint8_t>(p, 9) == 31);
        assert(method<Flag>(p, 5)(p)); // scalar
        assert(method<Flag>(p, 16)(p)); // foldable
        assert(at<LogicalType>(p, 56) == at<Value>(p, 72).type);
        auto copy = method<Copy>(p, legacy ? 18 : 19)(p);
        assert(copy.get() != p && method<Equal>(p, 10)(p, copy.get()));
    }
    // Even an identical column is a reference if the host didn't mark it.
    auto *ref = children.at(3);
    assert(at<uint8_t>(ref, 9) == 36 && at<uint64_t>(ref, 72) == 3);
    assert(!method<Flag>(ref, 16)(ref));
    assert(at<Value>(children[2], 72).is_null);
    text[0] = 'z';
    assert(method<Render>(expr.expr(), 8)(expr.expr()) == "test(-42, 'a''b', NULL::BIGINT, #3)");
    auto &integer = at<Value>(children[0], 72);
    assert(int64_t(integer.data.lo) == -42);
    integer.data.lo = uint32_t(-42);
    integer.data.hi = 17;
    assert(expr.arguments_unchanged());
    assert(method<Render>(children[0], 8)(children[0]) == "-42");
    integer.data.lo = 1;
    assert(!expr.arguments_unchanged());
    integer.data.lo = uint64_t(-42);
    assert(expr.arguments_unchanged());
    at<Value>(children[1], 72).set_bytes("edited");
    assert(!expr.arguments_unchanged());

    call.count = 1;
    call.other = nullptr;
    Expression singleton(m, fn, call);
    for (auto *p : singleton.children()) assert(!method<Flag>(p, 16)(p));
    call.other = &mask;
    mask = 15;
    Expression all(m, fn, call);
    assert(method<Flag>(all.expr(), 16)(all.expr()));
    assert(all.arguments_unchanged());
    mask = 16;
    rejects([&] { Expression bad(m, fn, call); });
    mask = 1;
    args[0].type = IB_BIGINT;
    rejects([&] { Expression bad(m, fn, call); });
    args[0].type = IB_INTEGER;
    call.count = 0;
    rejects([&] { Expression bad(m, fn, call); });

    double zero = 0;
    fn.args[0] = IB_FLOAT;
    args[0] = {IB_FLOAT, &zero, valid};
    call.count = 1;
    Expression number(m, fn, call);
    auto *arg = number.children()[0];
    auto copy = method<Copy>(arg, legacy ? 18 : 19)(arg);
    auto &v = at<Value>(arg, 72);
    v.data = {UINT64_C(0x100000000), 123};
    assert(number.arguments_unchanged() && method<Equal>(arg, 10)(arg, copy.get()));
    at<float>(&v.data) = -0.0f;
    assert(!number.arguments_unchanged() && method<Equal>(arg, 10)(arg, copy.get()));
}
}

// Compare the SQL spelling of the bound constants with the projections
// from EXPLAIN (FORMAT JSON) in the reference engine.
static void rendering() {
    Module m;
    uint8_t valid = 1;
    auto value = [&](uint64_t type, void *data) { return make_value(m, {type, data, &valid}); };
    auto number = [&](uint64_t type, int64_t n) { return value(type, &n); };
    auto real = [&](uint64_t type, double n) { return render_literal(value(type, &n)); };
    auto text = [&](uint64_t type, std::string s) {
        ib_string bytes{s.data(), s.size()};
        return value(type, &bytes);
    };
    assert(real(IB_DOUBLE, 1) == "1.0");
    assert(real(IB_DOUBLE, -0.0) == "'-0.0'::DOUBLE");
    assert(real(IB_DOUBLE, 1e-4) == "0.0001");
    assert(real(IB_DOUBLE, 1e-5) == "1e-05");
    assert(real(IB_DOUBLE, 1e16) == "1e+16");
    assert(real(IB_FLOAT, 1.0 / 3.0) == "0.33333334");
    assert(real(IB_FLOAT, -std::numeric_limits<float>::infinity()) == "'-inf'::FLOAT");
    assert(real(IB_DOUBLE, std::numeric_limits<double>::infinity()) == "1e1000");
    assert(real(IB_DOUBLE, std::numeric_limits<double>::quiet_NaN()) == "'nan'::DOUBLE");
    double negative_zero = -0.0, inf = std::numeric_limits<double>::infinity();
    assert(render_scalar(value(IB_FLOAT, &negative_zero)) == "-0.0");
    assert(render_scalar(value(IB_DOUBLE, &inf)) == "inf");
    assert(render_scalar(Value{make_type(m, IB_DATE)}) == "NULL");
    assert(render_scalar(text(IB_VARCHAR, "a'b")) == "a'b");
    assert(render_scalar(number(IB_DATE, 11016)) == "2000-02-29");
    assert(render_scalar(text(IB_UUID, "0123456789abcdef")) == "30313233-3435-3637-3839-616263646566");
    ib_wide wide{0, uint64_t{1} << 63};
    assert(render_literal(value(IB_HUGEINT, &wide)) == "-170141183460469231731687303715884105728");
    wide = {UINT64_MAX, UINT64_MAX};
    assert(render_literal(value(IB_UHUGEINT, &wide)) == "340282366920938463463374607431768211455");
    wide = {uint64_t(-12), UINT64_MAX};
    assert(render_literal(value(IB_DECIMAL(38, 4), &wide)) == "-0.0012");
    wide = {uint16_t(-120), 45};
    assert(render_literal(value(IB_DECIMAL(4, 2), &wide)) == "-1.20");
    assert(render_literal(Value{make_type(m, IB_DECIMAL(4, 2))}) == "NULL::DECIMAL(4,2)");
    auto geo = m.shape(IB_GEOMETRY, {{"EPSG:4326", IB_BLOB}});
    assert(render_literal(Value{make_type(m, geo)}) == "NULL::GEOMETRY('EPSG:4326')");
    std::string point(21, '\0'); // Little-endian POINT(0 0).
    point[0] = point[1] = 1;
    std::string encoded = "'\\x01\\x01";
    for (size_t i = 2; i < point.size(); ++i) encoded += "\\x00";
    assert(render_literal(text(geo, point)) == encoded + "'::BLOB::GEOMETRY('EPSG:4326')");
    assert(render_literal(Value{make_type(m, IB_JSON)}) == "NULL::JSON");
    auto alias = text(IB_BLOB, "abc");
    alias.type.set_alias("custom");
    assert(render_literal(alias) == "'abc'::custom");
    assert(render_literal(text(IB_VARCHAR, std::string("a\0'b", 4))) == std::string("'a\0''b'", 7));
    assert(render_literal(text(IB_BLOB, std::string("a\0'\xFF", 4))) == "'a\\x00\\x27\\xFF'::BLOB");
    assert(render_literal(text(IB_UUID, "0123456789abcdef")) == "'30313233-3435-3637-3839-616263646566'::UUID");
    assert(render_literal(number(IB_DATE, 11016)) == "'2000-02-29'::DATE");
    assert(render_literal(number(IB_DATE, -719528)) == "'0001-01-01 (BC)'::DATE");
    assert(render_literal(number(IB_TIME, 1234567)) == "'00:00:01.234567'::TIME");
    assert(render_literal(number(IB_TIMESTAMP_NS, -1)) == "'1969-12-31 23:59:59.999999999'::TIMESTAMP_NS");
    assert(render_literal(number(IB_TIMESTAMP, INT64_MAX)) == "'infinity'::TIMESTAMP");
    assert(render_literal(number(IB_TIMESTAMPTZ, 20000)) == "'1970-01-01 00:00:00.02+00'::TIMESTAMP WITH TIME ZONE");
    assert(render_literal(number(IB_TIMESTAMPTZ_NS, 1)) == "'1970-01-01 00:00:00.000000001+00'::TIMESTAMPTZ_NS");
    ib_interval iv{-100, -2, 13};
    assert(render_literal(value(IB_INTERVAL, &iv)) == "'1 year 1 month -2 days -00:00:00.0001'::INTERVAL");
    assert(render_scalar(value(IB_INTERVAL, &iv)) == "1 year 1 month -2 days -00:00:00.0001");
    auto list = m.shape(IB_LIST, {{"", IB_INTEGER}});
    auto map = m.shape(IB_MAP, {{"", IB_VARCHAR}, {"", list}});
    auto object = m.shape(IB_STRUCT, {{"a'b", map}, {"value", IB_BOOL}});
    Value root{make_type(m, object)};
    assert(render_literal(root) == "NULL::STRUCT(\"a'b\" MAP(VARCHAR, INTEGER[]), \"value\" BOOLEAN)");
    Value entries{root.type.child(0)}, pair{entries.type.child()}, values{pair.type.child(1)};
    values.set_children({number(IB_INTEGER, -1), Value{make_type(m, IB_INTEGER)}});
    pair.set_children({text(IB_VARCHAR, "test"), values});
    entries.set_children({pair});
    root.set_children({entries, number(IB_BOOL, 1)});
    assert(render_literal(root) == "{'a''b': MAP {'test': [-1, NULL::INTEGER]}::MAP(VARCHAR, INTEGER[]), 'value': true}");
}

int main() {
    rendering();
    check(true);
    check(false);
}
