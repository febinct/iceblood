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
        const ib_nested_type type{IB_STRUCT, 1, &member};
        const ib_field column{"items", IB_NESTED(0)};
        const uint64_t args[]{IB_BIGINT, IB_VARCHAR};
        const char *names[]{nullptr, "label"};
        ib_dynamic_table dynamic{1, names, &p, 2};
        ib_table fixed{&column, &p};
        auto callback = [](ib_call *) -> int32_t { return 1; };
        ib_function f[] = {
            {"rows", IB_TABLE, 2, args, 0, IB_DYNAMIC_SCHEMA, &dynamic, callback, 16,
             callback, callback, nullptr, nullptr, callback},
            {"items", IB_TABLE, 0, nullptr, 1, 0, &fixed, nullptr, 8,
             callback, callback, nullptr, nullptr, callback},
        };
        ib_extension_with_types ext{
            {IB_ABI_V1, sizeof(ext), "test", "1.0", 2, f, &p, nullptr}, 1, &type};
        send_load(p.fd[0], {}, &ext.base);
        Reply reply;
        reply.handle = 42;
        reply.schema = {1, &column, 1, &type};
        send_reply(p.fd[0], reply);
    }
    Storage load;
    ib_extension_with_types ext{};
    std::string error;
    std::vector<uint64_t> callbacks;
    receive_load(p.fd[1], error, ext, callbacks, load);
    assert(error.empty() && ext.base.size == sizeof(ext) && ext.base.count == 2);
    assert(ext.base.user == nullptr && ext.type_count == 1 && ext.types[0].kind == IB_STRUCT);
    auto &fn = ext.base.functions[0];
    auto t = static_cast<const ib_dynamic_table *>(fn.user);
    assert(!t->user && t->positional == 1 && t->optional == 2);
    assert(!t->names[0] && !std::strcmp(t->names[1], "label") && fn.args[1] == IB_VARCHAR);
    assert(!fn.scalar && callbacks[0] == (bit(Op::Scalar) | bit(Op::Init) | bit(Op::Update) | bit(Op::Destroy)));
    auto fixed = static_cast<const ib_table *>(ext.base.functions[1].user);
    assert(!fixed->user && fixed->columns[0].type == IB_NESTED(0));
    Storage bind;
    Reply reply;
    receive_reply(p.fd[1], reply, bind);
    assert(reply.handle == 42 && !std::strcmp(reply.schema.columns[0].name, "items"));
    assert(!std::strcmp(reply.schema.types[0].fields[0].name, "child"));
}

static bool variable(uint64_t type) {
    return type == IB_VARCHAR || type == IB_UUID || type == IB_BLOB || type == IB_NESTED(1023);
}

void vectors() {
    Pair p;
    std::vector<ib_field> fields;
    for (uint64_t type = IB_BOOL; type <= IB_INTERVAL; ++type) fields.push_back({nullptr, type});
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
            size_t bytes = type < IB_HUGEINT ? 8 : 16;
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
    vectors();
    failures();
}
