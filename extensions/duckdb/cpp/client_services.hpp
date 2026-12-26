#pragma once
#include "abi.hpp"

namespace ibcpp {
namespace http { struct Settings; }
// Each request owns its settings and may retain its client's logger.
void populate_http_params(Module &, void *client, http::Settings &);

// The caller owns the opener and its borrowing filesystem wrapper.
std::shared_ptr<void> make_file_opener(Module &, void *client = nullptr);
}
