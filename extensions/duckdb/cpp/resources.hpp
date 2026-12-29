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

// Reservations account for memory allocated by the package itself. Track
// their balance separately so releases cannot refund a live file buffer.
struct BufferBudget {
    const uint64_t limit;
    std::atomic<uint64_t> used{0}, reserved{0};

    explicit BufferBudget(uint64_t maximum) : limit(maximum) {}
    void claim(uint64_t bytes);
    void reserve(void *pool, uint64_t bytes);
    void release(void *pool, uint64_t bytes);
};
FileRead allocate_file_buffer(std::shared_ptr<void> manager, uint8_t tag, uint64_t size, bool disposable,
                              BufferBudget &budget, void *pool);
void unpin_file_buffer(void *manager, std::shared_ptr<void> &handle) noexcept;
}
