#include "vectors.hpp"
#include "types.hpp"
#include "context.hpp"
#include <cassert>

using namespace ibcpp;

template<class T> static void put(std::string &s, T v) {
    s.append(reinterpret_cast<const char *>(&v), sizeof(v));
}

template<class T> static void round_trip(Module &m, uint64_t tag, T x) {
    uint8_t valid[] = {1, 0};
    uint8_t written[] = {0, 1};
    T input[] = {x, {}}, output[2]{};
    ib_vector src{tag, input, valid}, dst{tag, output, written};
    ib_call call{};
    call.count = 2;
    call.out = &dst;
    {
        Chunk chunk(m, &src, 1, 2);
        chunk.copy(call, 2);
    }
    assert(written[0] == 1 && written[1] == 0);
    if constexpr (std::is_same_v<T, ib_string>) {
        assert(call.release && output[0].size == x.size);
        assert(!std::memcmp(output[0].data, x.data, x.size));
        call.release(call.owner);
    } else {
        assert(!std::memcmp(output, &x, sizeof(x)));
    }
}

static void boolean_cast(Module &m) {
    // A package can implicitly construct an INTEGER when passing a bool
    // to SetValue. Test the full source width and ignore bytes outside it.
    Chunk flags(m, std::vector<uint64_t>{IB_BOOL}, 3);
    auto *bits = at<void *>(flags.vector(), 8);
    auto set = at<void (*)(void *, const LogicalType &, uint64_t, const Value &)>(at<void *>(bits), 15 * 8);
    auto boolean = make_type(m, IB_BOOL);
    Value number{make_type(m, IB_INTEGER)};
    set(bits, boolean, 0, number);
    assert(chunk_value(flags.chunk(), 0, 0).is_null);
    number.is_null = false;
    number.data.lo = UINT64_C(1) << 32;
    set(bits, boolean, 0, number);
    number.data.lo = 256;
    set(bits, boolean, 1, number);
    number.data.lo = UINT64_MAX;
    set(bits, boolean, 2, number);
    auto zero = chunk_value(flags.chunk(), 0, 0);
    assert(!zero.is_null && zero.data.lo == 0);
    assert(chunk_value(flags.chunk(), 0, 1).data.lo == 1);
    assert(chunk_value(flags.chunk(), 0, 2).data.lo == 1);
    number.type.set_alias("status");
    try {
        set(bits, boolean, 0, number);
        assert(false);
    } catch (const std::runtime_error &) {}
    assert(chunk_value(flags.chunk(), 0, 0).data.lo == 0);
}

static void integer_set(Module &m) {
    Chunk output(m, std::vector<uint64_t>{IB_BIGINT, IB_UINTEGER}, 2);
    auto integer = make_type(m, IB_INTEGER);
    auto *count = output.vector(0);
    auto *key = output.vector(1);
    set_vector_value(count, 0, Value{integer});
    assert(vector_value(count, 0).is_null);
    set_vector_value(count, 0, Value{integer, false, {UINT64_C(0xabc0000000000007), 0}});
    set_vector_value(count, 1, Value{integer, false, {UINT32_MAX, 0}});
    assert(!vector_value(count, 0).is_null && vector_value(count, 0).data.lo == 7);
    assert(vector_value(count, 1).data.lo == UINT64_MAX);
    auto big = make_type(m, IB_BIGINT);
    set_vector_value(key, 0, Value{big, false, {UINT32_MAX, 0}});
    auto reject = [](void *vector, const Value &input, const char *reason) {
        try {
            set_vector_value(vector, 0, input);
            assert(false);
        } catch (const std::runtime_error &e) {
            assert(std::strstr(e.what(), reason));
        }
    };
    reject(key, Value{integer, false, {UINT32_MAX, 0}}, "out of range");
    reject(key, Value{big, false, {UINT64_C(1) << 32, 0}}, "out of range");
    assert(vector_value(key, 0).data.lo == UINT32_MAX);
    reject(count, Value{make_type(m, IB_DATE), false, {42, 0}}, "needs a cast");
    integer.set_alias("status");
    reject(count, Value{integer, false, {42, 0}}, "needs a cast");
    assert(vector_value(count, 0).data.lo == 7);
    big.set_alias("quantity");
    std::vector<LogicalType> declared{big};
    Chunk alias(m, std::vector<uint64_t>{IB_BIGINT}, 1, &declared);
    reject(alias.vector(), Value{make_type(m, IB_INTEGER), false, {42, 0}}, "needs a cast");
}

int main() {
    Module m;
    boolean_cast(m);
    integer_set(m);
    round_trip(m, IB_DOUBLE, -5.5);
    round_trip(m, IB_FLOAT, 2.125);
    round_trip(m, IB_TINYINT, int64_t(-2));
    round_trip(m, IB_UINTEGER, uint64_t(UINT32_MAX));
    round_trip(m, IB_DATE, int64_t(-400));
    round_trip(m, IB_INTERVAL, ib_interval{-1, -2, -3});
    for (auto tag : {IB_TIMESTAMP_S, IB_TIMESTAMP_MS}) {
        int64_t micros = -23000000;
        uint8_t valid = 1;
        ib_vector src{uint64_t(tag), &micros, &valid};
        auto v = make_value(m, src);
        assert(int64_t(v.data.lo) == (tag == IB_TIMESTAMP_S ? -23 : -23000));
        round_trip(m, tag, micros);
        round_trip(m, tag, INT64_MAX);
        std::string packed;
        put<uint32_t>(packed, 1);
        put<uint8_t>(packed, 1);
        put(packed, micros);
        round_trip(m, m.shape(IB_LIST, {{"", uint64_t(tag)}}), ib_string{packed.data(), packed.size()});
        v.data.lo = INT64_MAX - 1;
        std::vector<uint64_t> tags{uint64_t(tag)};
        Chunk overflow(std::vector<Value>{v}, &tags);
        ib_call call{};
        call.count = 1;
        call.out = &src;
        try {
            overflow.copy(call, 1);
            assert(false);
        } catch (const std::runtime_error &) {}
    }
    {
        uint8_t valid[] = {1, 1};
        int64_t values[] = {11, 99};
        std::vector<ib_vector> args(65, ib_vector{IB_BIGINT, values, valid});
        std::vector<uint8_t> tail{IB_LITERAL};
        Chunk many(m, args.data(), args.size(), 2, 0, 0, nullptr, nullptr, &tail);
        assert(chunk_value(many.chunk(), 63, 1).data.lo == 99);
        assert(chunk_value(many.chunk(), 64, 1).data.lo == 11);
    }
    for (unsigned width : {4, 8, 18, 31})
        round_trip(m, IB_DECIMAL(width, 2), ib_wide{uint64_t(-31), UINT64_MAX});
    round_trip(m, IB_UHUGEINT, ib_wide{5, UINT64_MAX});
    round_trip(m, IB_UUID, ib_string{"0123456789abcdef", 16});
    round_trip(m, IB_BLOB, ib_string{"a\0bc", 4});
    round_trip(m, IB_VARCHAR, ib_string{"abcdefghijkl", 12});
    round_trip(m, IB_VARCHAR, ib_string{"abcdefghijklm", 13});
    round_trip(m, IB_JSON, ib_string{"{\"longer\":true}", 15});

    auto geo = m.shape(IB_GEOMETRY, {{"OGC:CRS84", IB_BLOB}});
    std::string point;
    put<uint8_t>(point, 1);
    put<uint32_t>(point, 1);
    put<double>(point, 1.25);
    put<double>(point, -2.5);
    round_trip(m, geo, ib_string{point.data(), point.size()});
    auto feature = m.shape(IB_STRUCT, {{"geometry", geo}, {"properties", IB_JSON}});
    std::string data;
    put<uint8_t>(data, 1);
    put<uint32_t>(data, point.size());
    data += point;
    put<uint8_t>(data, 1);
    put<uint32_t>(data, 2);
    data += "{}";
    round_trip(m, feature, ib_string{data.data(), data.size()});
    uint8_t valid = 1;
    ib_string packed{data.data(), data.size()};
    ib_vector input{feature, &packed, &valid};
    std::vector<LogicalType> declared{make_type(m, IB_ANY)};
    Chunk dynamic(m, &input, 1, 1, 0, 1, &declared);
    auto row = chunk_value(dynamic.chunk(), 0, 0);
    assert(row.children().at(0).type.crs() == "OGC:CRS84" && row.children().at(0).bytes() == point);
    assert(row.children().at(1).type.alias() == "JSON" && row.children().at(1).bytes() == "{}");
    auto shape = read_type(m, &row.type);
    assert(shape == feature);

    // A bind callback may reconstruct either the payload or the whole
    // nested value, but must retain the WKB and the CRS.
    Function fn;
    fn.args = {geo, feature};
    fn.desc.result = IB_BIGINT;
    uint64_t mask = 3;
    ib_string wkb{point.data(), point.size()};
    ib_vector args[] = {{geo, &wkb, &valid}, input};
    ib_call bound{};
    bound.argc = 2;
    bound.args = args;
    bound.count = 1;
    bound.other = &mask;
    auto other = m.shape(IB_GEOMETRY, {{"EPSG:3857", IB_BLOB}});
    for (auto version : {"v2.0.0", "v2.0.1"}) {
        m.version = version;
        Expression expr(m, fn, bound);
        auto &literal = at<Value>(expr.children().at(0), 72);
        auto &nested = at<Value>(expr.children().at(1), 72);
        assert(literal.bytes() == point && literal.type.crs() == "OGC:CRS84");
        literal.set_bytes(point);
        nested = make_value(m, input);
        assert(expr.arguments_unchanged());
        literal.type = make_type(m, other);
        assert(!expr.arguments_unchanged());
        literal.type = make_type(m, geo);
        auto modified = nested.children();
        auto bytes = point;
        bytes.back() ^= 1;
        modified[0].set_bytes(bytes);
        nested.set_children(std::move(modified));
        assert(!expr.arguments_unchanged());
    }

    auto tags = m.shape(IB_LIST, {{"", IB_VARCHAR}});
    auto pair = m.shape(IB_STRUCT, {{"tags", tags}, {"n", IB_UHUGEINT}, {"iv", IB_INTERVAL}});
    auto map = m.shape(IB_MAP, {{"", IB_SMALLINT}, {"", pair}});
    std::string raw;
    put<uint32_t>(raw, 1);
    put<uint8_t>(raw, 1);
    put<uint64_t>(raw, -4);
    put<uint8_t>(raw, 1);
    put<uint8_t>(raw, 1);
    put<uint32_t>(raw, 2050);
    raw.append(2049, '\0');
    put<uint8_t>(raw, 1);
    put<uint32_t>(raw, 13);
    raw += "abcdefghijklm";
    put<uint8_t>(raw, 1);
    put<uint64_t>(raw, 57);
    put<uint64_t>(raw, 5);
    put<uint8_t>(raw, 1);
    put<uint64_t>(raw, -5);
    put<uint64_t>(raw, (uint64_t(2) << 32) - 4);
    round_trip(m, map, ib_string{raw.data(), raw.size()});

    // A table cursor may copy only a subset. The second column can be
    // constant and a later batch must not invalidate the first results.
    Chunk table(m, std::vector<uint64_t>{IB_BIGINT, IB_VARCHAR}, 0);
    auto col = at<void *>(table.vector(), 8);
    auto str = at<void *>(table.vector(1), 8);
    auto set_size = at<void (*)(void *, uint64_t)>(at<void *>(col), 7 * 8);
    auto set_type = at<void (*)(void *, uint8_t)>(at<void *>(str), 10 * 8);
    auto set = at<void (*)(void *, const LogicalType &, uint64_t, const Value &)>(at<void *>(str), 15 * 8);
    assert(!table.size());
    set_size(col, 65);
    assert(table.size() == 65);
    static_cast<uint64_t *>(table.data())[64] = 987;
    set_type(str, 2);
    Value v{make_type(m, IB_VARCHAR)};
    v.set_bytes("long text from value");
    set(str, v.type, 0, v);
    uint64_t numbers[2]{};
    ib_string words[2]{};
    uint8_t a[2]{}, b[2]{};
    ib_vector dst[] = {{IB_BIGINT, numbers, a}, {IB_VARCHAR, words, b}};
    ib_call call{};
    call.count = 2;
    call.out = dst;
    table.copy(call, 1, 0, 64);
    v.set_bytes("new");
    set(str, v.type, 0, v);
    table.copy(call, 1, 1, 0);
    assert(numbers[0] == 987 && !numbers[1] && a[0] && a[1] && b[0] && b[1]);
    assert(std::string(words[0].data, words[0].size) == "long text from value");
    assert(std::string(words[1].data, words[1].size) == "new");
    call.release(call.owner);

    v.set_bytes("owned text from value");
    Chunk constants(std::vector<Value>{v});
    v.set_bytes("overwritten");
    assert(constants.size() == 1);
    auto *constant = at<void *>(constants.vector(), 8);
    assert(at<uint8_t>(constant, 24) == 2);
    auto get = at<Value (*)(void *, const LogicalType &, uint64_t)>(at<void *>(constant), 14 * 8);
    assert(get(constant, v.type, 0).bytes() == "owned text from value");

    // Package SetValue calls can supply a plain string for a text alias.
    // A differently aliased value or a BLOB must still require a cast.
    auto yaml = make_type(m, IB_VARCHAR);
    yaml.set_alias("yaml");
    std::vector<LogicalType> targets{yaml, make_type(m, IB_JSON), make_type(m, geo)};
    Chunk typed(m, std::vector<uint64_t>{IB_VARCHAR, IB_JSON, geo}, 1, &targets);
    for (size_t j = 0; j < targets.size(); ++j) {
        auto *buffer = at<void *>(typed.vector(j), 8);
        auto write = [&](const Value &value) { set(buffer, targets[j], 0, value); };
        auto reject = [&](const Value &value) {
            bool failed = false;
            try { write(value); } catch (const std::runtime_error &) { failed = true; }
            assert(failed);
        };
        write(Value{targets[j]});
        Value plain{make_type(m, IB_VARCHAR)};
        plain.set_bytes(j == 2 ? "POINT (9 4)" : "{\"answer\":42}");
        Value binary{make_type(m, IB_BLOB)};
        binary.set_bytes(plain.bytes());
        reject(binary);
        auto different = plain;
        different.type.set_alias("md");
        reject(different);
        if (j == 2) {
            reject(plain); // No geometry service in this standalone process.
            assert(chunk_value(typed.chunk(), j, 0).is_null);
        } else {
            write(plain);
            auto value = chunk_value(typed.chunk(), j, 0);
            assert(value.type == targets[j] && value.bytes() == plain.bytes());
        }
    }

    std::shared_ptr<void> buffer, heap;
    const char *retained;
    std::string text = "caller owned string";
    {
        ib_string original{text.data(), text.size()};
        uint8_t valid = 1;
        ib_vector src{IB_VARCHAR, &original, &valid};
        Chunk input(m, &src, 1, 1);
        buffer = at<std::shared_ptr<void>>(input.vector(), 8);
        heap = at<std::shared_ptr<void>>(buffer.get(), 32);
        retained = at<const char *>(input.data(), 8);
    }
    std::fill(text.begin(), text.end(), 'x');
    assert(buffer && heap && std::string(retained, text.size()) == "caller owned string");
    buffer.reset();
    assert(std::string(retained, text.size()) == "caller owned string");

    struct Cache {
        LogicalType type;
        std::vector<std::unique_ptr<Cache>> children;
        std::shared_ptr<void> buffer;
        uint64_t capacity;
    };
    std::weak_ptr<void> held;
    {
        Chunk moved(m, std::vector<uint64_t>{IB_VARCHAR}, 0);
        auto &caches = at<std::vector<std::unique_ptr<Cache>>>(moved.chunk(), 40);
        auto &root = caches.emplace_back(std::make_unique<Cache>());
        auto &child = root->children.emplace_back(std::make_unique<Cache>());
        child->buffer = std::make_shared<int>(17);
        held = child->buffer;
    }
    assert(held.expired());

    // Same physical lane, different scale. Reject the cast instead of
    // writing 12.3 as 1.23. A typed NULL still propagates.
    auto tag = IB_DECIMAL(9, 2);
    Chunk decimals(m, std::vector<uint64_t>{tag}, 1);
    auto *number = at<void *>(decimals.vector(), 8);
    auto &type = at<LogicalType>(decimals.vector());
    Value wrong{make_type(m, IB_DECIMAL(9, 1))};
    set(number, type, 0, wrong);
    assert(get(number, type, 0).is_null);
    auto reset = at<void (*)(void *, uint64_t)>(at<void *>(number), 4 * 8);
    reset(number, 2048);
    assert(!get(number, type, 0).is_null);
    wrong.is_null = false;
    wrong.data.lo = 123;
    bool mismatch = false;
    try {
        set(number, type, 0, wrong);
    } catch (const std::runtime_error &) { mismatch = true; }
    assert(mismatch);
    type = wrong.type;
    ib_wide lane{};
    ib_vector result{tag, &lane, a};
    call = {};
    call.count = 1;
    call.out = &result;
    mismatch = false;
    try {
        decimals.copy(call, 1);
    } catch (const std::runtime_error &) { mismatch = true; }
    assert(mismatch);

    // Replacing the output vector with a different CRS is a type change,
    // even though both geometries use identical storage.
    Chunk coordinates(m, std::vector<uint64_t>{geo}, 1);
    at<LogicalType>(coordinates.vector()) = make_type(m, other);
    ib_string geom{};
    ib_vector coords{geo, &geom, a};
    call = {};
    call.count = 1;
    call.out = &coords;
    mismatch = false;
    try {
        coordinates.copy(call, 1);
    } catch (const std::runtime_error &) { mismatch = true; }
    assert(mismatch);

    Chunk invalid(m, std::vector<uint64_t>{tags}, 1);
    at<uint64_t>(invalid.data()) = UINT64_MAX;
    call = {};
    call.count = 1;
    call.out = &dst[1];
    call.out->type = tags;
    bool failed = false;
    try {
        invalid.copy(call, 1);
    } catch (const std::runtime_error &) {
        failed = true;
    }
    if (call.release) call.release(call.owner);
    assert(failed);
}
