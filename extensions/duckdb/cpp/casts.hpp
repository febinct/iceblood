#pragma once
#include "types.hpp"

namespace ibcpp {
// The type manager calls the parser directly. Registered cast providers
// run in the package before it consults the default binder.
LogicalType parse_type(const std::string &, void *client);
std::string sql_name(const Module &, uint64_t tag);
// Non-null SetValue input. Decline unrelated or aliased types and throw on overflow.
bool cast_integer_value(const Value &, const LogicalType &target, ib_wide &result);
void publish_casts(Module &, void *map, void *cast_set, bool patch);
using CastBinder = void (*)();
CastBinder default_cast_binder(bool patch);

struct CastRegistry {
    struct Provider {
        CastBinder bind;
        std::unique_ptr<void, Destroy> info;
    };
    void *config = nullptr;
    Provider fallback{nullptr, nullptr};
    std::vector<Provider> providers;
    std::vector<std::pair<CastBinder, CastBinder>> combine_rules;
    void *map = nullptr;
    void *probe = nullptr;
    bool found = false;
};
static_assert(sizeof(CastRegistry) == 96 && offsetof(CastRegistry, map) == 72);
}
