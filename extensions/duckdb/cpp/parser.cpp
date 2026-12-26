#include "parser.hpp"
#include "abi.hpp"
#include <mutex>

namespace ibcpp {
namespace {
// ParserCache::GetMatcher runs in the package. Its locks guard the default
// grammar and a separate LRU of grammars keyed by ordered extension names.
// The compiled grammar layout changed in 2.0.1, but neither patch exposes
// the grammar by value. Each control block runs its package's own deleter.
using Grammar = std::shared_ptr<void>;
using Names = std::vector<std::string>;
struct ParserCache {
    std::mutex base_lock;
    Grammar base;
    std::mutex extensions_lock;
    std::vector<std::pair<Names, Grammar>> extensions;
    std::mutex passthrough_lock;
    // PassthroughDialect inherits a virtual destructor from DialectExtension.
    std::unique_ptr<void, Destroy> passthrough;
};
static_assert(sizeof(ParserCache) == 192 && offsetof(ParserCache, base) == 48);
static_assert(offsetof(ParserCache, extensions) == 112 && offsetof(ParserCache, passthrough) == 184);
}

std::shared_ptr<void> make_parser_cache() {
    return std::make_shared<ParserCache>();
}
}
