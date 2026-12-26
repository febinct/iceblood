#include "vectors.hpp"
#include "types.hpp"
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

int main() {
    Module m;
    round_trip(m, IB_DOUBLE, -5.5);
    round_trip(m, IB_FLOAT, 2.125);
    round_trip(m, IB_TINYINT, int64_t(-2));
    round_trip(m, IB_UINTEGER, uint64_t(UINT32_MAX));
    round_trip(m, IB_DATE, int64_t(-400));
    round_trip(m, IB_INTERVAL, ib_interval{-1, -2, -3});
    for (unsigned width : {4, 8, 18, 31})
        round_trip(m, IB_DECIMAL(width, 2), ib_wide{uint64_t(-31), UINT64_MAX});
    round_trip(m, IB_UHUGEINT, ib_wide{5, UINT64_MAX});
    round_trip(m, IB_UUID, ib_string{"0123456789abcdef", 16});
    round_trip(m, IB_BLOB, ib_string{"a\0bc", 4});
    round_trip(m, IB_VARCHAR, ib_string{"abcdefghijkl", 12});
    round_trip(m, IB_VARCHAR, ib_string{"abcdefghijklm", 13});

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
