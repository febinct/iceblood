#pragma once
#include "abi.hpp"

namespace ibcpp {
struct Value;
struct LogicalType;
class Chunk {
public:
    explicit Chunk(const std::vector<Value> &values, const std::vector<uint64_t> *tags = nullptr,
                   uint64_t count = 1);
    Chunk(const Module &, const ib_vector *inputs, uint64_t argc, uint64_t count, uint64_t offset = 0,
          uint64_t constants = 0, const std::vector<LogicalType> *logical = nullptr,
          const std::vector<const Value *> *defaults = nullptr,
          const std::vector<uint8_t> *extra = nullptr);
    Chunk(const Module &, const std::vector<uint64_t> &output_types, uint64_t count,
          const std::vector<LogicalType> *logical = nullptr);
    Chunk(const Module &, void *state, uint64_t count);
    ~Chunk();
    void *chunk();
    void *detach();
    void move_to(void *output);
    void *vectors();
    void *vector(uint64_t i = 0);
    void *data(uint64_t i = 0);
    uint64_t size() const;
    void append_constant(const Value &);
    void expand_last_struct();
    void truncate(size_t columns);
    void cast(size_t column, const LogicalType &target, Value (*convert)(const Value &, const LogicalType &));
    void project(ib_call &, size_t column, uint64_t offset, const LogicalType &result) const;
    void copy(ib_call &, uint64_t count, uint64_t out_offset = 0, uint64_t src_offset = 0,
              const std::vector<uint64_t> *projection = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
// The package owns the allocation after detach. Its destructor hook only
// releases the chunk's columns and caches.
void destroy_chunk(void *);
// Borrow the lanes and child vectors for the lifetime of this flat chunk.
struct FlatColumn {
    const void *data;
    const uint64_t *validity;
    uint64_t count, width;
    std::vector<const void *> children;
};
FlatColumn flat_column(const void *vector);
Value vector_value(const void *, uint64_t row);
void set_vector_value(void *, uint64_t row, const Value &);
Value chunk_value(const void *, uint64_t col, uint64_t row);
}
