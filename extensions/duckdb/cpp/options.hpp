#pragma once
#include "types.hpp"

namespace ibcpp {
// Only settings and PRAGMAs may consult the host's SQL casts. Secret
// options must be convertible directly, without generating SQL or logs.
inline bool option_leaf(const LogicalType &type, bool secret) {
    if (!type.info) return false;
    if (!secret && (!type.alias().empty() || type.has_extension())) return false;
    switch (type.id()) {
    case 10: case 11: case 12: case 13: case 14: case 22: case 23:
    case 25: case 28: case 29: case 30: case 31:
        return true;
    case 26: return secret;
    case 15: case 16: case 19: case 20: case 27: case 32: case 33:
    case 49: case 50: case 54:
        return !secret;
    default: return false;
    }
}

inline bool supported_option(const LogicalType &type, bool secret = false) {
    if (option_leaf(type, secret)) return true;
    if (!type.info || !type.alias().empty() || type.has_extension() || type.physical() != 23) return false;
    if (type.id() == 101) return option_leaf(type.child(), secret);
    if (type.id() != 102) return false;
    auto entry = type.child();
    return entry.id() == 100 && entry.child_count() == 2 && option_leaf(entry.child(0), secret) &&
           (!secret || entry.child(0).id() == 25) && option_leaf(entry.child(1), secret);
}
}
