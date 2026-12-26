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
};

struct Reply {
    std::string error;
    uint64_t handle = 0, count = 0, columns = 0;
    const ib_vector *out = nullptr;
    ib_table_schema schema{};
};

size_t width(uint64_t type);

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

// Native errors are data. A protocol or transport failure throws and ends
// the connection. Only EOF between requests is a normal shutdown.
void send_load(int fd, const std::string &error, const ib_extension *extension);
void receive_load(int fd, std::string &error, ib_extension_with_types &extension,
                  std::vector<uint64_t> &callbacks, Storage &storage);
using Message = std::vector<unsigned char>;
Message encode(const Request &request);
Message encode(const Reply &reply);
void transmit(int fd, const Message &message);
inline void send_request(int fd, const Request &request) { transmit(fd, encode(request)); }
bool receive_request(int fd, Request &request, Storage &storage);
inline void send_reply(int fd, const Reply &reply) { transmit(fd, encode(reply)); }
void receive_reply(int fd, Reply &reply, Storage &storage);
void copy_output(const Reply &reply, ib_vector *out, uint64_t columns, uint64_t count);

} // namespace ibcpp::ipc
