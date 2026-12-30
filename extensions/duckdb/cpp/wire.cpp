#include "wire.hpp"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <memory>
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
constexpr uint64_t max_sql = 1ULL << 20;
constexpr uint64_t max_params = 65535;
constexpr size_t max_catalog = 65536; // includes the host's double NUL
enum class Tag : uint64_t {
    Load = 0x49424350500400, Request, Reply, Query, Result, Geometry, QueryPlan, DescribePlan,
    Extract, Describe, QueryParams, DescribeParams, Catalog
};

static void check(bool ok) {
    if (!ok) throw std::runtime_error("invalid C++ extension worker message");
}

static bool strings(uint64_t type) {
    return type == IB_VARCHAR || type == IB_JSON || type == IB_BLOB || type == IB_UUID ||
           type == IB_BIT || type == IB_BIGNUM ||
           (type >= IB_NESTED(0) && type <= IB_NESTED(1023));
}

size_t width(uint64_t type) {
    if (strings(type)) return sizeof(ib_string);
    if (type == IB_HUGEINT || type == IB_UHUGEINT ||
        (type && type == IB_DECIMAL((type >> 8) & 255, type & 255))) return sizeof(ib_wide);
    if (type == IB_INTERVAL) return sizeof(ib_interval);
    check((type >= IB_BOOL && type <= IB_TIMESTAMPTZ_NS) || type == IB_TIMESTAMP_S || type == IB_TIMESTAMP_MS ||
          type == IB_TIME_TZ || type == IB_TIME_NS);
    return sizeof(uint64_t);
}

bool has_any(const ib_function &fn) {
    for (size_t i = 0; i < fn.argc; ++i) if (ib_any_parameter(fn.args[i])) return true;
    return false;
}

static void validate_descriptor(const ib_function &fn, uint64_t callbacks) {
    if (fn.kind == IB_COPY) {
        check(!fn.argc && !fn.args && !fn.result && !(fn.flags & ~uint64_t(IB_REGISTRATION_OWNER)) && fn.state_size && fn.state_size <= INT64_MAX);
        check(callbacks == (bit(Op::Init) | bit(Op::Update) | bit(Op::Finalize) | bit(Op::Destroy)));
        return;
    }
    if (fn.kind == IB_CAST || fn.kind == IB_TRY_CAST) {
        check(fn.argc == 1 && fn.args && !(fn.flags & ~uint64_t(IB_VOLATILE)));
        check(!fn.state_size && callbacks == bit(Op::Scalar));
        width(*fn.args);
        width(fn.result);
        return;
    }
    if (fn.kind == IB_REPLACEMENT || fn.kind == IB_HOOK) {
        check(fn.argc == (fn.kind == IB_HOOK ? 3u : 1u) && fn.args);
        for (size_t i = 0; i < fn.argc; ++i) check(fn.args[i] == IB_VARCHAR);
        check(!fn.flags || (fn.kind == IB_REPLACEMENT && fn.flags == IB_REPLACEMENT_PATH) ||
              (fn.kind == IB_HOOK && fn.name && !std::strcmp(fn.name, "macro") && fn.flags == IB_QUALIFY_ON_CONFLICT));
        check(fn.result == IB_VARCHAR && !fn.state_size && callbacks == bit(Op::Scalar));
        return;
    }
    if (fn.kind != IB_SETTING) return;
    check(fn.argc == 2 && fn.args && fn.args[0] == IB_BIGINT && fn.args[1] == IB_VARCHAR);
    check(fn.result == IB_VARCHAR && !fn.state_size && callbacks == bit(Op::Scalar));
    // The host resolves the declared type against the module's registry.
    check((fn.flags >> 16) && !(fn.flags & (0xffff ^ (IB_SETTING_GLOBAL | IB_REGISTRATION_OWNER))));
}

// Supplemental shapes may link to registered shapes and to one another.
// Match the host's limits before the adapter expands the graph recursively.
// Cache per-shape costs, but charge every occurrence of a shared child.
struct ArgumentTypes {
    struct Cost {
        size_t depth = 0, nodes = 0, bytes = 0;
    };
    uint64_t registered;
    const ib_nested_type *types;
    const Request &request;
    std::vector<Cost> costs;

    Cost expand(size_t index, size_t depth = 0) {
        check(index < costs.size() && depth < 32);
        if (costs[index].nodes) return costs[index];
        auto &t = index < registered ? types[index] : request.types[index - registered];
        const bool spatial = t.kind == IB_GEOMETRY || t.kind == IB_GEOGRAPHY;
        check(t.fields && t.count && t.count < 4096 &&
              (t.kind == IB_STRUCT || (t.kind == IB_MAP && t.count == 2) ||
               (t.kind == IB_UNION && t.count >= 2 && t.count <= 256) ||
               ((spatial || t.kind == IB_LIST) && t.count == 1)));
        Cost total{1, 1, 128};
        for (size_t i = 0; i < t.count; ++i) {
            auto &field = t.fields[i];
            if (t.kind == IB_UNION && !i) check(field.name && !*field.name && field.type == IB_UTINYINT);
            else if (t.kind == IB_STRUCT || t.kind == IB_UNION) check(field.name && *field.name);
            if (spatial) check(field.name && field.type == IB_BLOB);
            if (field.name) total.bytes += std::strlen(field.name);
            width(field.type); // reject non-concrete leaves, including ANY
            Cost child{0, 1, 128};
            if (field.type >= IB_NESTED(0)) child = expand(field.type - IB_NESTED(0), depth + 1);
            if (child.depth >= total.depth) total.depth = child.depth + 1;
            total.nodes += child.nodes;
            total.bytes += child.bytes;
            check(total.depth <= 32 && total.nodes <= 4096 && total.bytes <= max_schema);
        }
        return costs[index] = total;
    }
};

// COPY types are local to the open cursor, independent of the package's
// registered shapes. Options are one-row vectors with flat types only.
static void validate_copy(const ib_copy &c) {
    check(c.path && *c.path && c.from <= 1);
    const auto &s = c.schema;
    check(s.count && s.count <= max_columns && s.columns);
    check(s.type_count <= 1024 && (!s.type_count || s.types));
    Request empty;
    ArgumentTypes shapes{s.type_count, s.types, empty, {}};
    shapes.costs.resize(s.type_count);
    for (size_t i = 0; i < s.type_count; ++i) shapes.expand(i);
    uint64_t bytes = 0;
    for (size_t i = 0; i < s.count; ++i) {
        auto &col = s.columns[i];
        check(col.name);
        width(col.type);
        if (col.type >= IB_NESTED(0)) {
            bytes += shapes.expand(col.type - IB_NESTED(0)).bytes;
            check(bytes <= max_schema);
        }
    }
    check(c.option_count <= max_params && (!c.option_count || (c.options && c.values)));
    for (size_t i = 0; i < c.option_count; ++i) {
        auto &option = c.options[i];
        check(option.name && *option.name && std::strcmp(option.name, "format"));
        check(!i || std::strcmp(c.options[i - 1].name, option.name) < 0);
        check(option.type < IB_NESTED(0) && option.type == c.values[i].type);
        width(option.type);
    }
}

// The variadic slot is the last positional argument. Named-only slots
// follow the repeats, even when the caller supplies no variadic arguments.
static size_t declared_slot(const ib_function &fn, size_t argc, size_t slot) {
    if (!(fn.flags & IB_VARIADIC)) return slot;
    auto n = parameters(fn) ? static_cast<const ib_dynamic_table *>(fn.user)->positional : fn.argc;
    check(n && n <= fn.argc);
    if (slot < n - 1) return slot;
    if (slot < argc - (fn.argc - n)) return n - 1;
    return fn.argc - (argc - slot);
}

void validate_arguments(const Request &r, const ib_function &fn, const ib_extension &module) {
    const bool names = (fn.kind == IB_SCALAR || fn.kind == IB_AGGREGATE) &&
                       (fn.flags & IB_EXPRESSION_NAMES) && (r.op == Op::Scalar || r.op == Op::Init);
    check(names == (r.expressions != nullptr));
    if (r.filters.size)
        check(r.filters.size <= max_sql && r.filters.data && fn.kind == IB_TABLE && r.op == Op::Init &&
              (fn.flags & IB_DYNAMIC_SCHEMA) && (fn.flags & IB_SCAN_FILTERS));
    check((r.copy != nullptr) == (fn.kind == IB_COPY && r.op == Op::Init));
    if (fn.kind == IB_COPY) {
        check(!r.tail);
        check(!r.type_count && !r.result && !r.present && !r.other);
        if (r.op == Op::Init) {
            check(!r.handle && !r.count && !r.argc);
            validate_copy(*r.copy);
        } else if (r.op == Op::Update) {
            // Direction, width and input types are checked against the live cursor.
            check(r.handle && r.count && r.count <= 2048 && r.argc <= max_columns);
        } else {
            check((r.op == Op::Finalize || r.op == Op::Destroy) && r.handle && !r.count && !r.argc);
        }
        return;
    }
    if (fn.kind == IB_HOOK || fn.kind == IB_REPLACEMENT) {
        check(r.op == Op::Scalar && !r.handle && !r.other && r.count == 1 && r.argc == fn.argc && r.args);
        for (size_t i = 0; i < r.argc; ++i) check(r.args[i].valid && *r.args[i].valid == 1);
    }
    if (fn.kind == IB_SETTING) {
        check(r.op == Op::Scalar && !r.handle && !r.other && r.count == 1 && r.argc == 2);
        check(r.args && r.args[0].valid && *r.args[0].valid == 1);
    }
    const bool variadic = fn.flags & IB_VARIADIC;
    const bool bind = r.op == Op::Init && (fn.kind == IB_TABLE || variadic ||
        (fn.flags & (IB_RESOLVE_SCALAR | IB_PARAMETERS | IB_CONSTANT_ARGUMENTS)) || has_any(fn));
    const bool inputs = bind || r.op == Op::Scalar || (r.op == Op::Update && fn.kind == IB_AGGREGATE);
    check(r.argc <= ((fn.flags & IB_WIDE_ARGS) ? IB_MAX_WIDE_ARGS : IB_MAX_DYNAMIC_ARGS) &&
          (!r.argc || r.args) && (r.argc > 64) == (r.tail != nullptr));
    if (inputs && variadic) check(fn.argc && r.argc >= fn.argc - 1);
    else if (r.argc != (inputs ? fn.argc : 0)) throw std::runtime_error("extension argument count mismatch");
    if (!inputs || !(fn.flags & IB_PARAMETERS)) check(!r.present);
    const auto present = (fn.flags & IB_DYNAMIC_SCHEMA) ? r.other : r.present;
    if (inputs && parameters(fn)) check(fn.user && (r.argc >= 64 || !(present >> r.argc)));
    auto registry = module.size == sizeof(ib_extension_with_types)
                        ? reinterpret_cast<const ib_extension_with_types *>(&module) : nullptr;
    uint64_t n = registry ? registry->type_count : 0;
    check(n <= 1024 && r.type_count <= 1024 - n);
    const bool resolved = (fn.flags & IB_RESOLVE_SCALAR) &&
                          ((fn.kind == IB_SCALAR && r.op == Op::Scalar) ||
                           (fn.kind == IB_AGGREGATE && r.op == Op::Finalize));
    check(!r.type_count || (r.types && (resolved || (r.argc && has_any(fn)))));
    if (resolved) {
        width(r.result);
        check(r.result < IB_NESTED(0) + n + r.type_count);
    } else check(!r.result);
    ArgumentTypes shapes{n, registry ? registry->types : nullptr, r, {}};
    if (r.type_count) {
        shapes.costs.resize(n + r.type_count);
        for (size_t i = n; i < shapes.costs.size(); ++i) shapes.expand(i);
    }
    uint64_t bytes = r.result >= IB_NESTED(0) + n ? shapes.costs[r.result - IB_NESTED(0)].bytes : 0;
    for (size_t i = 0; i < r.argc; ++i) {
        // The decoder has already validated concrete types, including typed NULLs.
        const auto slot = declared_slot(fn, r.argc, i);
        if (i >= 64) check(!(r.tail[i - 64] & ~(IB_SUPPLIED | IB_LITERAL)));
        if (parameters(fn) && !(i < 64 ? (present >> i) & 1 : r.tail[i - 64] & IB_SUPPLIED)) {
            if (slot < 64) check((static_cast<const ib_dynamic_table *>(fn.user)->optional >> slot) & 1);
            else {
                auto tail = static_cast<const ib_wide_parameters *>(fn.user)->tail;
                check(tail && (tail[slot - 64] & IB_OPTIONAL));
            }
            check(!r.count || (r.args[i].valid && !std::memchr(r.args[i].valid, 1, r.count)));
        }
        auto type = r.args[i].type;
        if (!ib_any_parameter(fn.args[slot]) && type != fn.args[slot])
            throw std::runtime_error("extension argument type mismatch");
        if (type < IB_NESTED(0)) continue;
        auto index = type - IB_NESTED(0);
        if (index >= n + (ib_any_parameter(fn.args[slot]) ? r.type_count : 0))
            throw std::runtime_error("unknown extension argument shape");
        if (index >= n) {
            bytes += shapes.costs[index].bytes;
            check(bytes <= max_schema);
        }
    }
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
    void name(const char *s, size_t max = 4096) {
        size_t n = s ? strnlen(s, max) + 1 : 0;
        check(n <= max);
        word(n);
        bytes(s, n);
    }

    void fields(const ib_field *f, size_t n, size_t max = 4095) {
        check(n <= max && (!n || f));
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
        check(f.argc <= ((f.flags & IB_WIDE_ARGS) ? IB_MAX_WIDE_ARGS : IB_MAX_DYNAMIC_ARGS));
        auto callbacks = (f.scalar ? bit(Op::Scalar) : 0) | (f.init ? bit(Op::Init) : 0) |
                         (f.update ? bit(Op::Update) : 0) | (f.combine ? bit(Op::Combine) : 0) |
                         (f.finalize ? bit(Op::Finalize) : 0) | (f.destroy ? bit(Op::Destroy) : 0);
        validate_descriptor(f, callbacks);
        name(f.name);
        word(f.kind);
        word(f.argc);
        bytes(f.args, f.argc * sizeof(uint64_t));
        word(f.result);
        word(f.flags);
        word(f.state_size);
        word(callbacks);
        if (f.kind != IB_TABLE && !(f.flags & IB_PARAMETERS)) return;
        check(f.user);
        if (parameters(f)) {
            auto &t = *static_cast<const ib_dynamic_table *>(f.user);
            word(t.positional);
            word(t.optional);
            if (f.flags & (IB_TYPED_OPTIONS | IB_PARAMETERS)) word(reinterpret_cast<const ib_table_with_options &>(t).options);
            if (f.flags & IB_WIDE_ARGS) {
                auto &wide = *static_cast<const ib_wide_parameters *>(f.user);
                word(wide.keyword_type);
                if (f.argc > 64) bytes(wide.tail, f.argc - 64);
            }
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

// Borrow the host's vectors only while encoding. Release on every path,
// including a failed query, a result exceeding the budget or a bad schema.
static Message run_host(const ib_host *host, Tag tag, const std::string &text,
                        uint64_t count = 0, const ib_vector *params = nullptr) {
    struct Result {
        ib_query_result value{};
        ~Result() { if (value.release) value.release(value.owner); }
    };
    char error[IB_ERROR_SIZE]{};
    try {
        decltype(ib_host::query) callback = nullptr;
        decltype(ib_host::query_params) bound = nullptr;
        if (tag == Tag::Geometry) {
            if (!host || host->size < offsetof(ib_host, geometry) + sizeof(host->geometry) || !host->geometry)
                throw std::runtime_error("host geometry conversion unavailable");
            callback = host->geometry;
        } else if (tag == Tag::QueryPlan || tag == Tag::DescribePlan) {
            if (!host || host->size < offsetof(ib_host, describe_plan) + sizeof(host->describe_plan) ||
                !host->query_plan || !host->describe_plan)
                throw std::runtime_error("host table plans unavailable");
            callback = tag == Tag::QueryPlan ? host->query_plan : host->describe_plan;
        } else if (host) {
            if (tag == Tag::Query) callback = host->query;
            if (tag == Tag::Describe && host->size >= offsetof(ib_host, describe) + sizeof(host->describe))
                callback = host->describe;
            if (tag == Tag::Extract && host->size >= offsetof(ib_host, extract) + sizeof(host->extract))
                callback = host->extract;
            if (tag == Tag::QueryParams && host->size >= offsetof(ib_host, query_params) + sizeof(host->query_params))
                bound = host->query_params;
            if (tag == Tag::DescribeParams &&
                host->size >= offsetof(ib_host, describe_params) + sizeof(host->describe_params))
                bound = host->describe_params;
        }
        // A missing extraction callback is distinct from a parser error,
        // even when the parser reports "host SQL unavailable" itself.
        if (tag == Tag::Extract && !callback) {
            Writer w(Tag::Result);
            w.name(nullptr);
            return w.finish();
        }
        if (!callback && !bound) throw std::runtime_error("host SQL unavailable");
        Result result;
        auto &r = result.value;
        auto ok = bound ? bound(host->user, text.data(), text.size(), count, params, &r, error)
                        : callback(host->user, text.data(), text.size(), &r, error);
        if (ok != 1) {
            error[sizeof(error) - 1] = 0;
            throw std::runtime_error(*error ? error : "host operation failed without a message");
        }
        if (tag == Tag::DescribePlan && r.count) throw std::runtime_error("unexpected rows in table plan schema");
        if ((tag == Tag::Describe || tag == Tag::DescribeParams) && r.count)
            throw std::runtime_error("unexpected rows in prepared statement schema");
        if (tag == Tag::Geometry && (r.count != 1 || r.schema.count != 1 || !r.columns ||
            r.columns->type != IB_BLOB || !r.columns->valid || *r.columns->valid != 1 ||
            !r.columns->data || !static_cast<const ib_string *>(r.columns->data)->size))
            throw std::runtime_error("host geometry conversion expected a single WKB value");
        Writer w(Tag::Result);
        w.limit = max_schema;
        w.name("");
        auto &schema = r.schema;
        check(schema.count && schema.count <= max_columns && schema.columns && r.columns);
        w.word(schema.count);
        w.fields(schema.columns, schema.count);
        w.types(schema.types, schema.type_count);
        for (size_t i = 0; i < schema.count; ++i) {
            auto &field = schema.columns[i];
            check(field.name && field.type == r.columns[i].type);
            check(field.type < IB_NESTED(0) || field.type - IB_NESTED(0) < schema.type_count);
        }
        w.limit = max_frame;
        w.word(r.count);
        w.vectors(r.columns, schema.count, r.count);
        return w.finish();
    } catch (const std::exception &e) {
        std::snprintf(error, sizeof(error), "%s", *e.what() ? e.what() : "host operation failed");
    } catch (...) {
        std::snprintf(error, sizeof(error), "unknown host operation failure");
    }
    Writer w(Tag::Result);
    w.name(error);
    return w.finish();
}

// A package can ask during registration, or change databases with USE
// between two requests in the same callback. Read from the invoking
// session every time. A short descriptor has no catalog callback.
static Message catalog_reply(const ib_host *host) {
    Writer reply(Tag::Catalog);
    std::string names;
    try {
        if (host && host->size >= offsetof(ib_host, catalog) + sizeof(host->catalog))
            names = read_catalog(*host);
    } catch (...) {
        // Preserve the native -1 status without sending a partial list.
        reply.word(UINT64_MAX);
        return reply.finish();
    }
    reply.word(names.size());
    reply.bytes(names.data(), names.size());
    return reply.finish();
}

struct Reader {
    Storage &storage;
    size_t pos = 0;

    // While waiting for initialization or a callback, the parent services
    // synchronous SQL requests on the invoking thread. Inspect the tag before
    // allocating to apply separate limits for text and vector payloads.
    bool receive(int fd, Tag tag, const ib_host *host = nullptr) {
        auto &frame = storage.frame;
        check(frame.empty());
        for (;;) {
            uint64_t length;
            if (!read_all(fd, reinterpret_cast<unsigned char *>(&length), sizeof(length), tag == Tag::Request))
                return false;
            check(length >= sizeof(Tag) && length <= max_frame - sizeof(length));
            auto n = length - sizeof(Tag);
            Tag received;
            read_all(fd, reinterpret_cast<unsigned char *>(&received), sizeof(received));
            const bool nested = tag == Tag::Load || tag == Tag::Reply;
            if (nested && received == Tag::Catalog) {
                check(!n);
                transmit(fd, catalog_reply(host));
                continue;
            }
            if (nested && (received == Tag::QueryParams || received == Tag::DescribeParams)) {
                // Decode into a separate frame. The parameter slots borrow
                // these bytes until the synchronous host callback returns.
                Storage args;
                args.frame.resize(n);
                read_all(fd, args.frame.data(), n);
                Reader r{args};
                auto size = r.word(max_sql);
                std::string text(reinterpret_cast<const char *>(r.bytes(size)), size);
                check(text.find('\0') == std::string::npos);
                auto count = r.word(max_params);
                check(count);
                auto params = r.vectors(count, 1);
                r.done();
                for (size_t i = 0; i < count; ++i) check(params[i].type < IB_NESTED(0));
                transmit(fd, run_host(host, received, text, count, params));
                continue;
            }
            if (nested && (received == Tag::Query || received == Tag::Geometry || received == Tag::Extract ||
                           received == Tag::Describe || received == Tag::QueryPlan || received == Tag::DescribePlan)) {
                check(n <= (received == Tag::Geometry ? max_value : max_sql));
                std::string text(n, 0);
                read_all(fd, reinterpret_cast<unsigned char *>(text.data()), n);
                check(text.find('\0') == std::string::npos);
                transmit(fd, run_host(host, received, text));
                continue;
            }
            check(received == tag);
            if (tag == Tag::Load) check(length <= max_schema - sizeof(length));
            if (tag == Tag::Catalog) check(n <= sizeof(uint64_t) + max_catalog - 2);
            frame.resize(n);
            read_all(fd, frame.data(), n);
            return true;
        }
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

    const char *name(size_t max = 4096) {
        size_t n = word(max);
        if (!n) return nullptr;
        auto s = reinterpret_cast<const char *>(bytes(n));
        check(s[n - 1] == 0 && !std::memchr(s, 0, n - 1));
        return s;
    }

    template<class T>
    T *make(size_t n = 1) { return array<T>(storage.arena, n); }

    ib_field *fields(size_t n, size_t max = 4095) {
        check(n <= max);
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
        f.argc = word(IB_MAX_WIDE_ARGS);
        if (f.argc) {
            auto args = make<uint64_t>(f.argc);
            size_t n = f.argc * sizeof(uint64_t);
            std::memcpy(args, bytes(n), n);
            f.args = args;
        }
        f.result = word();
        f.flags = word();
        check(f.argc <= 64 || ((f.flags & IB_WIDE_ARGS) && parameters(f)));
        // The proxy installs the callback user pointer before host validation.
        check(f.kind == IB_TABLE || !(f.flags & IB_DYNAMIC_SCHEMA));
        check((f.flags & IB_DYNAMIC_SCHEMA) || !(f.flags & IB_TYPED_OPTIONS));
        check(!(f.flags & IB_PARAMETERS) || f.kind == IB_SCALAR || f.kind == IB_AGGREGATE);
        check(!(f.flags & IB_VARIADIC) || (f.argc && (f.kind == IB_SCALAR || f.kind == IB_AGGREGATE ||
                                                      (f.flags & IB_DYNAMIC_SCHEMA))));
        f.state_size = word();
        callbacks = word(bit(Op::Close) - 1);
        validate_descriptor(f, callbacks);
        if (f.kind != IB_TABLE && !(f.flags & IB_PARAMETERS)) return;
        if (parameters(f)) {
            auto wide = make<ib_wide_parameters>();
            auto table = &wide->base;
            auto t = &table->base;
            t->positional = word(f.argc);
            check(t->positional || !(f.flags & IB_VARIADIC));
            t->optional = word();
            if (f.flags & (IB_TYPED_OPTIONS | IB_PARAMETERS)) table->options = word();
            if (f.flags & IB_WIDE_ARGS) {
                wide->keyword_type = word();
                if (f.argc > 64) wide->tail = bytes(f.argc - 64);
            }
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

static void validate_catalog(const std::string &names) {
    if (names.empty()) return;
    if (names.size() > max_catalog - 2) throw std::runtime_error("catalog list exceeds 64 KiB");
    for (size_t start = 0; ; ) {
        auto end = names.find('\0', start);
        if (end == std::string::npos) end = names.size();
        if (end == start || end - start > 4095) throw std::runtime_error("invalid catalog name length");
        if (end == names.size()) return;
        start = end + 1;
    }
}

std::string read_catalog(const ib_host &host) {
    if (!host.catalog) return {};
    // Retry a short buffer once. A nonzero fill ensures we cannot mistake
    // an incomplete write for the required double NUL.
    std::string names(4096, '\1');
    int status = host.catalog(host.user, names.data(), names.size());
    if (!status) return {};
    if (status == -1) {
        names.assign(max_catalog, '\1');
        status = host.catalog(host.user, names.data(), names.size());
    }
    if (status != 1) throw std::runtime_error("invalid or oversized host catalog list");
    auto end = names.find("\0\0", 0, 2);
    if (!end || end == std::string::npos) throw std::runtime_error("invalid host catalog terminator");
    names.resize(end);
    validate_catalog(names);
    return names;
}

// An unrestricted request can include DDL anywhere in its batch. Invalidate
// lazy listings even when the worker cannot parse the host dialect.
static std::atomic<uint64_t> epoch{1};
uint64_t catalog_epoch() { return epoch.load(std::memory_order_relaxed); }
void invalidate_catalog() { epoch.fetch_add(1, std::memory_order_relaxed); }

static thread_local int query_fd = -1;
static thread_local std::string query_catalog;

QueryScope::QueryScope(int fd, const std::string &name) {
    check(query_fd == -1);
    query_catalog = name;
    query_fd = fd;
}

QueryScope::~QueryScope() {
    query_fd = -1;
    query_catalog.clear();
}

bool has_query_host() { return query_fd >= 0; }
std::string catalog() { return query_catalog; }

static bool invoke_host(Tag tag, const std::string &text, ib_query_result &result,
                        uint64_t count = 0, const ib_vector *params = nullptr) {
    if (!has_query_host())
        throw std::runtime_error(tag == Tag::Geometry ? "host geometry conversion unavailable" : "host SQL unavailable");
    if (text.find('\0') != std::string::npos) throw std::runtime_error("embedded NUL in host request");
    Message request;
    if (count) {
        check(count <= max_params && params);
        // Reject malformed native parameters locally. Once an invalid
        // validity byte reaches the parent it must close the stream.
        for (size_t i = 0; i < count; ++i)
            check(params[i].type < IB_NESTED(0) && params[i].valid && *params[i].valid <= 1);
        Writer w(tag);
        w.word(text.size());
        w.bytes(text.data(), text.size());
        w.word(count);
        w.vectors(params, count, 1);
        request = w.finish();
    }
    auto storage = std::make_unique<Storage>();
    std::string error;
    try {
        if (count) {
            transmit(query_fd, request);
            Message{}.swap(request);
        } else {
            // WKT can be as large as a vector slot. Send directly from the
            // caller's buffer instead of retaining another copy until reply.
            uint64_t header[]{sizeof(Tag) + text.size(), static_cast<uint64_t>(tag)};
            write_all(query_fd, reinterpret_cast<const unsigned char *>(header), sizeof(header));
            write_all(query_fd, reinterpret_cast<const unsigned char *>(text.data()), text.size());
        }
        Reader r{*storage};
        r.receive(query_fd, Tag::Result);
        auto message = r.name();
        if (!message && tag == Tag::Extract) {
            r.done();
            return false;
        }
        check(message);
        error = message;
        if (error.empty()) {
            ib_table_schema schema{};
            schema.count = r.word(max_columns);
            check(schema.count);
            schema.columns = r.fields(schema.count);
            schema.types = r.types(schema.type_count);
            check(r.pos <= max_schema);
            auto rows = r.word(max_frame);
            auto columns = r.vectors(schema.count, rows);
            for (size_t i = 0; i < schema.count; ++i)
                check(schema.columns[i].name && schema.columns[i].type == columns[i].type);
            r.done();
            result = {rows, schema, columns, [](void *p) { delete static_cast<Storage *>(p); }, storage.release()};
            return true;
        }
        r.done();
    } catch (...) {
        // A package may catch our exception. Never let a partially consumed
        // frame masquerade as the next request if it does.
        shutdown(query_fd, SHUT_RDWR);
        throw;
    }
    throw std::runtime_error(error);
}

void query(const std::string &sql, ib_query_result &result) {
    if (sql.size() > max_sql) throw std::runtime_error("host SQL exceeds 1 MiB");
    invoke_host(Tag::Query, sql, result);
}

bool extract(const std::string &sql, ib_query_result &result) {
    if (sql.size() > max_sql) throw std::runtime_error("host SQL exceeds 1 MiB");
    return invoke_host(Tag::Extract, sql, result);
}

static Tag parameter_tag(uint64_t count, bool describe) {
    if (count) return describe ? Tag::DescribeParams : Tag::QueryParams;
    return describe ? Tag::Describe : Tag::Query;
}

void query_params(const std::string &sql, uint64_t count, const ib_vector *params, bool describe,
                  ib_query_result &result) {
    if (sql.size() > max_sql) throw std::runtime_error("host SQL exceeds 1 MiB");
    auto tag = parameter_tag(count, describe);
    invoke_host(tag, sql, result, count, params);
}

void table_plan(const std::string &sql, bool execute, ib_query_result &result) {
    if (sql.size() > max_sql) throw std::runtime_error("host SQL exceeds 1 MiB");
    invoke_host(execute ? Tag::QueryPlan : Tag::DescribePlan, sql, result);
}

std::string geometry(const std::string &wkt) {
    if (wkt.size() > max_value) throw std::runtime_error("WKT exceeds 512 MiB");
    ib_query_result result{};
    invoke_host(Tag::Geometry, wkt, result);
    std::unique_ptr<void, decltype(result.release)> owner(result.owner, result.release);
    check(result.count == 1 && result.schema.count == 1 && result.columns->type == IB_BLOB && *result.columns->valid);
    auto &value = *static_cast<const ib_string *>(result.columns->data);
    check(value.size);
    return std::string(value.data, value.size);
}

// A private C++ package cannot hand a worker's C++ result to its own
// QueryResult methods. Forward the native callback table instead. Resolve
// the socket and catalog at call time, never on the package's own threads.
static int32_t host_catalog(void *, char *out, uint64_t capacity) noexcept {
    if (!has_query_host()) return 0;
    try {
        transmit(query_fd, Writer(Tag::Catalog).finish());
        Storage storage;
        Reader reply{storage};
        reply.receive(query_fd, Tag::Catalog);
        auto size = reply.word();
        if (!size || size == UINT64_MAX) {
            reply.done();
            return size ? -1 : 0;
        }
        auto data = reply.bytes(size);
        reply.done();
        if (!out || capacity < size + 2) return -1;
        std::memcpy(out, data, size);
        out[size] = out[size + 1] = 0;
        return 1;
    } catch (...) {
        // Do not reuse a stream with a partially consumed reply.
        shutdown(query_fd, SHUT_RDWR);
        return 0;
    }
}

static int32_t host_request(Tag tag, const char *text, uint64_t size, uint64_t count,
                            const ib_vector *params, ib_query_result *result, char *error) noexcept {
    if (!error) return 0;
    error[0] = 0;
    try {
        if (!has_query_host()) throw std::runtime_error("host SQL unavailable");
        if (!text || !result || result->release) throw std::runtime_error("invalid host SQL request");
        if (size > (tag == Tag::Geometry ? max_value : max_sql))
            throw std::runtime_error(tag == Tag::Geometry ? "WKT exceeds 512 MiB" : "host SQL exceeds 1 MiB");
        if (!invoke_host(tag, std::string(text, size), *result, count, params))
            throw std::runtime_error("host SQL extraction unavailable");
        // Raw callbacks do not supply a parsed statement kind.
        if (tag == Tag::Query || tag == Tag::QueryParams) invalidate_catalog();
        return 1;
    } catch (const std::exception &e) {
        std::snprintf(error, IB_ERROR_SIZE, "%s", e.what());
    } catch (...) {
        std::snprintf(error, IB_ERROR_SIZE, "host SQL request failed");
    }
    return 0;
}

template<Tag tag>
static int32_t host_text(void *, const char *text, uint64_t size, ib_query_result *result, char *error) {
    return host_request(tag, text, size, 0, nullptr, result, error);
}

template<bool describe>
static int32_t host_parameters(void *, const char *text, uint64_t size, uint64_t count, const ib_vector *params,
                               ib_query_result *result, char *error) {
    auto tag = parameter_tag(count, describe);
    return host_request(tag, text, size, count, params, result, error);
}

const ib_host *query_host() {
    static const ib_host host{
        sizeof(ib_host), nullptr, host_text<Tag::Query>, host_catalog, host_text<Tag::Describe>,
        host_text<Tag::Geometry>, host_text<Tag::Extract>, host_parameters<false>, host_parameters<true>,
        host_text<Tag::QueryPlan>, host_text<Tag::DescribePlan>
    };
    return has_query_host() ? &host : nullptr;
}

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
                  std::vector<uint64_t> &callbacks, Storage &storage, const ib_host *host) {
    Reader r{storage};
    r.receive(fd, Tag::Load, host);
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
    check(req.argc <= IB_MAX_WIDE_ARGS && (!req.tail || req.argc > 64));
    w.word(static_cast<uint64_t>(req.op));
    w.word(req.index);
    w.word(req.handle);
    w.word(req.other);
    w.word(req.result);
    w.word(req.present);
    w.word(req.count);
    w.word(req.argc);
    if (req.argc > 64) {
        w.word(req.tail != nullptr); // COPY batches carry columns, not parameter metadata.
        if (req.tail) w.bytes(req.tail, req.argc - 64);
    }
    w.word(req.expressions != nullptr);
    if (req.expressions) {
        for (size_t i = 0; i <= req.argc; ++i) {
            check(req.expressions[i]);
            w.name(req.expressions[i], max_sql);
        }
    }
    check(req.filters.size <= max_sql);
    w.word(req.filters.size);
    w.bytes(req.filters.data, req.filters.size);
    validate_catalog(req.catalog);
    w.word(req.catalog.size());
    w.bytes(req.catalog.data(), req.catalog.size());
    w.limit = max_schema;
    w.types(req.types, req.type_count);
    w.word(req.copy != nullptr);
    if (req.copy) {
        check(req.op == Op::Init && !req.argc && !req.count && !req.type_count);
        const auto &c = *req.copy;
        validate_copy(c);
        w.name(c.path, max_schema);
        w.word(c.from);
        w.word(c.schema.count);
        w.fields(c.schema.columns, c.schema.count);
        w.types(c.schema.types, c.schema.type_count);
        w.word(c.option_count);
        w.fields(c.options, c.option_count, max_params);
        w.limit = max_frame;
        w.vectors(c.values, c.option_count, 1);
    }
    w.limit = max_frame;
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
    req.result = r.word();
    req.present = r.word();
    req.count = r.word(max_frame);
    req.argc = r.word(IB_MAX_WIDE_ARGS);
    req.tail = req.argc > 64 && r.word(1) ? r.bytes(req.argc - 64) : nullptr;
    req.expressions = nullptr;
    if (r.word(1)) {
        auto names = r.make<const char *>(req.argc + 1);
        for (size_t i = 0; i <= req.argc; ++i) {
            names[i] = r.name(max_sql);
            check(names[i]);
        }
        req.expressions = names;
    }
    req.filters.size = r.word(max_sql);
    req.filters.data = req.filters.size ? reinterpret_cast<const char *>(r.bytes(req.filters.size)) : nullptr;
    auto length = r.word(max_catalog - 2);
    req.catalog.assign(reinterpret_cast<const char *>(r.bytes(length)), length);
    validate_catalog(req.catalog);
    req.types = r.types(req.type_count);
    check(r.pos <= max_schema);
    req.copy = nullptr;
    if (r.word(1)) {
        check(req.op == Op::Init && !req.argc && !req.count && !req.type_count);
        auto &c = *r.make<ib_copy>();
        c.path = r.name(max_schema);
        c.from = r.word(1);
        c.schema.count = r.word(max_columns);
        c.schema.columns = r.fields(c.schema.count);
        c.schema.types = r.types(c.schema.type_count);
        c.option_count = r.word(max_params);
        c.options = r.fields(c.option_count, max_params);
        check(r.pos <= max_schema);
        c.values = r.vectors(c.option_count, 1);
        req.copy = &c;
    }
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

void receive_reply(int fd, Reply &reply, Storage &storage, const ib_host *host) {
    Reader r{storage};
    r.receive(fd, Tag::Reply, host);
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
