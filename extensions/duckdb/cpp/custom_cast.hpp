#pragma once
#include "types.hpp"

namespace ibcpp::cast_abi {
using Owned = std::unique_ptr<void, Destroy>;
struct Local {
    void *client, *data;
};
struct Input {
    void *set, *info, *client;
    uint64_t location = UINT64_MAX;
    uint8_t stability = 0; // added in 2.0.1
};

struct Parameters {
    void *data;
    bool strict;
    std::string *error;
    void *source, *target, *local;
    uint64_t location;
    bool nullify_parent;
};
static_assert(sizeof(Parameters) == 64 && offsetof(Parameters, error) == 16);

using Cast = bool (*)(const void *, void *, uint64_t, Parameters &);
struct Bound {
    Cast function = nullptr;
    Owned (*init)(Local &) = nullptr;
    std::unique_ptr<void, Destroy> data;
    void *statistics = nullptr;
};
struct Current : Bound {
    uint8_t stability = 0;
};
static_assert(sizeof(Bound) == 32 && sizeof(Current) == 40);

template<class Result> using Bind = Result (*)(Input &, const LogicalType &, const LogicalType &);
}
