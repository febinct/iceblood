#pragma once
#include "copy.hpp"
#include "vectors.hpp"
#include "copy_lake.hpp"
#include <functional>

namespace ibcpp { class Context; }
namespace ibcpp::copy {
struct Stream {
    virtual ~Stream() = default;
    virtual void write(ib_call &) = 0;
    virtual void finish() = 0;
};
struct Plan {
    std::unique_ptr<LakeCommit> lake;
    std::unique_ptr<Stream> stream;
    bool split = false;
    bool exclusive = false;
};
using Projection = std::function<std::unique_ptr<Chunk>(ib_call &)>;
void publish_split(const std::string &staged, const std::string &destination);
void check_destination(const std::string &path);
void publish_rewrites(Module &);
const char *rewrite_error(Module &, const std::string &name);
const Format &rewrite(Module &, Context &, const Format &, Info &, Columns &, Types &, Projection &, Plan &);
}
