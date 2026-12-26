#pragma once
#include "types.hpp"

namespace ibcpp {
// The type manager calls the parser directly. Registered cast providers
// run in the package before it consults the default binder.
LogicalType parse_type(const std::string &, void *client);
using CastBinder = void (*)();
CastBinder default_cast_binder(bool patch);
}
