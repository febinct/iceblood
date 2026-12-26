#pragma once
#include "abi.hpp"
#include <atomic>

namespace ibcpp {
// One set of registries per database, shared by its packages and clients.
std::shared_ptr<void> make_resource_services(Module &);
void check_resource_services(Module &, void *services);

// BufferHandle is moved and destroyed by the package. The shared handle
// owns both the file data and its charge against this worker's read budget.
struct FileRead {
    std::shared_ptr<void> handle;
    void *node;
};
static_assert(sizeof(FileRead) == 24);
std::shared_ptr<void> make_file_buffer_pool(uint64_t limit);
FileRead allocate_file_buffer(std::shared_ptr<void> manager, uint8_t tag, uint64_t size, bool disposable,
                              uint64_t limit, std::atomic<uint64_t> &usage, void *pool);
void unpin_file_buffer(void *manager, std::shared_ptr<void> &handle) noexcept;
}
