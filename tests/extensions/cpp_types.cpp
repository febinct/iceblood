// Link against the C++ adapter objects. No extension runtime is needed.
#include "types.hpp"
#include <cassert>
#include <cstring>
using namespace ibcpp;

template<class F> static void rejects(F fn) {
    try {
        fn();
    } catch (const std::runtime_error &) {
        return;
    }
    throw std::runtime_error("expected a C++ type or value error");
}

template<class T> static void append(std::string &bytes, T val) {
    bytes.append(reinterpret_cast<const char *>(&val), sizeof(val));
}

int main() {
    Module m;
    for (uint64_t k = IB_BOOL; k <= IB_INTERVAL; ++k) {
        auto t = make_type(m, k);
        auto copy = copy_type(&t);
        t = LogicalType();
        assert(read_type(m, &copy) == k);
    }
    for (unsigned width = 1; width <= 38; ++width) {
        auto k = IB_DECIMAL(width, width - 1);
        auto t = make_type(m, k);
        assert(t.id() == 21);
        assert(t.physical() == (width <= 4 ? 5 : width <= 9 ? 7 : width <= 18 ? 9 : 204));
        assert(read_type(m, &t) == k);
    }
    auto ptr = pointer_type();
    assert(ptr.id() == 51 && ptr.physical() == 8);
    rejects([&] { read_type(m, &ptr); });
    rejects([&] { make_type(m, 0x10304); }); // decimal(3,4)
    auto decimal = make_type(m, IB_DECIMAL(7, 2));
    at<uint8_t>(decimal.info, 57) = 8;
    rejects([&] { read_type(m, &decimal); });

    uint8_t valid[] = {1, 0};
    ib_wide wide[] = {{0, 0}, {uint64_t(-2), UINT64_MAX}};
    uint8_t both[] = {1, 1};
    auto d = make_value(m, {IB_DECIMAL(3,1), wide, both}, 1);
    assert(at<int16_t>(&d.data) == -2);
    double f[] = {0.0, 2.5};
    auto x = make_value(m, {IB_FLOAT, f, both}, 1);
    assert(at<float>(&x.data) == 2.5f);
    ib_interval iv{-2, -3, 7};
    auto interval = make_value(m, {IB_INTERVAL, &iv, valid});
    assert(interval.data.lo == 0xfffffffd00000007ULL && interval.data.hi == uint64_t(-2));
    ib_string id{"0123456789abcdef",16};
    auto uuid = make_value(m, {IB_UUID, &id, valid});
    assert(uuid.data.lo == 0x3839616263646566ULL && uuid.data.hi == 0xb031323334353637ULL);
    char buffer[] = "A\0B";
    ib_string blob{buffer,3};
    auto b = make_value(m, {IB_BLOB, &blob, valid});
    auto owned = copy_value(&b);
    b = Value{};
    buffer[0] = 'Z';
    assert(owned.bytes() == std::string("A\0B", 3));
    assert(at<uint8_t>(owned.info.get(), 8) == 1);
    assert(at<std::string>(owned.info.get(), 16) == owned.bytes());

    auto list = m.shape(IB_LIST, {{"", IB_INTERVAL}});
    auto object = m.shape(IB_STRUCT, {{"times", list}, {"n", IB_UHUGEINT}});
    auto map = m.shape(IB_MAP, {{"", IB_VARCHAR}, {"", object}});
    auto schema = make_type(m, map);
    assert(schema.id() == 102 && schema.physical() == 23 && schema.child_count() == 1);
    auto entry = schema.child();
    assert(entry.id() == 100 && entry.child_count() == 2);
    assert(entry.child(0).id() == 25 && entry.child(1).child(0).child().id() == 27);
    Module output;
    // The synthetic map entry is absent from the native shape. Its metadata
    // must not disappear during translation, even when the children fit.
    at<std::string>(entry.info, 16) = "custom_pair";
    rejects([&] { read_type(output, &schema); });
    at<std::string>(entry.info, 16).clear();
    at<void *>(entry.info, 48) = &output;
    rejects([&] { read_type(output, &schema); });
    at<void *>(entry.info, 48) = nullptr;
    auto key = entry.child(0);
    at<std::string>(key.info, 16) = "JSON";
    try {
        read_type(output, &schema);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::string(e.what()).find("JSON") != std::string::npos);
    }
    at<std::string>(key.info, 16).clear();
    assert(output.shapes.empty());
    auto k = read_type(output, &schema);
    const auto &mapping = output.shapes.at(k - IB_NESTED(0));
    assert(mapping.kind == IB_MAP && mapping.fields[0].type == IB_VARCHAR);
    const auto &fields = output.shapes.at(mapping.fields[1].type - IB_NESTED(0));
    assert(fields.kind == IB_STRUCT && std::strcmp(fields.fields[0].name, "times") == 0);
    assert(fields.fields[1].type == IB_UHUGEINT);

    std::string raw;
    append<uint32_t>(raw, 1); // one entry
    append<uint8_t>(raw, 1);
    append<uint32_t>(raw, 2);
    raw += "hi";
    append<uint8_t>(raw, 1); // struct
    append<uint8_t>(raw, 1); // list
    append<uint32_t>(raw, 2);
    append<uint8_t>(raw, 0);
    append<uint8_t>(raw, 1);
    append<uint64_t>(raw, -2);
    append<uint64_t>(raw, (uint64_t(7) << 32) - 4);
    append<uint8_t>(raw, 1);
    append<uint64_t>(raw, 43);
    append<uint64_t>(raw, 1);
    ib_string data{raw.data(), raw.size()};
    ib_vector arg{map, &data, valid};
    auto null = make_value(m, arg, 1);
    assert(null.is_null && null.type.id() == 102);
    auto v = make_value(m, arg);
    assert(at<uint8_t>(v.info.get(), 8) == 2 && v.children().size() == 1);
    const auto &pair = v.children().at(0).children();
    assert(pair.at(0).bytes() == "hi");
    auto &values = pair.at(1).children();
    auto &times = values.at(0).children();
    assert(times.size() == 2 && times.at(0).is_null);
    assert(times.at(1).data.lo == interval.data.lo && times.at(1).data.hi == interval.data.hi);
    assert(values.at(1).data.lo == 43 && values.at(1).data.hi == 0x8000000000000001ULL);
    --data.size;
    rejects([&] { make_value(m, arg); });
    raw.assign("\1\0\0\0\0\0", 6);
    data = {raw.data(), raw.size()};
    rejects([&] { make_value(m, arg); }); // NULL map key
    raw.assign("\0\0\0\0x", 5);
    data = {raw.data(), raw.size()};
    rejects([&] { make_value(m, arg); }); // trailing byte
    raw.assign(4, '\xff');
    data = {raw.data(), raw.size()};
    rejects([&] { make_value(m, arg); }); // oversized count
}
