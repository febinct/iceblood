#pragma once
#include "catalog.hpp"

namespace ibcpp {
// Ordered operator parameters, shared by optimizer observers and renderers.
struct ProfileExtra {
    std::vector<std::pair<std::string, std::string>> entries;
    Names<uint64_t> index;

    void add(std::string name, std::string value) {
        if (!index.emplace(name, entries.size()).second)
            throw std::runtime_error("duplicate extension profile field");
        entries.emplace_back(std::move(name), std::move(value));
    }
};
static_assert(sizeof(ProfileExtra) == 80);

struct Metrics {
    struct Descriptor { std::string name, type, description, unit; };
    std::mutex lock;
    std::vector<Descriptor> registered;
};
static_assert(sizeof(Metrics) == 72 && sizeof(Metrics::Descriptor) == 128);

void publish_profiling(Module &, const Names<std::shared_ptr<void>> &);
std::shared_ptr<void> make_profiler(Module &, void *client, bool standalone, bool renderer,
                                    bool &enabled, std::string &format, std::vector<std::string> &patterns,
                                    void *&active);
class Context;
// A renderer observing the query and its planner share client state.
Context *profile_context(Module &);
void profile_scan(void *client, const void *callbacks, void *bind, void *local, void *global, const std::string &name);
}
