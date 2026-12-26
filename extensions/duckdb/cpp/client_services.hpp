#pragma once
#include "abi.hpp"

namespace ibcpp {
// The caller owns the opener and its borrowing filesystem wrapper.
std::shared_ptr<void> make_file_opener(Module &, void *client = nullptr);
}
