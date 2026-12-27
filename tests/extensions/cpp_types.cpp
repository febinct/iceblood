// Link against the C++ adapter objects. No extension runtime is needed.
#include "types.hpp"
#include "vectors.hpp"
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

// Declaration-only logical types retain their native class and storage id
// but leave their parameters to the binder.
struct Header {
    void *vptr = nullptr;
    uint8_t kind, id, physical, immortal = 1;
    uint32_t refs = 0;
    std::string alias;
    void *extension = nullptr;
    Header(uint8_t kind, uint8_t id, uint8_t physical) : kind(kind), id(id), physical(physical) {}
    LogicalType type() { return LogicalType(reinterpret_cast<TypeInfo *>(this)); }
};
static_assert(sizeof(Header) == 56);

static void wildcards(Module &m) {
    Header list{0, 101, 23}, map{0, 102, 23}, record{0, 100, 24}, literal{0, 37, 255};
    Header choice{0, union_id, 24}, tuple{0, tuple_id, 24};
    auto number = make_type(m, m.shape(IB_UNION, {{"", IB_UTINYINT}, {"n", IB_INTEGER}}));
    assert(parameter_type(m, choice.type(), false) == IB_ANY_UNION);
    assert(bind_any(choice.type(), number) == number);
    assert(has_any(tuple.type()));
    rejects([&] { bind_any(choice.type(), make_type(m, IB_INTEGER)); });
    auto decimal = unbound_decimal_type();
    assert(parameter_type(m, decimal, false) == IB_ANY_DECIMAL);
    for (auto type : {IB_DECIMAL(3, 2), IB_DECIMAL(38, 13)}) {
        auto actual = make_type(m, type);
        assert(bind_any(decimal, actual) == actual);
    }
    rejects([&] { bind_any(decimal, make_type(m, IB_DOUBLE)); });
    rejects([&] { read_type(m, &decimal); });
    auto fields = make_type(m, m.shape(IB_STRUCT, {{"a", IB_BIGINT}}));
    auto pairs = make_type(m, m.shape(IB_MAP, {{"", IB_INTEGER}, {"", IB_VARCHAR}}));
    assert(parameter_type(m, record.type(), false) == IB_ANY_STRUCT);
    assert(parameter_type(m, map.type(), true) == IB_ANY_MAP);
    assert(parameter_type(m, list.type(), false) == IB_ANY_LIST);
    assert(has_any(record.type()) && has_any(map.type()));
    assert(bind_any(record.type(), fields) == fields);
    assert(bind_any(map.type(), pairs) == pairs);
    rejects([&] { bind_any(map.type(), fields); });
    rejects([&] { bind_any(list.type(), pairs); });
    rejects([&] { read_type(m, &record); }); // an unresolved result cannot be materialized
    uint64_t mask = 1;
    uint8_t valid[] = {0, 1};
    ib_string strings[] = {{}, {"//a", 3}};
    ib_vector arg{IB_VARCHAR, strings, valid};
    ib_call call{};
    call.argc = 1;
    call.args = &arg;
    call.count = 2;
    call.other = &mask;
    assert(parameter_type(m, literal.type(), false) == IB_STRING_LITERAL);
    assert(specialize_parameter(m, literal.type(), call, 0).id() == 25);
    mask = 0;
    rejects([&] { specialize_parameter(m, literal.type(), call, 0); });

    struct Array {
        Header header{9, array_id, 29};
        LogicalType child;
        uint32_t size = 0;
    } array;
    array.child = make_type(m, IB_ANY);
    auto pattern = array.header.type();
    auto tag = m.shape(IB_LIST, {{"", IB_INTEGER}});
    assert(parameter_type(m, pattern, false) == IB_ANY_LIST);
    std::string packed;
    append<uint32_t>(packed, 2);
    for (int64_t n : {1, 2}) {
        append<uint8_t>(packed, 1);
        append(packed, n);
    }
    strings[1] = {packed.data(), packed.size()};
    arg.type = tag;
    auto fixed = specialize_parameter(m, pattern, call, 0);
    assert(fixed.array_size() == 2 && fixed.child().id() == 13);
    auto value = make_value(fixed, arg, 1);
    assert(value.children()[1].data.lo == 2);
    array.child = make_type(m, IB_INTEGER);
    assert(parameter_type(m, pattern, false) == tag);
    assert(specialize_parameter(m, pattern, call, 0) == fixed);
    packed[0] = 1;
    rejects([&] { make_value(fixed, arg, 1); });
    packed[0] = 0;
    rejects([&] { specialize_parameter(m, pattern, call, 0); });
    valid[1] = 0;
    rejects([&] { specialize_parameter(m, pattern, call, 0); });
}

static void type_values(Module &m) {
    auto type = type_type();
    auto tag = read_type(m, &type);
    assert(tag == IB_VARCHAR);
    uint8_t valid = 1;
    ib_string s{"integer", 7};
    ib_vector input{tag, &s, &valid};
    auto integer = make_value(type, input);
    assert(integer.bytes() == std::string("d\0\r\xff\xff", 5));
    assert(type_name(integer.bytes()) == "INTEGER");
    rejects([&] { type_name(integer.bytes() + "junk"); });
    rejects([&] { type_name(integer.bytes().substr(0, 4)); });
    for (std::string name : {"DECIMAL(38,0)", "DECIMAL(19,5)[]", "JSON", "DOUBLE[][]",
                             "TIME WITH TIME ZONE", "TIME_NS", "BIGNUM", "BIT[]"}) {
        s = {name.data(), name.size()};
        std::vector<LogicalType> logical{type};
        Chunk chunk(m, &input, 1, 1, 0, 1, &logical);
        auto v = chunk_value(chunk.chunk(), 0, 0);
        assert(v.type == type && type_name(v.bytes()) == name);
        ib_string rendered{};
        uint8_t written = 0;
        ib_vector output{tag, &rendered, &written};
        ib_call call{};
        call.count = 1;
        call.out = &output;
        chunk.copy(call, 1);
        assert(written && std::string(rendered.data, rendered.size) == name);
        call.release(call.owner);
    }
}

int main() {
    Module m;
    wildcards(m);
    type_values(m);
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
    auto any = make_type(m, IB_ANY);
    assert(is_any(any) && !is_any(ptr));
    rejects([&] { read_type(m, &any); }); // no unresolved result or child type
    auto constrained = any;
    constrained.set_alias("constrained");
    rejects([&] { is_any(constrained); });
    assert(is_any(any));
    // Two foreign ANY_PARAMS types can have the same physical and logical
    // IDs but different targets or costs.
    struct Any {
        void *vptr = nullptr;
        uint8_t kind = 10, id = any_id, physical = 255, immortal = 1;
        uint32_t refs = 0;
        std::string alias;
        void *extension = nullptr;
        LogicalType target;
        uint64_t score = 5;
    };
    static_assert(offsetof(Any, target) == 56 && offsetof(Any, score) == 64);
    Any x1, x2;
    x1.target = x2.target = any;
    LogicalType first(reinterpret_cast<TypeInfo *>(&x1)), second(reinterpret_cast<TypeInfo *>(&x2));
    assert(first == second && is_any(first));
    x2.score = 7;
    assert(!(first == second));
    assert(is_any(second) && parameter_type(m, second, false) == IB_ANY_COST_BASE + 7);
    x2.score = UINT64_MAX;
    rejects([&] { is_any(second); });
    x2.score = 5;
    x2.target = make_type(m, IB_INTEGER);
    assert(!(first == second));
    assert(!is_any(second) && parameter_type(m, second, false) == IB_INTEGER);
    assert(bind_any(second, x2.target) == x2.target);
    rejects([&] { bind_any(second, make_type(m, IB_DOUBLE)); });
    rejects([&] { make_type(m, 0x10304); }); // decimal(3,4)
    auto decimal = make_type(m, IB_DECIMAL(7, 2));
    at<uint8_t>(decimal.info, 57) = 8;
    rejects([&] { read_type(m, &decimal); });

    uint8_t valid[] = {1, 0};
    rejects([&] { make_value(m, {IB_ANY, nullptr, valid}, 1); });
    auto shape = m.shape(IB_GEOMETRY, {{"", IB_BLOB}});
    auto wgs84 = m.shape(IB_GEOMETRY, {{"EPSG:4326", IB_BLOB}});
    auto projected = m.shape(IB_GEOMETRY, {{"EPSG:3857", IB_BLOB}});
    auto geog = m.shape(IB_GEOGRAPHY, {{"EPSG:4326", IB_BLOB}});
    assert(shape != wgs84 && projected != wgs84 && geog != wgs84);
    auto plain = make_type(m, shape);
    assert(plain.crs().empty() && plain.child_count() == 0 && read_type(m, &plain) == shape);
    auto geom = make_type(m, wgs84);
    assert(geom.id() == 60 && geom.physical() == 200 && geom.crs() == "EPSG:4326");
    assert(at<uint8_t>(geom.info, 8) == 13 && at<uint8_t>(geom.info, 56) == 2);
    assert(at<std::string>(geom.info, 64) == "EPSG:4326" && read_type(m, &geom) == wgs84);
    assert(!(geom == plain) && !(geom == make_type(m, projected)));
    auto check_crs = [&](const std::string &definition, uint8_t kind, const std::string &identifier) {
        auto id = m.shape(IB_GEOMETRY, {{definition, IB_BLOB}});
        auto type = make_type(m, id);
        assert(at<uint8_t>(type.info, 56) == kind && at<std::string>(type.info, 96) == identifier);
        assert(type.crs() == definition && read_type(m, &type) == id);
    };
    check_crs("local grid", 1, "");
    check_crs("OGC:CRS84", 2, "");
    check_crs(R"(GEOGCRS["WGS 84",DATUM["Earth",ID["EPSG",6326]],ID["EPSG",4326]])", 4, "EPSG:4326");
    check_crs(R"(BOUNDCRS[SOURCECRS[],TARGETCRS[],ABRIDGEDTRANSFORMATION["Shift ""A"""]])", 4, "Shift \"A\"");
    check_crs(R"({"type":"GeographicCRS","id":{"code":4326,"authority":"EPSG"},"name":"WGS 84"})", 3, "EPSG:4326");
    check_crs(R"({"type":"BoundCRS","transformation":{"name":"Gr\u00f6n"}})", 3, "Grön");
    check_crs(R"({"type":"GeographicCRS","id":{"authority":"EPSG"})", 1, "");
    check_crs(R"(GEOGCRS["broken")", 1, "");
    rejects([&] { make_type(m, geog); });
    rejects([&] { m.shape(IB_GEOMETRY, {{"", IB_VARCHAR}}); });
    rejects([&] { m.shape(IB_GEOMETRY, {{"", IB_BLOB}, {"", IB_BLOB}}); });
    rejects([&] { m.shape(IB_GEOMETRY, {{std::string("a\0b", 3), IB_BLOB}}); });
    rejects([&] { m.shape(IB_GEOMETRY, {{std::string(4096, 'x'), IB_BLOB}}); });
    auto json = make_type(m, IB_JSON);
    assert(json.alias() == "JSON" && json.id() == 25 && json.physical() == 200);
    assert(at<uint8_t>(json.info, 8) == 1 && read_type(m, &json) == IB_JSON);
    assert(!(json == make_type(m, IB_VARCHAR)));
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
    auto json_map = read_type(output, &schema);
    assert(output.shapes.at(json_map - IB_NESTED(0)).fields[0].type == IB_JSON);
    at<std::string>(key.info, 16).clear();
    auto k = read_type(output, &schema);
    assert(k != json_map);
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
