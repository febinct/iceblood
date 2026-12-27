// C++ package declarations and real adapter vectors, without a DuckDB runtime.
#include "aliases.hpp"
#include "constants.hpp"
#include "variant.hpp"
#include "vectors.hpp"
#include <cassert>

using namespace ibcpp;

template<class F> static void rejects(F run) {
    try { run(); } catch (const std::runtime_error &) { return; }
    throw std::runtime_error("invalid C++ type or value was accepted");
}

template<class T> static void put(std::string &s, T x) {
    s.append(reinterpret_cast<const char *>(&x), sizeof(x));
}

static std::string round_trip(Module &m, const LogicalType &type, const std::string &packed, bool literal = false) {
    uint8_t valid[] = {1, 0}, written[] = {0, 1};
    ib_string input[] = {{packed.data(), packed.size()}, {}}, output[2]{};
    auto tag = read_type(m, &type);
    ib_vector src{tag, input, valid}, dst{tag, output, written};
    std::vector<LogicalType> declared{type};
    ib_call call{};
    call.count = 2;
    call.out = &dst;
    {
        Chunk chunk(m, &src, 1, 2, 0, literal, &declared);
        auto value = chunk_value(chunk.chunk(), 0, 0);
        assert(value.type == type);
        assert(same_literal(value, make_value(type, src)));
        chunk.copy(call, 2);
    }
    assert(written[0] && written[1] == literal && call.release);
    std::string result(output[0].data, output[0].size);
    if (literal) assert(result == std::string(output[1].data, output[1].size));
    call.release(call.owner);
    return result;
}

struct Header {
    void *vptr = nullptr;
    uint8_t kind, id, physical, immortal = 1;
    uint32_t refs = 0;
    std::string alias;
    void *extension = nullptr;
    Header(uint8_t kind, uint8_t id, uint8_t physical) : kind(kind), id(id), physical(physical) {}
};
static_assert(sizeof(Header) == 56);

static void arrays(Module &m) {
    struct Fixed {
        Header header{9, array_id, 29};
        LogicalType child;
        uint32_t width = 2;
    } fixed;
    fixed.child = make_type(m, IB_INTEGER);
    LogicalType type(reinterpret_cast<TypeInfo *>(&fixed));
    assert(has_alias(type));
    auto tag = m.shape(IB_LIST, {{"", IB_INTEGER}});
    assert(read_type(m, &type) == tag);
    std::string packed;
    put<uint32_t>(packed, 2);
    put<uint8_t>(packed, 1);
    put<int64_t>(packed, -15);
    put<uint8_t>(packed, 0);
    assert(round_trip(m, type, packed) == packed);
    assert(round_trip(m, type, packed, true) == packed);
    uint8_t valid = 1;
    ib_string s{packed.data(), packed.size()};
    auto v = make_value(type, {tag, &s, &valid});
    assert(v.children().size() == 2 && v.children()[1].is_null);
    assert(render_literal(v) == "[-15, NULL::INTEGER]::INTEGER[2]");
    fixed.width = 1;
    rejects([&] { make_value(type, {tag, &s, &valid}); });
    fixed.width = 0;
    rejects([&] { read_type(m, &type); });
    fixed.width = 2;
    fixed.child = make_type(m, IB_ANY);
    assert(has_any(type));
    auto resolved = bind_any(type, make_type(m, tag));
    assert(resolved.array_size() == 2 && resolved.child().id() == 13 && !has_any(resolved));
    assert(round_trip(m, resolved, packed) == packed);
}

static void enums(Module &m) {
    struct Dictionary {
        Header header{6, enum_id, 2};
        LogicalType type;
        std::shared_ptr<void> buffer;
        uint8_t kind = 1;
        uint64_t count = 2;
    } dictionary;
    static_assert(offsetof(Dictionary, count) == 88);
    uint8_t valid[]{1, 1};
    ib_string labels[] = {{"Cold", 4}, {"room temperature", 16}};
    ib_vector src{IB_VARCHAR, labels, valid};
    Chunk values(m, &src, 1, 2);
    auto lanes = flat_column(values.vector());
    assert(lanes.data == values.data() && !lanes.validity && lanes.count == 2 && lanes.width == 16);
    assert(lanes.children.empty());
    dictionary.type = at<LogicalType>(values.vector());
    dictionary.buffer = at<std::shared_ptr<void>>(values.vector(), 8);
    LogicalType type(reinterpret_cast<TypeInfo *>(&dictionary));
    assert(read_type(m, &type) == IB_VARCHAR && type.enum_size() == 2);
    assert(make_value(type, src, 1).data.lo == 1);
    assert(round_trip(m, type, "room temperature") == "room temperature");
    rejects([&] { round_trip(m, type, "cold"); });
    rejects([&] { type.enum_label(2); });
    dictionary.count = 256;
    rejects([&] { read_type(m, &type); });
}

static void variants(Module &m) {
    auto type = variant_type();
    assert(read_type(m, &type) == IB_JSON);
    std::string json = R"({"z":4,"a":[true,false,null,-17,3.5,{"k":"u\u0000v"}],"z":18446744073709551615})";
    auto expected = R"({"a":[true,false,null,-17,3.5,{"k":"u\u0000v"}],"z":18446744073709551615})";
    assert(round_trip(m, type, json, true) == expected);
    assert(round_trip(m, type, "[{},[]]") == "[{},[]]");
    assert(decode_variant(type, "null").is_null);
    auto v = decode_variant(type, "[1]");
    auto fields = v.children();
    assert(fields[0].children().empty() && fields[1].children().size() == 1);
    assert(fields[2].children().at(0).children().at(0).data.lo == 30);
    assert(fields[2].children().at(1).children().at(0).data.lo == 11);
    assert(fields[3].bytes() == std::string("\1\0\1\0\0\0\0\0\0\0", 10));
    fields[3].set_bytes("\x80");
    v.set_children(fields);
    rejects([&] { encode_variant(v); });
    rejects([&] { decode_variant(type, "{"); });
    rejects([&] { decode_variant(type, "1e1000"); });
    rejects([&] { decode_variant(type, std::string(66, '[') + std::string(66, ']')); });
}

static void buffers(Module &m) {
    struct Record {
        Header header{5, 100, 24};
        std::vector<std::pair<std::string, LogicalType>> fields;
    } entry;
    entry.fields = {{"ptr", pointer_type()}, {"size", make_type(m, IB_UBIGINT)}};
    struct List {
        Header header{4, 101, 23};
        LogicalType child;
    } list;
    list.child = LogicalType(reinterpret_cast<TypeInfo *>(&entry));
    LogicalType type(reinterpret_cast<TypeInfo *>(&list));
    rejects([&] { read_type(m, &type); });
    // POINTER has a descriptor slot for package-owned calls, never a
    // SQL value. Only the complete list of byte spans accepts input.
    auto &ptr = entry.fields[0].second;
    assert(table_parameter_type(m, ptr) == IB_BLOB && sql_alias(ptr) == "POINTER");
    rejects([&] { read_type(m, &ptr); });
    auto tag = table_parameter_type(m, type);
    assert(tag == m.shape(IB_LIST, {{"", IB_BLOB}}));
    std::string packed;
    put<uint32_t>(packed, 2);
    for (auto bytes : {std::string("a\0b", 3), std::string("a longer owned buffer")}) {
        put<uint8_t>(packed, 1);
        put<uint32_t>(packed, bytes.size());
        packed += bytes;
    }
    uint8_t valid = 1;
    ib_string s{packed.data(), packed.size()};
    std::deque<std::string> owned;
    rejects([&] { make_table_value(ptr, {IB_BLOB, &s, &valid}, owned); });
    uint64_t number = 42;
    rejects([&] { make_table_value(ptr, {IB_UBIGINT, &number, &valid}, owned); });
    auto value = make_table_value(type, {tag, &s, &valid}, owned);
    assert(value.type == type && value.children().size() == 2);
    auto &first = value.children().front().children();
    auto &last = value.children().back().children();
    packed[4] = 0;
    rejects([&] { make_table_value(type, {tag, &s, &valid}, owned); });
    packed[4] = 1;
    --s.size;
    rejects([&] { make_table_value(type, {tag, &s, &valid}, owned); });
    packed.clear();
    assert(first[0].type.id() == 51 && first[1].data.lo == 3);
    assert(!std::memcmp(reinterpret_cast<const char *>(first[0].data.lo), "a\0b", 3));
    assert(std::string(reinterpret_cast<const char *>(last[0].data.lo), last[1].data.lo) == "a longer owned buffer");
    entry.fields[1].first = "offset";
    rejects([&] { table_parameter_type(m, type); });
}

static void structures(Module &m) {
    auto nested = m.shape(IB_STRUCT, {{"id", IB_INTEGER}, {"items", m.shape(IB_LIST, {{"", IB_ANY}})}});
    auto concrete = m.shape(IB_STRUCT, {{"ID", IB_INTEGER}, {"items", m.shape(IB_LIST, {{"", IB_VARCHAR}})}});
    auto pattern = make_type(m, nested);
    assert(has_any(pattern));
    auto bound = bind_any(pattern, make_type(m, concrete));
    assert(!has_any(bound) && bound.child(1).child().id() == 25);
    auto wrong = m.shape(IB_STRUCT, {{"id", IB_BOOL}, {"items", m.shape(IB_LIST, {{"", IB_VARCHAR}})}});
    rejects([&] { bind_any(pattern, make_type(m, wrong)); });
    rejects([&] { bind_any(pattern, make_type(m, IB_INTEGER)); });

    struct Record {
        Header header{5, tuple_id, 24};
        std::vector<std::pair<std::string, LogicalType>> fields;
    } record;
    record.fields = {{"", make_type(m, IB_UTINYINT)}, {"", make_type(m, IB_INTEGER)}};
    LogicalType type(reinterpret_cast<TypeInfo *>(&record));
    std::string packed;
    put<uint8_t>(packed, 1);
    put<uint64_t>(packed, 0);
    put<uint8_t>(packed, 1);
    put<uint64_t>(packed, 12);
    assert(round_trip(m, type, packed) == packed);
    record.header.id = union_id;
    record.fields[1].first = "n";
    auto choice = read_type(m, &type);
    assert(choice == m.shape(IB_UNION, {{"", IB_UTINYINT}, {"n", IB_INTEGER}}));
    assert(make_type(m, choice) == type && !has_alias(type));
    assert(round_trip(m, type, packed) == packed);
    packed[1] = 2;
    rejects([&] { round_trip(m, type, packed); });
    packed[1] = 0;
    uint8_t valid = 1;
    ib_string s{packed.data(), packed.size()};
    auto number = make_value(m, {choice, &s, &valid});
    assert(render_literal(number) == "union_value(n := 12)::UNION(n INTEGER)");
    assert(render_scalar(number) == "12");
    ib_vector args[] = {{}, {choice, &s, &valid}};
    Value missing{sqlnull_type()};
    std::vector<const Value *> defaults{&missing, nullptr};
    Chunk union_arg(m, args, 2, 3, 0, 2, nullptr, &defaults);
    rejects([&] { union_arg.expand_last_struct(); });
    args[1].type = m.shape(IB_STRUCT, {{"tag", IB_UTINYINT}, {"n", IB_INTEGER}});
    Chunk keywords(m, args, 2, 3, 0, 2, nullptr, &defaults);
    keywords.expand_last_struct();
    assert(chunk_value(keywords.chunk(), 0, 2).is_null);
    assert(chunk_value(keywords.chunk(), 1, 2).data.lo == 0);
    assert(chunk_value(keywords.chunk(), 2, 2).data.lo == 12);

    auto two = m.shape(IB_UNION, {{"", IB_UTINYINT}, {"n", IB_INTEGER}, {"tag", IB_VARCHAR}});
    auto resolved = make_type(m, two);
    std::string text;
    put<uint8_t>(text, 1);
    put<uint64_t>(text, 1);
    put<uint8_t>(text, 0);
    put<uint8_t>(text, 1);
    put<uint32_t>(text, 3);
    text += "tea";
    assert(round_trip(m, resolved, text, true) == text);
    text[1] = 0;
    rejects([&] { round_trip(m, resolved, text); });
    text.resize(11);
    text[10] = 0;
    assert(round_trip(m, resolved, text) == text);
    rejects([&] { m.shape(IB_UNION, {{"", IB_UTINYINT}}); });
    rejects([&] { m.shape(IB_UNION, {{"tag", IB_UTINYINT}, {"n", IB_INTEGER}}); });
}

static void templates(Module &m) {
    struct Pattern {
        Header header{12, template_id, 255};
        std::string name;
    } key, value;
    key.name = "K";
    value.name = "V";
    LogicalType k(reinterpret_cast<TypeInfo *>(&key)), v(reinterpret_cast<TypeInfo *>(&value));
    assert(!(k == v) && has_template(k) && parameter_type(m, k, false) == IB_ANY);
    auto map = make_type(m, m.shape(IB_MAP, {{"", IB_INTEGER}, {"", IB_VARCHAR}}));
    auto pattern = make_type(m, m.shape(IB_MAP, {{"", IB_INTEGER}, {"", IB_VARCHAR}}));
    auto &entry = at<std::vector<std::pair<std::string, LogicalType>>>(pattern.child().info, 56);
    entry.at(0).second = k;
    entry.at(1).second = v;
    assert(parameter_type(m, pattern, false) == IB_ANY_MAP);
    auto args = bind_any(pattern, map);
    assert(args == map);
    TemplateTypes types;
    bind_templates(types, pattern, args);
    bind_templates(types, k, make_type(m, IB_INTEGER));
    rejects([&] { bind_templates(types, k, make_type(m, IB_BIGINT)); });
    auto result = make_type(m, m.shape(IB_LIST, {{"", IB_INTEGER}}));
    at<LogicalType>(result.info, 56) = v;
    assert(apply_templates(types, result).child().id() == 25);
    assert(apply_templates(types, pattern) == map);
    rejects([&] { apply_templates({}, result); });
    rejects([&] { read_type(m, &result); });
    key.name.clear();
    rejects([&] { parameter_type(m, k, false); });
}

static void core_types(Module &m) {
    auto bit = make_type(m, IB_BIT), big = make_type(m, IB_BIGNUM);
    assert(bit.id() == bit_id && big.id() == bignum_id);
    uint8_t valid[] = {1, 0};
    ib_string digits{"00101", 5};
    assert(make_value(bit, {IB_BIT, &digits, valid}).bytes() == std::string("\x03\xe5", 2));
    assert(render_literal(make_value(bit, {IB_BIT, &digits, valid})) == "'00101'::BIT");
    rejects([&] { bit_text("\x03\x05", 2); });
    for (std::string value : {"0", "00000001", "100000001", "10000001111010101011101011011"})
        assert(round_trip(m, bit, value) == value);
    rejects([&] { round_trip(m, bit, "013"); });
    std::string negative("\x7f\xff\xfd\xfe\xff", 5);
    assert(round_trip(m, big, negative) == negative);
    rejects([&] { round_trip(m, big, std::string("\x7f\xff\xfe\xff", 4)); });
    auto nested = make_type(m, m.shape(IB_STRUCT, {{"b", IB_BIT}, {"t", IB_TIME_TZ}, {"n", IB_BIGNUM}}));
    std::string packed;
    put<uint8_t>(packed, 1);
    put<uint32_t>(packed, 5);
    packed += "00101";
    put<uint8_t>(packed, 1);
    auto noon = (43200000000LL - 3600000000LL + 100000000000LL) * 131072 + 53999;
    put<int64_t>(packed, noon);
    put<uint8_t>(packed, 1);
    put<uint32_t>(packed, negative.size());
    packed += negative;
    assert(round_trip(m, nested, packed) == packed);
    for (uint64_t tag : {IB_TIME_TZ, IB_TIME_NS}) {
        int64_t values[]{tag == IB_TIME_TZ ? noon : 43200000000001LL, 0};
        int64_t out[2]{};
        uint8_t written[2]{};
        ib_vector source{tag, values, valid}, target{tag, out, written};
        Chunk input(m, &source, 1, 2);
        if (tag == IB_TIME_TZ)
            assert(chunk_value(input.chunk(), 0, 0).data.lo == ((43200000000ULL << 24) | 53999));
        assert(render_scalar(chunk_value(input.chunk(), 0, 0)) ==
               (tag == IB_TIME_TZ ? "12:00:00+01" : "12:00:00.000000001"));
        ib_call call{};
        call.count = 2;
        call.out = &target;
        input.copy(call, 2);
        assert(written[0] && !written[1] && out[0] == values[0]);
        values[0] = -1;
        rejects([&] { make_value(m, source); });
    }
}

int main() {
    Module m;
    auto null_type = sqlnull_type();
    assert(read_type(m, &null_type) == IB_INTEGER);
    uint8_t valid[] = {0, 1};
    int64_t data[] = {0, 42};
    ib_vector input{IB_INTEGER, data, valid};
    assert(make_value(null_type, input).is_null);
    rejects([&] { make_value(null_type, input, 1); });
    assert(bind_any(make_type(m, IB_ANY), null_type) == null_type);
    auto pointer = pointer_type();
    rejects([&] { bind_any(make_type(m, IB_ANY), pointer); });
    Chunk state(m, static_cast<void *>(&m), 1);
    ib_vector output{IB_UBIGINT, data, valid};
    ib_call call{};
    call.count = 1;
    call.out = &output;
    rejects([&] { state.copy(call, 1); });
    assert(!valid[0]);
    templates(m);
    core_types(m);
    arrays(m);
    enums(m);
    variants(m);
    structures(m);
    buffers(m);
}
