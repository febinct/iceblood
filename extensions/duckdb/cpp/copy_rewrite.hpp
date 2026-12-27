#pragma once
#include "copy.hpp"
#include "vectors.hpp"
#include <functional>

namespace ibcpp::copy {
using Projection = std::function<std::unique_ptr<Chunk>(ib_call &)>;
const char *rewrite_error(Module &, const std::string &name);
const Format &rewrite(Module &, void *client, const Format &, Info &, Columns &, Types &, Projection &);
}
