// Exercise both ends over a stream, including frames larger than the socket
// buffer and shutdown partway through a length or payload.
#include "wire.hpp"

#include <cassert>
#include <cstring>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace ibcpp::ipc;

namespace {

struct Pair {
    int fd[2];
    Pair() {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) throw std::runtime_error("socketpair failed");
    }
    ~Pair() { close(fd[0]); close(fd[1]); }
};

template<class F>
void rejects(F operation) {
    try { operation(); }
    catch (const std::runtime_error &) { return; }
    throw std::runtime_error("invalid worker data accepted");
}

void descriptor() {
    Pair p;
    {
        const ib_field member{"child", IB_BIGINT};
        const ib_field crs{"EPSG:4326", IB_BLOB}, unknown{"", IB_BLOB};
        const ib_nested_type types[]{{IB_STRUCT, 1, &member}, {IB_GEOMETRY, 1, &crs}, {IB_GEOGRAPHY, 1, &unknown}};
        const ib_field column{"items", IB_NESTED(0)};
        const uint64_t args[]{IB_BIGINT, IB_ANY};
        const char *names[]{nullptr, "label"};
        ib_table_with_options dynamic{{1, names, &p, 2}, 2};
        ib_table fixed{&column, &p};
        auto callback = [](ib_call *) -> int32_t { return 1; };
        ib_function f[] = {
            {"rows", IB_TABLE, 2, args, 0, IB_DYNAMIC_SCHEMA | IB_TYPED_OPTIONS, &dynamic.base, callback, 16,
             callback, callback, nullptr, nullptr, callback},
            {"items", IB_TABLE, 0, nullptr, 1, 0, &fixed, nullptr, 8,
             callback, callback, nullptr, nullptr, callback},
        };
        ib_extension_with_types ext{
            {IB_ABI_V1, sizeof(ext), "test", "1.0", 2, f, &p, nullptr}, 3, types};
        send_load(p.fd[0], {}, &ext.base);
        Reply reply;
        reply.handle = 42;
        reply.schema = {1, &column, 3, types};
        send_reply(p.fd[0], reply);
    }
    Storage load;
    ib_extension_with_types ext{};
    std::string error;
    std::vector<uint64_t> callbacks;
    receive_load(p.fd[1], error, ext, callbacks, load);
    assert(error.empty() && ext.base.size == sizeof(ext) && ext.base.count == 2);
    assert(ext.base.user == nullptr && ext.type_count == 3 && ext.types[0].kind == IB_STRUCT);
    assert(ext.types[1].kind == IB_GEOMETRY && ext.types[1].fields[0].type == IB_BLOB);
    assert(!std::strcmp(ext.types[1].fields[0].name, "EPSG:4326"));
    auto &fn = ext.base.functions[0];
    assert(fn.args[0] == IB_BIGINT && fn.flags == (IB_DYNAMIC_SCHEMA | IB_TYPED_OPTIONS));
    assert(static_cast<const ib_table_with_options *>(fn.user)->options == 2);
    auto t = static_cast<const ib_dynamic_table *>(fn.user);
    assert(!t->user && t->positional == 1 && t->optional == 2);
    assert(!t->names[0] && !std::strcmp(t->names[1], "label") && fn.args[1] == IB_ANY);
    assert(!fn.scalar && callbacks[0] == (bit(Op::Scalar) | bit(Op::Init) | bit(Op::Update) | bit(Op::Destroy)));
    auto fixed = static_cast<const ib_table *>(ext.base.functions[1].user);
    assert(!fixed->user && fixed->columns[0].type == IB_NESTED(0));
    Storage bind;
    Reply reply;
    receive_reply(p.fd[1], reply, bind);
    assert(reply.handle == 42 && !std::strcmp(reply.schema.columns[0].name, "items"));
    assert(!std::strcmp(reply.schema.types[0].fields[0].name, "child"));
    assert(reply.schema.type_count == 3 && reply.schema.types[2].kind == IB_GEOGRAPHY);
    assert(!std::strcmp(reply.schema.types[2].fields[0].name, ""));
}

void scan_filters() {
    Pair p;
    ib_dynamic_table table{};
    ib_function fn{};
    fn.kind = IB_TABLE;
    fn.user = &table;
    fn.flags = IB_DYNAMIC_SCHEMA | IB_SCAN_FILTERS;
    ib_extension module{};
    const std::string predicates = "0:6964:2:ge:2\n2:717479:2:valid:\n";
    Request request{Op::Init};
    request.count = 1;
    request.filters = {predicates.data(), predicates.size()};
    send_request(p.fd[0], request);
    Storage frame;
    Request received;
    assert(receive_request(p.fd[1], received, frame));
    validate_arguments(received, fn, module);
    assert(std::string(received.filters.data, received.filters.size) == predicates);
    received.op = Op::Scalar;
    rejects([&] { validate_arguments(received, fn, module); });
    received.op = Op::Init;
    fn.flags = IB_DYNAMIC_SCHEMA;
    rejects([&] { validate_arguments(received, fn, module); });
    request.filters.size = (1 << 20) + 1;
    rejects([&] { encode(request); });
}

void settings() {
    Pair p;
    const uint64_t signature[]{IB_BIGINT, IB_VARCHAR};
    const uint64_t flags = (IB_NESTED(0) << 16) | IB_SETTING_GLOBAL;
    ib_function setting{"paths", IB_SETTING, 2, signature, IB_VARCHAR, flags, &p,
                        [](ib_call *) -> int32_t { return 1; }, 0, nullptr, nullptr, nullptr, nullptr, nullptr};
    const ib_field child{nullptr, IB_VARCHAR};
    const ib_nested_type list{IB_LIST, 1, &child};
    ib_extension_with_types module{{IB_ABI_V1, sizeof(module), "test", "1", 1, &setting, nullptr, nullptr},
                                   1, &list};
    auto load = [&] { send_load(p.fd[0], {}, &module.base); };
    setting.flags |= IB_CONSTANT_ARGUMENTS;
    rejects(load);
    setting.flags = flags;
    setting.init = setting.scalar;
    rejects(load);
    setting.init = nullptr;
    setting.result = IB_INTEGER;
    rejects(load);
    setting.result = IB_VARCHAR;
    load();
    Storage descriptors;
    ib_extension_with_types decoded{};
    std::vector<uint64_t> callbacks;
    std::string error;
    receive_load(p.fd[1], error, decoded, callbacks, descriptors);
    const auto &fn = decoded.base.functions[0];
    assert(error.empty() && fn.kind == IB_SETTING && !fn.state_size && !fn.user && fn.flags == flags);
    assert(callbacks[0] == bit(Op::Scalar) && fn.args[1] == IB_VARCHAR && decoded.types[0].kind == IB_LIST);

    uint8_t valid = 1, present = 1;
    uint64_t op = 5;
    ib_string text{"['x']", 5};
    ib_vector args[]{{IB_BIGINT, &op, &valid}, {IB_VARCHAR, &text, &present}};
    Request request{Op::Scalar, 0, 0, 0, 1, 2, args};
    for (auto action : {5, 0, 10}) {
        op = action;
        present = action == 5;
        send_request(p.fd[0], request);
        Request received;
        Storage frame;
        if (!receive_request(p.fd[1], received, frame)) throw std::runtime_error("unexpected EOF");
        validate_arguments(received, fn, decoded.base);
        assert(*static_cast<const uint64_t *>(received.args[0].data) == op);
        assert(*received.args[1].valid == present);
        if (present) {
            auto value = static_cast<const ib_string *>(received.args[1].data);
            assert(value->size == text.size && !std::memcmp(value->data, text.data, text.size));
        }
    }
    valid = 0;
    rejects([&] { validate_arguments(request, fn, decoded.base); });
    valid = 1;
    request.count = 2;
    rejects([&] { validate_arguments(request, fn, decoded.base); });
}

void private_callbacks() {
    Pair p;
    const uint64_t strings[]{IB_VARCHAR, IB_VARCHAR, IB_VARCHAR};
    auto callback = [](ib_call *) -> int32_t { return 1; };
    ib_function functions[]{
        {"syntax", IB_HOOK, 3, strings, IB_VARCHAR, 0, &p, callback, 0, nullptr, nullptr, nullptr, nullptr, nullptr},
        {"paths", IB_REPLACEMENT, 1, strings, IB_VARCHAR, IB_REPLACEMENT_PATH, &p, callback, 0,
         nullptr, nullptr, nullptr, nullptr, nullptr},
        {"cast___0", IB_CAST, 1, strings, IB_INTEGER, IB_VOLATILE, &p, callback, 0,
         nullptr, nullptr, nullptr, nullptr, nullptr},
        {"fmt", IB_COPY, 0, nullptr, 0, 0, &p, nullptr, 8, callback, callback, nullptr, callback, callback}
    };
    ib_extension module{IB_ABI_V1, sizeof(module), "test", "1", 4, functions, nullptr, nullptr};
    auto load = [&] { send_load(p.fd[0], {}, &module); };
    functions[0].argc = 2;
    rejects(load);
    functions[0].argc = 3;
    functions[1].state_size = 8;
    rejects(load);
    functions[1].state_size = 0;
    functions[2].result = IB_ANY;
    rejects(load);
    functions[2].result = IB_INTEGER;
    functions[3].destroy = nullptr;
    rejects(load);
    functions[3].destroy = callback;
    load();
    Storage storage;
    ib_extension_with_types decoded{};
    std::vector<uint64_t> callbacks;
    std::string error;
    receive_load(p.fd[1], error, decoded, callbacks, storage);
    assert(error.empty() && decoded.base.count == 4);
    assert(callbacks[3] == (bit(Op::Init) | bit(Op::Update) | bit(Op::Finalize) | bit(Op::Destroy)));
    uint8_t valid = 1;
    ib_string text{"x\0y", 3};
    ib_vector arg{IB_VARCHAR, &text, &valid};
    ib_vector args[]{arg, arg, arg};
    for (size_t i = 0; i < 3; ++i) {
        const auto &fn = decoded.base.functions[i];
        assert(!fn.user && !fn.state_size && callbacks[i] == bit(Op::Scalar));
        assert(fn.kind == functions[i].kind && fn.flags == functions[i].flags);
        send_request(p.fd[0], Request{Op::Scalar, i, 0, 0, 1, fn.argc, args});
        Storage frame;
        Request r;
        if (!receive_request(p.fd[1], r, frame)) throw std::runtime_error("unexpected EOF");
        validate_arguments(r, fn, decoded.base);
        auto &value = *static_cast<const ib_string *>(r.args[0].data);
        assert(value.size == 3 && !std::memcmp(value.data, text.data, 3));
        if (fn.kind == IB_CAST) continue;
        *r.args[fn.argc - 1].valid = 0;
        rejects([&] { validate_arguments(r, fn, decoded.base); });
    }
}

void copy_frames() {
    Pair p;
    ib_function fn{};
    fn.kind = IB_COPY;
    ib_extension module{};
    {
        ib_field child{nullptr, IB_BIGINT}, col{"items", IB_NESTED(0)};
        ib_nested_type list{IB_LIST, 1, &child};
        ib_field options[]{{"bias", IB_INTEGER}, {"marker", IB_VARCHAR}};
        int64_t n = 7;
        ib_string text{"yes", 3};
        uint8_t valid = 1;
        ib_vector values[]{{IB_INTEGER, &n, &valid}, {IB_VARCHAR, &text, &valid}};
        ib_copy copy{"path with spaces", 1, {1, &col, 1, &list}, 2, options, values};
        Request open{Op::Init};
        open.copy = &copy;
        send_request(p.fd[0], open);
        auto encode_open = [&] { encode(open); };
        options[0].name = "marker";
        rejects(encode_open);
        options[0].name = "bias";
        values[0].type = IB_DOUBLE;
        rejects(encode_open);
        values[0].type = IB_INTEGER;
        child.type = IB_NESTED(0);
        rejects(encode_open);
        child.type = IB_BIGINT;
        copy.from = 2;
        rejects(encode_open);
    }
    Request r;
    Storage frame;
    if (!receive_request(p.fd[1], r, frame)) throw std::runtime_error("unexpected EOF");
    validate_arguments(r, fn, module);
    const auto &c = *r.copy;
    assert(c.from == 1 && !std::strcmp(c.path, "path with spaces") && c.schema.count == 1);
    assert(c.schema.columns->type == IB_NESTED(0) && c.schema.types->fields->type == IB_BIGINT);
    assert(c.option_count == 2 && *static_cast<const int64_t *>(c.values[0].data) == 7);
    assert(!std::strcmp(c.options[1].name, "marker"));
    const auto &value = *static_cast<const ib_string *>(c.values[1].data);
    assert(value.size == 3 && !std::memcmp(value.data, "yes", 3));
    r.op = Op::Update;
    rejects([&] { validate_arguments(r, fn, module); });
    std::vector<ib_field> fields(1024, {"i", IB_INTEGER});
    auto args = frame.allocate(fields.data(), fields.size(), 1);
    send_request(p.fd[0], Request{Op::Update, 0, 8, 0, 1, fields.size(), args});
    Storage batch;
    if (!receive_request(p.fd[1], r, batch)) throw std::runtime_error("unexpected EOF");
    validate_arguments(r, fn, module);
    assert(!r.copy && r.argc == 1024 && !*r.args[1023].valid);
    r.count = 2049;
    rejects([&] { validate_arguments(r, fn, module); });
    r.argc = 1025;
    rejects([&] { encode(r); });
}

void expression_names() {
    Pair p;
    ib_function fn{};
    fn.kind = IB_SCALAR;
    fn.flags = IB_EXPRESSION_NAMES;
    fn.result = IB_BIGINT;
    ib_extension m{IB_ABI_V1, sizeof(m), "test", "1", 1, &fn, nullptr, nullptr};
    Request call{Op::Scalar, 0, 0, 0, 1};
    rejects([&] { validate_arguments(call, fn, m); });
    const char *labels[] = {"Total price"};
    call.expressions = labels;
    send_request(p.fd[0], call);
    Request r;
    Storage frame;
    if (!receive_request(p.fd[1], r, frame)) throw std::runtime_error("unexpected EOF");
    validate_arguments(r, fn, m);
    assert(!std::strcmp(r.expressions[0], labels[0]));
    fn.flags = 0;
    rejects([&] { validate_arguments(r, fn, m); });
    labels[0] = nullptr;
    rejects([&] { encode(call); });
}

void variadic_parameters() {
    Pair p;
    const uint64_t types[]{IB_INTEGER, IB_DOUBLE, IB_VARCHAR};
    const char *names[]{"first", nullptr, "label"};
    ib_wide_parameters params{{{2, names, &p, 4}, 4}, nullptr, 0};
    ib_function fn{"test", IB_SCALAR, 3, types, IB_INTEGER, IB_PARAMETERS | IB_VARIADIC | IB_CONSTANT_ARGUMENTS | IB_WIDE_ARGS,
                   &params, [](ib_call *) -> int32_t { return 1; }, 0, nullptr, nullptr, nullptr, nullptr, nullptr};
    ib_extension module{IB_ABI_V1, sizeof(module), "test", "1", 1, &fn, nullptr, nullptr};
    send_load(p.fd[0], {}, &module);
    Storage storage;
    std::vector<uint64_t> callbacks;
    ib_extension_with_types decoded{};
    std::string error;
    receive_load(p.fd[1], error, decoded, callbacks, storage);
    const auto &f = decoded.base.functions[0];
    auto &params_out = *static_cast<const ib_table_with_options *>(f.user);
    assert(params_out.options == 4 && !params_out.base.user && !std::strcmp(params_out.base.names[2], "label"));
    for (size_t n : {2, 4, 64, 65, 130}) {
        std::vector<ib_field> columns(n, {nullptr, IB_DOUBLE});
        columns.front().type = IB_INTEGER;
        columns.back().type = IB_VARCHAR;
        auto args = storage.allocate(columns.data(), n, 1);
        Request call{Op::Scalar, 0, 0, 1, 1, n, args};
        call.present = n > 64 ? UINT64_MAX : (uint64_t{1} << (n - 1)) - 1;
        std::vector<uint8_t> tail;
        if (n > 64) {
            tail.resize(n - 64, IB_SUPPLIED);
            tail.back() = IB_LITERAL;
            call.tail = tail.data();
        }
        send_request(p.fd[0], call);
        Request r;
        Storage frame;
        if (!receive_request(p.fd[1], r, frame)) throw std::runtime_error("unexpected EOF");
        validate_arguments(r, f, decoded.base);
        assert(r.other == 1 && r.present == call.present);
        if (n > 64) {
            assert(!std::memcmp(r.tail, tail.data(), tail.size()));
            tail.back() = 4;
            rejects([&] { validate_arguments(call, f, decoded.base); });
            tail.back() = IB_LITERAL;
            r.tail = nullptr;
            rejects([&] { validate_arguments(r, f, decoded.base); });
            r.tail = tail.data();
        }
        r.present &= ~uint64_t{1};
        rejects([&] { validate_arguments(r, f, decoded.base); });
        r.present = call.present;
        args[n - 1].type = IB_DOUBLE;
        rejects([&] { validate_arguments(call, f, decoded.base); });
    }
}

static bool variable(uint64_t type) {
    return type == IB_VARCHAR || type == IB_JSON || type == IB_UUID || type == IB_BLOB ||
           type == IB_BIT || type == IB_BIGNUM || type == IB_NESTED(1023);
}

void vectors() {
    Pair p;
    std::vector<ib_field> fields;
    for (uint64_t type = IB_BOOL; type <= IB_INTERVAL; ++type) fields.push_back({nullptr, type});
    fields.push_back({nullptr, IB_JSON});
    for (auto tag : {IB_BIT, IB_BIGNUM, IB_TIME_TZ, IB_TIME_NS}) fields.push_back({nullptr, uint64_t(tag)});
    fields.push_back({nullptr, IB_NESTED(1023)});
    fields.push_back({nullptr, IB_DECIMAL(38, 9)});
    Storage source;
    auto v = source.allocate(fields.data(), fields.size(), 3);
    std::string payload(512 * 1024, 'Z');
    payload[23] = 0;
    for (size_t i = 0; i < fields.size(); ++i) {
        auto type = fields[i].type;
        v[i].valid[0] = v[i].valid[2] = 1;
        if (variable(type)) {
            auto s = static_cast<ib_string *>(v[i].data);
            s[0] = {payload.data(), type == IB_UUID ? 16 : payload.size()};
            s[1] = {nullptr, UINT64_MAX}; // ignored NULL slot
            s[2] = type == IB_UUID ? s[0] : ib_string{nullptr, 0};
        } else {
            size_t bytes = type < IB_HUGEINT || type == IB_TIME_TZ || type == IB_TIME_NS ? 8 : 16;
            assert(width(type) == bytes);
            std::memset(v[i].data, 0xa5, bytes * 3);
        }
    }
    std::thread echo([&] {
        Storage worker;
        Request r;
        if (!receive_request(p.fd[1], r, worker)) throw std::runtime_error("unexpected EOF");
        assert(r.op == Op::Update && r.index == 7 && r.other == UINT64_MAX && r.handle == 3);
        assert(r.argc == fields.size() && r.count == 3);
        send_reply(p.fd[1], Reply{{}, 0, r.count, r.argc, r.args});
    });
    send_request(p.fd[0], Request{Op::Update, 7, 3, UINT64_MAX, 3, fields.size(), v});
    Storage parent;
    Reply reply;
    receive_reply(p.fd[0], reply, parent);
    echo.join();
    auto out = parent.allocate(fields.data(), fields.size(), 4);
    rejects([&] { copy_output(reply, out, fields.size(), 4); });
    rejects([&] { copy_output(reply, out, fields.size() - 1, 3); });
    out[0].type = IB_BIGINT;
    rejects([&] { copy_output(reply, out, fields.size(), 3); });
    out[0].type = IB_BOOL;
    copy_output(reply, out, fields.size(), 3);
    for (size_t i = 0; i < fields.size(); ++i) {
        assert(!std::memcmp(out[i].valid, "\1\0\1\0", 4));
        auto type = fields[i].type;
        if (variable(type)) {
            auto s = static_cast<const ib_string *>(out[i].data);
            assert(s[0].size == (type == IB_UUID ? 16 : payload.size()));
            assert(!std::memcmp(s[0].data, payload.data(), s[0].size));
            assert(!s[1].size && s[2].size == (type == IB_UUID ? 16 : 0));
        } else {
            assert(!std::memcmp(out[i].data, v[i].data, 3 * width(type)));
        }
    }
}

void supplemental() {
    const ib_field crs{"EPSG:4326", IB_BLOB};
    const ib_nested_type geometry{IB_GEOMETRY, 1, &crs};
    ib_extension_with_types module{};
    module.base.size = sizeof(module);
    module.types = &geometry;
    module.type_count = 1;
    const uint64_t args[]{IB_NESTED(0), IB_ANY};
    ib_function fn{};
    fn.argc = 2;
    fn.args = args;
    Pair p;
    {
        // Zero-row aggregate bind. The struct contains both a registered
        // geometry and a forward reference to a call-local list.
        ib_field fields[]{{"geom", IB_NESTED(0)}, {"items", IB_NESTED(2)}};
        ib_field child{nullptr, IB_JSON};
        ib_nested_type extra[]{{IB_STRUCT, 2, fields}, {IB_LIST, 1, &child}};
        ib_vector inputs[]{{IB_NESTED(0), nullptr, nullptr}, {IB_NESTED(1), nullptr, nullptr}};
        send_request(p.fd[0], Request{Op::Init, 0, 0, 0, 0, 2, inputs, {}, 2, extra});
    }
    Request r;
    Storage storage;
    if (!receive_request(p.fd[1], r, storage)) throw std::runtime_error("unexpected EOF");
    validate_arguments(r, fn, module.base);
    assert(!r.count && r.type_count == 2 && r.types[1].fields[0].type == IB_JSON);
    assert(r.types[0].fields[0].type == IB_NESTED(0) && r.args[1].type == IB_NESTED(1));
    assert(!std::strcmp(r.types[0].fields[1].name, "items"));
    r.type_count = 1;
    rejects([&] { validate_arguments(r, fn, module.base); }); // dangling forward reference
    r.type_count = 1024;
    rejects([&] { validate_arguments(r, fn, module.base); }); // combined registry limit
    ib_field child{nullptr, IB_NESTED(1)};
    ib_nested_type shape{IB_LIST, 1, &child};
    r.type_count = 1;
    r.types = &shape;
    rejects([&] { validate_arguments(r, fn, module.base); }); // cycle
    child.type = IB_ANY;
    rejects([&] { validate_arguments(r, fn, module.base); }); // unresolved child
    shape.kind = IB_GEOMETRY;
    child.type = IB_BLOB;
    rejects([&] { validate_arguments(r, fn, module.base); }); // missing CRS field name
    ib_field members[]{{"", IB_UTINYINT}, {"tag", IB_INTEGER}};
    shape = {IB_UNION, 2, members};
    validate_arguments(r, fn, module.base);
    members[0].name = "tag";
    rejects([&] { validate_arguments(r, fn, module.base); });
    members[0] = {"", IB_BIGINT};
    rejects([&] { validate_arguments(r, fn, module.base); });
    members[0].type = IB_UTINYINT;
    members[1].name = "";
    rejects([&] { validate_arguments(r, fn, module.base); });
    std::vector<ib_field> links(32);
    std::vector<ib_nested_type> lists(32);
    for (size_t i = 0; i < lists.size(); ++i) {
        links[i] = {nullptr, ib_nested_type_id(i)};
        lists[i] = {IB_LIST, 1, &links[i]};
    }
    r.types = lists.data();
    r.type_count = 31;
    validate_arguments(r, fn, module.base);
    r.type_count = 32;
    rejects([&] { validate_arguments(r, fn, module.base); }); // registered child makes depth 33
    ib_field pair[]{{nullptr, IB_NESTED(2)}, {nullptr, IB_NESTED(2)}};
    std::vector<ib_field> leaves(2047, {"leaf", IB_INTEGER});
    ib_nested_type repeated[]{{IB_MAP, 2, pair}, {IB_STRUCT, leaves.size(), leaves.data()}};
    r.types = repeated;
    r.type_count = 2;
    rejects([&] { validate_arguments(r, fn, module.base); }); // 1 + 2 * 2048 nodes
}

void catalogs() {
    ib_host host{};
    assert(read_catalog(host).empty());
    std::string list;
    host.user = &list;
    host.catalog = [](void *p, char *out, uint64_t capacity) -> int32_t {
        auto &value = *static_cast<std::string *>(p);
        if (value.empty()) return 0;
        if (value.size() > capacity) return -1;
        std::memcpy(out, value.data(), value.size());
        return 1;
    };
    assert(read_catalog(host).empty());
    list.assign("live\0\0", 6);
    assert(read_catalog(host) == "live");
    list.pop_back();
    rejects([&] { read_catalog(host); }); // single terminator
    list.assign(4096, 'x');
    list.append(2, '\0');
    rejects([&] { read_catalog(host); });
    list.clear();
    for (size_t i = 0; i < 16; ++i) {
        list.append(i == 15 ? 4094 : 4095, char('a' + i));
        list.push_back('\0');
    }
    list.push_back('\0');
    assert(list.size() == 65536);
    Request request;
    request.catalog = read_catalog(host);
    assert(request.catalog == list.substr(0, 65534));
    Pair p;
    std::thread sender([&] { send_request(p.fd[0], request); });
    Request received;
    Storage storage;
    if (!receive_request(p.fd[1], received, storage)) throw std::runtime_error("unexpected EOF");
    sender.join();
    assert(received.catalog == request.catalog);
    list.insert(list.size() - 2, 1, 'z');
    rejects([&] { read_catalog(host); });
    request.catalog.push_back('z');
    rejects([&] { encode(request); });
    request.catalog.assign("live\0", 5);
    rejects([&] { encode(request); });

    // The host descriptor can predate catalog(), and an oversized
    // response must leave the channel usable for the next request.
    std::thread worker([&] {
        QueryScope scope(p.fd[1]);
        auto &api = *query_host();
        char names[6]{};
        for (auto expected : {0, -1, 1}) {
            if (api.catalog(api.user, names, sizeof(names)) != expected)
                throw std::logic_error("wrong catalog status");
            send_reply(p.fd[1], {});
        }
        assert(!std::memcmp(names, "live\0", sizeof(names)));
    });
    host.size = offsetof(ib_host, catalog);
    Reply reply;
    Storage first, second, third;
    receive_reply(p.fd[0], reply, first, &host);
    host.size = sizeof(host);
    receive_reply(p.fd[0], reply, second, &host);
    list.assign("live\0\0", 6);
    receive_reply(p.fd[0], reply, third, &host);
    worker.join();
}

void check_inactive_host(const ib_host &copy) {
    ib_query_result result{};
    char error[IB_ERROR_SIZE]{};
    char names[16]{};
    if (query_host() || copy.catalog(copy.user, names, sizeof(names)) ||
        copy.query(copy.user, "empty", 5, &result, error) || result.release ||
        std::strcmp(error, "host SQL unavailable"))
        throw std::logic_error("host callback escaped its worker request");
}

void queries() {
    Pair p;
    int releases = 0;
    ib_host host{};
    host.size = sizeof(host);
    host.user = &releases;
    host.catalog = [](void *user, char *out, uint64_t capacity) -> int32_t {
        const char startup[] = "initial\0";
        const char live[] = "live\0warehouse\0";
        bool loaded = *static_cast<int *>(user) > 0;
        size_t size = loaded ? sizeof(live) : sizeof(startup);
        if (size > capacity) return -1;
        std::memcpy(out, loaded ? live : startup, size);
        return 1;
    };
    host.query = [](void *user, const char *sql, uint64_t length, ib_query_result *out, char *error) -> int32_t {
        assert(!out->owner && !out->release && !out->columns);
        out->owner = user;
        out->release = [](void *p) { ++*static_cast<int *>(p); };
        std::string statement(sql, length);
        if (statement == "bad") {
            std::strcpy(error, "host SQL error");
            return 0;
        }
        static const ib_field fields[]{{"k", IB_BIGINT}, {"v", IB_JSON}};
        static int64_t numbers[]{-12, 34};
        static uint8_t valid[]{1, 1}, some[]{0, 1};
        static ib_string strings[]{{nullptr, UINT64_MAX}, {"[23]", 4}};
        static ib_vector columns[]{{IB_BIGINT, numbers, valid}, {IB_JSON, strings, some}};
        out->columns = columns;
        out->schema = {2, fields, 0, nullptr};
        if (statement == "oversize") out->count = UINT64_MAX;
        else if (statement == "empty") out->count = 0;
        else {
            assert(statement == "select k, v from t");
            out->count = 2;
        }
        return 1;
    };
    std::thread worker([&] {
        int fd = p.fd[1];
        ib_query_result result{};
        assert(!has_query_host() && catalog().empty());
        rejects([&] { query("empty", result); });
        {
            QueryScope scope(fd);
            assert(has_query_host() && catalog().empty());
            assert(read_catalog(*query_host()) == "initial");
            query("empty", result);
            assert(read_catalog(*query_host()) == std::string("live\0warehouse", 14));
            assert(result.schema.count == 2 && !result.count && result.columns[0].type == IB_BIGINT);
            result.release(result.owner);
            ib_function fn{};
            ib_extension ext{IB_ABI_V1, sizeof(ext), "test", "1", 1, &fn, nullptr, nullptr};
            send_load(fd, {}, &ext);
        }
        Request request;
        Storage storage;
        if (!receive_request(fd, request, storage)) throw std::runtime_error("unexpected EOF");
        assert(request.op == Op::Init && request.argc == 2 && !request.count);
        assert(request.args[0].type == IB_INTEGER && request.args[1].type == IB_JSON);
        ib_host copy{};
        {
            QueryScope scope(fd, request.catalog);
            assert(catalog() == std::string("live\0warehouse", 14));
            copy = *query_host();
            assert(copy.size == sizeof(copy) && read_catalog(copy) == catalog());
            char short_names[15]{};
            assert(copy.catalog(copy.user, short_names, sizeof(short_names)) == -1);
            std::thread background([&] { check_inactive_host(copy); });
            background.join();
            ib_query_result borrowed{};
            char error[IB_ERROR_SIZE]{};
            if (copy.query(copy.user, "x", UINT64_MAX, &borrowed, error) || !std::strstr(error, "1 MiB") ||
                copy.query(copy.user, "x\0y", 3, &borrowed, error) || !std::strstr(error, "NUL") ||
                copy.query(copy.user, "bad", 3, &borrowed, error) || std::strcmp(error, "host SQL error") ||
                !copy.query(copy.user, "empty!", 5, &borrowed, error) || *error || !borrowed.release)
                throw std::logic_error("bad native host response");
            if (copy.query(copy.user, "empty", 5, &borrowed, error) || !borrowed.release)
                throw std::logic_error("overwrote an owned host response");
            borrowed.release(borrowed.owner);
            ib_query_result failed{};
            rejects([&] { query(std::string(1048577, 'x'), failed); });
            rejects([&] { query(std::string("bad\0sql", 7), failed); });
            rejects([&] { query("oversize", failed); });
            try {
                query("bad", failed);
                throw std::logic_error("host error lost");
            } catch (const std::runtime_error &e) {
                assert(!std::strcmp(e.what(), "host SQL error"));
            }
            assert(!failed.release && !failed.owner);
            ib_query_result rows{};
            query("select k, v from t", rows);
            assert(rows.count == 2 && rows.schema.count == 2);
            assert(!std::strcmp(rows.schema.columns[1].name, "v"));
            assert(static_cast<int64_t *>(rows.columns[0].data)[0] == -12);
            assert(!rows.columns[1].valid[0] && rows.columns[1].valid[1]);
            auto value = static_cast<ib_string *>(rows.columns[1].data)[1];
            assert(value.size == 4 && !std::memcmp(value.data, "[23]", 4));
            rows.release(rows.owner);
        }
        assert(!has_query_host() && catalog().empty());
        check_inactive_host(copy);
        send_reply(fd, Reply{{}, 123});
    });
    Storage load;
    ib_extension_with_types ext{};
    std::vector<uint64_t> callbacks;
    std::string error;
    receive_load(p.fd[0], error, ext, callbacks, load, &host);
    assert(error.empty() && releases == 1);
    ib_vector types[]{{IB_INTEGER, nullptr, nullptr}, {IB_JSON, nullptr, nullptr}};
    send_request(p.fd[0], Request{Op::Init, 0, 0, 0, 0, 2, types, std::string("live\0warehouse", 14)});
    Storage storage;
    Reply reply;
    receive_reply(p.fd[0], reply, storage, &host);
    worker.join();
    assert(releases == 6 && reply.error.empty() && reply.handle == 123);
}

void prepared() {
    Pair p;
    int releases = 0;
    ib_host host{};
    host.user = &releases;
    host.extract = [](void *user, const char *sql, uint64_t n, ib_query_result *out, char *error) -> int32_t {
        if (std::string(sql, n) == "bad") {
            std::strcpy(error, "host SQL unavailable");
            return 0;
        }
        assert(std::string(sql, n) == "select ?, ?");
        static const ib_field fields[]{{"sql", IB_VARCHAR}, {"param_count", IB_BIGINT}, {"kind", IB_VARCHAR}};
        static ib_string statement{"select ?, ?", 11}, kind{"SELECT", 6};
        static uint64_t count = 2;
        static uint8_t valid = 1;
        static const ib_vector values[]{{IB_VARCHAR, &statement, &valid}, {IB_BIGINT, &count, &valid},
                                        {IB_VARCHAR, &kind, &valid}};
        *out = {1, {3, fields, 0, nullptr}, values, [](void *p) { ++*static_cast<int *>(p); }, user};
        return 1;
    };
    host.describe = [](void *user, const char *sql, uint64_t n, ib_query_result *out, char *) -> int32_t {
        assert(std::string(sql, n) == "select 1");
        static const ib_field field{"one", IB_INTEGER};
        static const ib_vector value{IB_INTEGER, nullptr, nullptr};
        *out = {0, {1, &field, 0, nullptr}, &value, [](void *p) { ++*static_cast<int *>(p); }, user};
        return 1;
    };
    host.describe_params = [](void *user, const char *sql, uint64_t n, uint64_t count,
                              const ib_vector *args, ib_query_result *out, char *) -> int32_t {
        assert(std::string(sql, n) == "select ?, ?" && count == 2);
        assert(args[0].type == IB_BLOB && !*args[0].valid && args[1].type == IB_INTEGER && !*args[1].valid);
        static const ib_field fields[]{{"a", IB_BLOB}, {"b", IB_INTEGER}};
        *out = {0, {2, fields, 0, nullptr}, args, [](void *p) { ++*static_cast<int *>(p); }, user};
        return 1;
    };
    host.query_params = [](void *user, const char *sql, uint64_t n, uint64_t count,
                           const ib_vector *args, ib_query_result *out, char *error) -> int32_t {
        assert(count == 2 && args[0].type == IB_BLOB && args[1].type == IB_INTEGER && !*args[1].valid);
        static const ib_field fields[]{{"a", IB_BLOB}, {"b", IB_INTEGER}};
        *out = {1, {2, fields, 0, nullptr}, args, [](void *p) { ++*static_cast<int *>(p); }, user};
        if (std::string(sql, n) == "bad") {
            std::strcpy(error, "parameter mismatch");
            return 0;
        }
        assert(std::string(sql, n) == "select ?, ?");
        return 1;
    };
    std::thread worker([&] {
        QueryScope scope(p.fd[1]);
        ib_query_result out{};
        uint8_t valid = 0, null = 0;
        int64_t number = 0;
        ib_string blob{"a\0b", 3};
        ib_vector args[]{{IB_BLOB, &blob, &valid}, {IB_INTEGER, &number, &null}};
        auto api = query_host();
        char error[IB_ERROR_SIZE]{};
        if (api->extract(api->user, "select ?", 8, &out, error) ||
            std::strcmp(error, "host SQL extraction unavailable"))
            throw std::logic_error("missing extraction did not propagate");
        if (extract("select ?, ?", out)) throw std::logic_error("short host advertised SQL extraction");
        rejects([&] { query_params("select ?, ?", 2, args, true, out); });
        send_reply(p.fd[1], {});
        try {
            extract("bad", out);
            throw std::logic_error("parser failure reported as a missing extraction callback");
        } catch (const std::runtime_error &e) {
            assert(!std::strcmp(e.what(), "host SQL unavailable") && !out.release);
        }
        if (!extract("select ?, ?", out)) throw std::logic_error("present extraction callback not found");
        assert(out.count == 1 && out.schema.count == 3 && *static_cast<uint64_t *>(out.columns[1].data) == 2);
        out.release(out.owner);
        out = {};
        valid = 2;
        if (api->query_params(api->user, "select ?, ?", 11, 2, args, &out, error) || !*error || out.release)
            throw std::logic_error("invalid host parameter accepted");
        valid = 0;
        rejects([&] { query_params("select ?", 65536, args, false, out); });
        rejects([&] { query_params("select ?", 1, nullptr, true, out); });
        rejects([&] { query_params(std::string("x\0y", 3), 2, args, false, out); });
        query_params("select 1", 0, nullptr, true, out);
        assert(!out.count && out.schema.count == 1 && !std::strcmp(out.schema.columns[0].name, "one"));
        out.release(out.owner);
        query_params("select ?, ?", 2, args, true, out);
        assert(!out.count && out.schema.count == 2 && out.columns[0].type == IB_BLOB);
        out.release(out.owner);
        out = {};
        valid = 1;
        try {
            query_params("bad", 2, args, false, out);
            throw std::logic_error("prepared statement error lost");
        } catch (const std::runtime_error &e) {
            assert(!std::strcmp(e.what(), "parameter mismatch") && !out.release);
        }
        query_params("select ?, ?", 2, args, false, out);
        auto value = static_cast<const ib_string *>(out.columns[0].data);
        assert(out.count == 1 && *out.columns[0].valid && !*out.columns[1].valid);
        assert(value->size == 3 && !std::memcmp(value->data, blob.data, 3));
        out.release(out.owner);
        send_reply(p.fd[1], {});
    });
    Reply reply;
    Storage first, second;
    host.size = offsetof(ib_host, extract);
    receive_reply(p.fd[0], reply, first, &host);
    assert(!releases);
    host.size = sizeof(host);
    receive_reply(p.fd[0], reply, second, &host);
    worker.join();
    assert(releases == 5);
}

void table_plans() {
    Pair p;
    int releases = 0;
    ib_host host{};
    host.user = &releases;
    host.describe_plan = [](void *user, const char *sql, uint64_t n, ib_query_result *out, char *) -> int32_t {
        static const ib_field name{"a.b", IB_INTEGER};
        static const ib_vector col{IB_INTEGER, nullptr, nullptr};
        out->schema = {1, &name, 0, nullptr};
        out->columns = &col;
        out->owner = user;
        out->release = [](void *p) { ++*static_cast<int *>(p); };
        if (std::string(sql, n) == "unexpected rows") out->count = 1;
        return 1;
    };
    host.query_plan = [](void *user, const char *sql, uint64_t n, ib_query_result *out, char *) -> int32_t {
        assert(std::string(sql, n) == "select * from t");
        static const ib_field name{"a.b", IB_INTEGER};
        static int64_t number = 43;
        static uint8_t valid = 1;
        static const ib_vector col{IB_INTEGER, &number, &valid};
        out->schema = {1, &name, 0, nullptr};
        out->columns = &col;
        out->count = 1;
        out->owner = user;
        out->release = [](void *p) { ++*static_cast<int *>(p); };
        return 1;
    };
    host.query = [](void *, const char *, uint64_t, ib_query_result *, char *) -> int32_t {
        throw std::logic_error("table plan used unrestricted SQL");
    };
    std::thread worker([&] {
        QueryScope scope(p.fd[1]);
        ib_query_result schema{}, result{};
        rejects([&] { table_plan("select * from t", true, result); }); // old host
        send_reply(p.fd[1], {});
        rejects([&] { table_plan(std::string(1048577, 'x'), false, schema); });
        rejects([&] { table_plan("unexpected rows", false, schema); });
        table_plan("select * from t", false, schema);
        assert(!schema.count && schema.schema.count == 1 && !std::strcmp(schema.schema.columns[0].name, "a.b"));
        schema.release(schema.owner);
        table_plan("select * from t", true, result);
        assert(result.count == 1 && *static_cast<int64_t *>(result.columns[0].data) == 43);
        result.release(result.owner);
        send_reply(p.fd[1], {});
    });
    Reply reply;
    Storage first, second;
    host.size = offsetof(ib_host, describe_plan);
    receive_reply(p.fd[0], reply, first, &host);
    assert(!releases);
    host.size = sizeof(host);
    receive_reply(p.fd[0], reply, second, &host);
    worker.join();
    assert(releases == 3);
}

void geometry_calls() {
    Pair p;
    int releases = 0;
    ib_host host{};
    host.user = &releases;
    host.geometry = [](void *user, const char *text, uint64_t size, ib_query_result *out, char *error) -> int32_t {
        out->owner = user;
        out->release = [](void *p) { ++*static_cast<int *>(p); };
        static const ib_field field{"wkb", IB_BLOB};
        static const char point[21]{1, 1}; // little-endian POINT (0 0)
        static ib_string data{point, sizeof(point)};
        static uint8_t valid = 1;
        static ib_vector column{IB_BLOB, &data, &valid};
        std::string wkt(text, size);
        if (wkt == "bad") {
            std::strcpy(error, "WKT parse failed");
            return 0;
        }
        column.type = wkt == "wrong type" ? IB_VARCHAR : IB_BLOB;
        valid = wkt != "null";
        out->schema = {1, &field, 0, nullptr};
        out->columns = &column;
        out->count = wkt == "empty" ? 0 : 1;
        if (size > (1u << 20)) assert(wkt.substr(1u << 20) == "POINT (0 0)");
        return 1;
    };
    std::thread worker([&] {
        rejects([&] { geometry("POINT (0 0)"); });
        QueryScope scope(p.fd[1]);
        rejects([&] { geometry("POINT (0 0)"); }); // older host
        send_reply(p.fd[1], {});
        rejects([&] { geometry(std::string("x\0y", 3)); });
        try {
            geometry("bad");
            throw std::logic_error("geometry error lost");
        } catch (const std::runtime_error &e) {
            assert(!std::strcmp(e.what(), "WKT parse failed"));
        }
        for (auto text : {"wrong type", "null", "empty"}) rejects([&] { geometry(text); });
        auto wkb = geometry(std::string(1u << 20, ' ') + "POINT (0 0)");
        assert(wkb == std::string("\1\1", 2) + std::string(19, '\0'));
        send_reply(p.fd[1], {});
    });
    Reply reply;
    Storage first, second;
    host.size = offsetof(ib_host, geometry);
    receive_reply(p.fd[0], reply, first, &host);
    assert(!releases);
    host.size = sizeof(host);
    receive_reply(p.fd[0], reply, second, &host);
    worker.join();
    assert(releases == 5);
}

void query_disconnect() {
    Pair p;
    QueryScope scope(p.fd[1]);
    // A truncated result makes the stream unusable even if the package
    // catches the query exception and tries to return a successful reply.
    shutdown(p.fd[0], SHUT_WR);
    ib_query_result result{};
    rejects([&] { query("select 1", result); });
    rejects([&] { send_reply(p.fd[1], Reply{}); });
}

void failures() {
    Pair p;
    Reply result;
    Storage storage;
    Reply failed;
    failed.error = "callback failed";
    send_reply(p.fd[0], failed);
    receive_reply(p.fd[1], result, storage);
    assert(result.error == failed.error);
    ib_function malformed{};
    malformed.kind = IB_SCALAR;
    malformed.flags = IB_DYNAMIC_SCHEMA;
    ib_extension ext{IB_ABI_V1, sizeof(ext), "test", "1.0", 1, &malformed, nullptr, nullptr};
    send_load(p.fd[0], {}, &ext);
    Storage load;
    ib_extension_with_types decoded{};
    std::vector<uint64_t> callbacks;
    std::string error;
    rejects([&] { receive_load(p.fd[1], error, decoded, callbacks, load); });
    rejects([&] { storage.allocate(IB_HUGEINT, UINT64_MAX); });
    rejects([&] { storage.allocate(IB_NESTED(1024), 1); });
    rejects([&] { storage.allocate(IB_ANY, 1); }); // signature only
    rejects([&] { storage.allocate(IB_GEOMETRY, 1); }); // descriptor kinds, never slot types
    rejects([&] { storage.allocate(IB_GEOGRAPHY, 1); });
    rejects([&] { storage.allocate(0x10102, 1); }); // scale greater than precision
    for (size_t n : {1, 8, 12}) {
        Pair partial;
        uint64_t words[] = {32, 0};
        if (write(partial.fd[0], words, n) != ssize_t(n)) throw std::runtime_error("write failed");
        shutdown(partial.fd[0], SHUT_WR);
        Request r;
        Storage frame;
        rejects([&] { receive_request(partial.fd[1], r, frame); });
    }
    uint64_t oversized = UINT64_MAX;
    if (write(p.fd[0], &oversized, 8) != 8) throw std::runtime_error("write failed");
    Storage frame;
    rejects([&] { receive_reply(p.fd[1], result, frame); });
    shutdown(p.fd[0], SHUT_RDWR);
    Request request;
    if (receive_request(p.fd[1], request, frame)) throw std::runtime_error("expected EOF");
    rejects([&] { send_request(p.fd[1], request); }); // no SIGPIPE
}

} // namespace

int main() {
    descriptor();
    scan_filters();
    settings();
    private_callbacks();
    copy_frames();
    expression_names();
    variadic_parameters();
    vectors();
    supplemental();
    catalogs();
    queries();
    prepared();
    table_plans();
    geometry_calls();
    query_disconnect();
    failures();
}
