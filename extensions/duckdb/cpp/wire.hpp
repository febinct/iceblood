#pragma once

#include "iceblood_extension.h"
#include <cstddef>
#include <memory_resource>
#include <string>
#include <vector>

namespace ibcpp::ipc {

enum class Op : uint64_t { Scalar, Init, Update, Combine, Finalize, Destroy, Close };
constexpr uint64_t bit(Op op) { return uint64_t{1} << static_cast<uint64_t>(op); }

struct Request {
    Op op = Op::Scalar;
    uint64_t index = 0, handle = 0, other = 0, count = 0, argc = 0;
    const ib_vector *args = nullptr;
    std::string catalog{};
    uint64_t type_count = 0;
    const ib_nested_type *types = nullptr;
    uint64_t result = 0; // resolved scalar result tag, zero for fixed signatures
    uint64_t present = 0; // IB_PARAMETERS, independent of the constant mask
    const ib_copy *copy = nullptr; // COPY init only
    const char *const *expressions = nullptr;
    const uint8_t *tail = nullptr;
    ib_string filters{}; // borrowed for dynamic table init
};

struct Reply {
    std::string error;
    uint64_t handle = 0, count = 0, columns = 0;
    const ib_vector *out = nullptr;
    ib_table_schema schema{};
};

size_t width(uint64_t type);
bool has_any(const ib_function &fn);
inline bool parameters(const ib_function &fn) {
    return (fn.flags & (IB_PARAMETERS | IB_DYNAMIC_SCHEMA)) != 0;
}
inline bool stateful(const ib_function &fn) {
    return fn.kind == IB_TABLE || fn.kind == IB_AGGREGATE || fn.kind == IB_COPY;
}
void validate_arguments(const Request &request, const ib_function &fn, const ib_extension &module);

// One owner per decoded descriptor or call. Variable-width values in copied
// output still borrow the frame, so retain it until the host calls release.
struct Storage {
    ib_vector *allocate(uint64_t type, uint64_t count);
    ib_vector *allocate(const ib_field *columns, uint64_t ncols, uint64_t count);

private:
    friend struct Reader;
    std::pmr::monotonic_buffer_resource arena;
    std::vector<unsigned char> frame;
};

// Only the worker thread running initialization or a callback can send
// synchronous queries. Do not let a background thread consume its reply.
struct QueryScope {
    explicit QueryScope(int fd, const std::string &catalog = {});
    ~QueryScope();
    QueryScope(const QueryScope &) = delete;
    QueryScope &operator=(const QueryScope &) = delete;
};
bool has_query_host();
uint64_t catalog_epoch();
void invalidate_catalog();
const ib_host *query_host();
// Current database first, then other visible names, separated by NUL.
// No trailing terminator. An empty string means no catalog is available.
std::string read_catalog(const ib_host &host);
std::string catalog();
// On success release result.owner via result.release. Throws on error.
void query(const std::string &sql, ib_query_result &result);
// False only when an older host does not supply the extraction callback.
bool extract(const std::string &sql, ib_query_result &result);
// One row of flat parameter vectors, in placeholder order. Describing a
// statement returns its schema without executing it.
void query_params(const std::string &sql, uint64_t count, const ib_vector *params, bool describe,
                  ib_query_result &result);
// A table replacement is exactly one read-only SELECT. A describe request
// returns the schema and never executes the replacement.
void table_plan(const std::string &sql, bool execute, ib_query_result &result);
// One WKT value in, one owned WKB value out.
std::string geometry(const std::string &wkt);

// Native errors are data. A protocol or transport failure throws and ends
// the connection. Only EOF between requests is a normal shutdown.
void send_load(int fd, const std::string &error, const ib_extension *extension);
void receive_load(int fd, std::string &error, ib_extension_with_types &extension,
                  std::vector<uint64_t> &callbacks, Storage &storage, const ib_host *host = nullptr);
using Message = std::vector<unsigned char>;
Message encode(const Request &request);
Message encode(const Reply &reply);
void transmit(int fd, const Message &message);
inline void send_request(int fd, const Request &request) { transmit(fd, encode(request)); }
bool receive_request(int fd, Request &request, Storage &storage);
inline void send_reply(int fd, const Reply &reply) { transmit(fd, encode(reply)); }
void receive_reply(int fd, Reply &reply, Storage &storage, const ib_host *host = nullptr);
void copy_output(const Reply &reply, ib_vector *out, uint64_t columns, uint64_t count);

} // namespace ibcpp::ipc
