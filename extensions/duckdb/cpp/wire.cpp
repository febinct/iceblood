#include "wire.hpp"

#include <cerrno>
#include <cstring>
#include <new>
#include <stdexcept>
#include <sys/socket.h>

namespace ibcpp::ipc {

// Native byte order on a private socket between two executables from the
// same build. Only fixed-width words and bytes cross it, never addresses.
constexpr uint64_t max_frame = 1ULL << 30;
constexpr uint64_t max_value = 1ULL << 29;
constexpr uint64_t max_schema = 1ULL << 26;
constexpr uint64_t max_columns = 1024;
enum class Tag : uint64_t { Load = 0x49424350500100, Request, Reply };

static void check(bool ok) {
    if (!ok) throw std::runtime_error("invalid C++ extension worker message");
}

static bool strings(uint64_t type) {
    return type == IB_VARCHAR || type == IB_BLOB || type == IB_UUID ||
           (type >= IB_NESTED(0) && type <= IB_NESTED(1023));
}

size_t width(uint64_t type) {
    if (strings(type)) return sizeof(ib_string);
    if (type == IB_HUGEINT || type == IB_UHUGEINT ||
        (type && type == IB_DECIMAL((type >> 8) & 255, type & 255))) return sizeof(ib_wide);
    if (type == IB_INTERVAL) return sizeof(ib_interval);
    check(type >= IB_BOOL && type <= IB_TIMESTAMPTZ_NS);
    return sizeof(uint64_t);
}

static void charge(uint64_t type, uint64_t count, uint64_t &left) {
    auto bytes = width(type) + 1;
    check(count <= left / bytes);
    left -= count * bytes;
}

template<class T>
static T *array(std::pmr::memory_resource &arena, size_t n) {
    if (!n) return nullptr;
    return new (arena.allocate(n * sizeof(T), alignof(T))) T[n]{};
}

ib_vector *Storage::allocate(const ib_field *columns, uint64_t ncols, uint64_t count) {
    check(columns && ncols && ncols <= max_columns);
    uint64_t left = max_frame;
    for (size_t i = 0; i < ncols; ++i) charge(columns[i].type, count, left);
    auto result = array<ib_vector>(arena, ncols);
    for (size_t i = 0; i < ncols; ++i) {
        auto type = columns[i].type;
        auto data = arena.allocate(width(type) * count);
        std::memset(data, 0, width(type) * count);
        result[i] = {type, data, array<uint8_t>(arena, count)};
    }
    return result;
}

ib_vector *Storage::allocate(uint64_t type, uint64_t count) {
    ib_field field{nullptr, type};
    return allocate(&field, 1, count);
}

static void write_all(int fd, const unsigned char *p, size_t n) {
    while (n) {
        auto sent = send(fd, p, n, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) throw std::runtime_error("C++ extension worker disconnected during write");
        p += sent;
        n -= sent;
    }
}

static bool read_all(int fd, unsigned char *p, size_t n, bool allow_eof = false) {
    while (n) {
        auto got = recv(fd, p, n, 0);
        if (got < 0 && errno == EINTR) continue;
        if (!got && allow_eof) return false;
        if (got <= 0) throw std::runtime_error("C++ extension worker disconnected during read");
        allow_eof = false;
        p += got;
        n -= got;
    }
    return true;
}

struct Writer {
    std::vector<unsigned char> frame;
    uint64_t limit;

    explicit Writer(Tag tag) : limit(tag == Tag::Load ? max_schema : max_frame) {
        word(0); // length, filled in before send
        word(static_cast<uint64_t>(tag));
    }

    void bytes(const void *p, size_t n) {
        if (!n) return;
        check(p && n <= limit - frame.size());
        auto data = static_cast<const unsigned char *>(p);
        frame.insert(frame.end(), data, data + n);
    }

    void word(uint64_t x) { bytes(&x, sizeof(x)); }

    Message finish() {
        uint64_t size = frame.size() - sizeof(uint64_t);
        std::memcpy(frame.data(), &size, sizeof(size));
        return std::move(frame);
    }

    // Include the terminator to distinguish a missing positional name
    // from an empty name and let the descriptor borrow the bytes directly.
    void name(const char *s) {
        size_t n = s ? strnlen(s, 4096) + 1 : 0;
        check(n <= 4096);
        word(n);
        bytes(s, n);
    }

    void fields(const ib_field *f, size_t n) {
        check(n <= 4095 && (!n || f));
        for (size_t i = 0; i < n; ++i) {
            name(f[i].name);
            word(f[i].type);
        }
    }

    void types(const ib_nested_type *t, size_t n) {
        check(n <= 1024 && (!n || t));
        word(n);
        for (size_t i = 0; i < n; ++i) {
            word(t[i].kind);
            word(t[i].count);
            fields(t[i].fields, t[i].count);
        }
    }

    void function(const ib_function &f) {
        check(f.argc <= IB_MAX_DYNAMIC_ARGS);
        name(f.name);
        word(f.kind);
        word(f.argc);
        bytes(f.args, f.argc * sizeof(uint64_t));
        word(f.result);
        word(f.flags);
        word(f.state_size);
        word((f.scalar ? bit(Op::Scalar) : 0) | (f.init ? bit(Op::Init) : 0) |
             (f.update ? bit(Op::Update) : 0) | (f.combine ? bit(Op::Combine) : 0) |
             (f.finalize ? bit(Op::Finalize) : 0) | (f.destroy ? bit(Op::Destroy) : 0));
        if (f.kind != IB_TABLE) return;
        check(f.user);
        if (f.flags & IB_DYNAMIC_SCHEMA) {
            auto &t = *static_cast<const ib_dynamic_table *>(f.user);
            word(t.positional);
            word(t.optional);
            word(t.names != nullptr);
            if (t.names) for (size_t i = 0; i < f.argc; ++i) name(t.names[i]);
        } else {
            check(f.result <= max_columns);
            fields(static_cast<const ib_table *>(f.user)->columns, f.result);
        }
    }

    void vectors(const ib_vector *v, size_t cols, size_t rows) {
        check(!cols || v);
        uint64_t left = max_frame;
        for (size_t i = 0; i < cols; ++i) {
            auto &col = v[i];
            charge(col.type, rows, left);
            word(col.type);
            bytes(col.valid, rows);
            if (!strings(col.type)) {
                bytes(col.data, width(col.type) * rows);
                continue;
            }
            auto values = static_cast<const ib_string *>(col.data);
            check(!rows || values);
            for (size_t j = 0; j < rows; ++j) {
                if (!col.valid[j]) continue;
                check(values[j].size <= max_value);
                word(values[j].size);
                bytes(values[j].data, values[j].size);
            }
        }
    }
};

struct Reader {
    Storage &storage;
    size_t pos = 0;

    bool receive(int fd, Tag tag) {
        uint64_t size;
        if (!read_all(fd, reinterpret_cast<unsigned char *>(&size), sizeof(size), tag == Tag::Request))
            return false;
        check(size >= sizeof(uint64_t) && size <= (tag == Tag::Load ? max_schema : max_frame));
        auto &frame = storage.frame;
        check(frame.empty());
        frame.resize(size);
        read_all(fd, frame.data(), size);
        check(word() == static_cast<uint64_t>(tag));
        return true;
    }

    void done() const { check(pos == storage.frame.size()); }

    unsigned char *bytes(size_t n) {
        check(n <= storage.frame.size() - pos);
        auto p = storage.frame.data() + pos;
        pos += n;
        return p;
    }

    uint64_t word(uint64_t max = UINT64_MAX) {
        uint64_t x;
        std::memcpy(&x, bytes(sizeof(x)), sizeof(x));
        check(x <= max);
        return x;
    }

    const char *name() {
        size_t n = word(4096);
        if (!n) return nullptr;
        auto s = reinterpret_cast<const char *>(bytes(n));
        check(s[n - 1] == 0 && !std::memchr(s, 0, n - 1));
        return s;
    }

    template<class T>
    T *make(size_t n = 1) { return array<T>(storage.arena, n); }

    ib_field *fields(size_t n) {
        check(n <= 4095);
        auto f = make<ib_field>(n);
        for (size_t i = 0; i < n; ++i) f[i] = {name(), word()};
        return f;
    }

    ib_nested_type *types(uint64_t &n) {
        n = word(1024);
        auto t = make<ib_nested_type>(n);
        for (size_t i = 0; i < n; ++i) {
            t[i].kind = word();
            t[i].count = word(4095);
            t[i].fields = fields(t[i].count);
        }
        return t;
    }

    void function(ib_function &f, uint64_t &callbacks) {
        f.name = name();
        f.kind = word();
        f.argc = word(IB_MAX_DYNAMIC_ARGS);
        if (f.argc) {
            auto args = make<uint64_t>(f.argc);
            size_t n = f.argc * sizeof(uint64_t);
            std::memcpy(args, bytes(n), n);
            f.args = args;
        }
        f.result = word();
        f.flags = word();
        // The proxy installs the callback user pointer before host validation.
        check(f.kind == IB_TABLE || !(f.flags & IB_DYNAMIC_SCHEMA));
        f.state_size = word();
        callbacks = word(bit(Op::Close) - 1);
        if (f.kind != IB_TABLE) return;
        if (f.flags & IB_DYNAMIC_SCHEMA) {
            auto t = make<ib_dynamic_table>();
            t->positional = word();
            t->optional = word();
            if (word(1)) {
                auto names = make<const char *>(f.argc);
                for (size_t i = 0; i < f.argc; ++i) names[i] = name();
                t->names = names;
            }
            f.user = t;
        } else {
            check(f.result <= max_columns);
            auto t = make<ib_table>();
            t->columns = fields(f.result);
            f.user = t;
        }
    }

    ib_vector *vectors(size_t cols, size_t rows) {
        auto v = make<ib_vector>(cols);
        uint64_t left = max_frame;
        for (size_t i = 0; i < cols; ++i) {
            auto &col = v[i];
            col.type = word();
            charge(col.type, rows, left);
            col.valid = bytes(rows);
            for (size_t j = 0; j < rows; ++j) check(col.valid[j] <= 1);
            if (!strings(col.type)) {
                size_t n = width(col.type) * rows;
                auto data = bytes(n);
                col.data = storage.arena.allocate(n);
                std::memcpy(col.data, data, n);
                continue;
            }
            auto values = make<ib_string>(rows);
            col.data = values;
            for (size_t j = 0; j < rows; ++j) {
                if (!col.valid[j]) continue;
                auto size = word(max_value);
                values[j] = {reinterpret_cast<const char *>(bytes(size)), size};
            }
        }
        return v;
    }
};

void transmit(int fd, const Message &message) {
    write_all(fd, message.data(), message.size());
}

void send_load(int fd, const std::string &error, const ib_extension *ext) {
    Writer w(Tag::Load);
    w.name(error.c_str());
    if (error.empty()) {
        check(ext && ext->abi == IB_ABI_V1 && ext->count <= 65535 && ext->functions);
        w.name(ext->name);
        w.name(ext->version);
        if (ext->size == sizeof(ib_extension_with_types)) {
            auto &e = *reinterpret_cast<const ib_extension_with_types *>(ext);
            w.types(e.types, e.type_count);
        } else {
            check(ext->size == sizeof(ib_extension));
            w.types(nullptr, 0);
        }
        w.word(ext->count);
        for (size_t i = 0; i < ext->count; ++i) w.function(ext->functions[i]);
    }
    transmit(fd, w.finish());
}

void receive_load(int fd, std::string &error, ib_extension_with_types &ext,
                  std::vector<uint64_t> &callbacks, Storage &storage) {
    Reader r{storage};
    r.receive(fd, Tag::Load);
    auto message = r.name();
    check(message);
    error = message;
    if (error.empty()) {
        ext = {};
        ext.base.abi = IB_ABI_V1;
        ext.base.name = r.name();
        ext.base.version = r.name();
        ext.types = r.types(ext.type_count);
        ext.base.size = ext.type_count ? sizeof(ext) : sizeof(ext.base);
        ext.base.count = r.word(65535);
        auto functions = r.make<ib_function>(ext.base.count);
        ext.base.functions = functions;
        callbacks.resize(ext.base.count);
        for (size_t i = 0; i < ext.base.count; ++i) r.function(functions[i], callbacks[i]);
    }
    r.done();
}

Message encode(const Request &req) {
    Writer w(Tag::Request);
    check(req.argc <= IB_MAX_DYNAMIC_ARGS);
    w.word(static_cast<uint64_t>(req.op));
    w.word(req.index);
    w.word(req.handle);
    w.word(req.other);
    w.word(req.count);
    w.word(req.argc);
    w.vectors(req.args, req.argc, req.count);
    return w.finish();
}

bool receive_request(int fd, Request &req, Storage &storage) {
    Reader r{storage};
    if (!r.receive(fd, Tag::Request)) return false;
    req.op = static_cast<Op>(r.word(static_cast<uint64_t>(Op::Close)));
    req.index = r.word();
    req.handle = r.word();
    req.other = r.word();
    req.count = r.word(max_frame);
    req.argc = r.word(IB_MAX_DYNAMIC_ARGS);
    req.args = r.vectors(req.argc, req.count);
    r.done();
    return true;
}

Message encode(const Reply &reply) {
    Writer w(Tag::Reply);
    w.name(reply.error.c_str());
    if (reply.error.empty()) {
        check(reply.columns <= max_columns && reply.schema.count <= max_columns);
        w.word(reply.handle);
        w.word(reply.count);
        w.word(reply.columns);
        w.vectors(reply.out, reply.columns, reply.count);
        w.word(reply.schema.count);
        w.fields(reply.schema.columns, reply.schema.count);
        w.types(reply.schema.types, reply.schema.type_count);
    }
    return w.finish();
}

void receive_reply(int fd, Reply &reply, Storage &storage) {
    Reader r{storage};
    r.receive(fd, Tag::Reply);
    auto message = r.name();
    check(message);
    reply = {};
    reply.error = message;
    if (reply.error.empty()) {
        reply.handle = r.word();
        reply.count = r.word(max_frame);
        reply.columns = r.word(max_columns);
        reply.out = r.vectors(reply.columns, reply.count);
        reply.schema.count = r.word(max_columns);
        reply.schema.columns = r.fields(reply.schema.count);
        reply.schema.types = r.types(reply.schema.type_count);
    }
    r.done();
}

void copy_output(const Reply &reply, ib_vector *out, uint64_t columns, uint64_t count) {
    check(reply.error.empty() && reply.count == count && reply.columns == columns);
    check(columns == 0 || (out && reply.out));
    for (size_t i = 0; i < columns; ++i) {
        check(out[i].type == reply.out[i].type);
        if (!count) continue;
        std::memcpy(out[i].valid, reply.out[i].valid, count);
        std::memcpy(out[i].data, reply.out[i].data, count * width(out[i].type));
    }
}

} // namespace ibcpp::ipc
