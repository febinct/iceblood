#pragma once
#include "abi.hpp"

namespace ibcpp {
struct Value;
class Chunk {
public:
    explicit Chunk(const std::vector<Value> &values);
    Chunk(const Module &, const ib_vector *inputs, uint64_t argc, uint64_t count, uint64_t offset = 0,
          uint64_t constants = 0);
    Chunk(const Module &, const std::vector<uint64_t> &output_types, uint64_t count);
    Chunk(const Module &, void *state, uint64_t count);
    ~Chunk();
    void *chunk();
    void *vectors();
    void *vector(uint64_t i = 0);
    void *data(uint64_t i = 0);
    uint64_t size() const;
    void copy(ib_call &, uint64_t count, uint64_t out_offset = 0, uint64_t src_offset = 0) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
