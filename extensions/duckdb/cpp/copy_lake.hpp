#pragma once
#include "copy.hpp"

namespace ibcpp::copy {
struct Plan;
struct LakeCommit {
    uint64_t rows = 0;
    virtual ~LakeCommit() = default;
    virtual void commit() = 0;
};

bool lake_writer(Module &, const Format &, const std::string &);
std::string bind_lake(Module &, const Format &, const std::string &, const std::string &, Options);
bool open_lake(Module &, const Format &, Info &, Plan &);
}
