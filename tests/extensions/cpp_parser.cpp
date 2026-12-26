// Exercise the package-visible cache and its ownership without linking a parser.
#include "context.hpp"
#include <cassert>
#include <mutex>
#include <optional>

using namespace ibcpp;
namespace {
using Grammar = std::shared_ptr<void>;
using Names = std::vector<std::string>;
using Matchers = std::vector<std::pair<Names, Grammar>>;
struct Dialect {
    bool &destroyed;
    explicit Dialect(bool &flag) : destroyed(flag) {}
    virtual ~Dialect() { destroyed = true; }
};

void check(bool legacy) {
    std::weak_ptr<void> base, extended;
    bool destroyed = false;
    {
        Module m;
        m.name = "parser";
        m.version = legacy ? "v2.0.0" : "v2.0.1";
        load_catalog(m, [](void *) {});
        auto offset = legacy ? 1856 : 1912;
        auto *cache = at<void *>(m.db, offset);
        assert(cache);
        {
            std::lock_guard<std::mutex> guard(at<std::mutex>(cache));
            auto &grammar = at<Grammar>(cache, 48);
            assert(!grammar);
            grammar = std::make_shared<int>(7);
            base = grammar;
        }
        {
            std::lock_guard<std::mutex> guard(at<std::mutex>(cache, 64));
            auto &matchers = at<Matchers>(cache, 112);
            assert(matchers.empty());
            matchers.emplace_back(Names{"first", "second"}, std::make_shared<int>(11));
            extended = matchers.back().second;
        }
        {
            std::lock_guard<std::mutex> guard(at<std::mutex>(cache, 136));
            auto &dialect = at<void *>(cache, 184);
            assert(!dialect);
            dialect = new Dialect(destroyed);
        }

        // One connection selects a grammar, then the database drops the
        // corresponding entry. The selection survives only on that client.
        {
            Context client(m), other(m);
            auto config = legacy ? 80 : 104;
            auto &selected = at<Grammar>(client.client(), config + 440);
            assert(!selected && !at<Grammar>(client.client(), config + 456));
            assert(!at<std::optional<std::string>>(client.client(), config + 376));
            auto &names = at<Names>(client.client(), config + 416);
            assert(names.empty());
            auto &matchers = at<Matchers>(cache, 112);
            names = matchers.front().first;
            selected = matchers.front().second;
            matchers.clear();
            assert(!extended.expired());
            assert(at<Names>(other.client(), config + 416).empty());
            assert(!at<Grammar>(other.client(), config + 440));
            auto *db = at<Grammar>(other.client(), 16).get();
            assert(at<Grammar>(at<void *>(db, offset), 48) == base.lock());
        }
        assert(extended.expired() && !base.expired() && !destroyed);
    }
    assert(base.expired() && destroyed);
}
}

int main() {
    check(true);
    check(false);
}
