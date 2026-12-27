// Exercise the package-visible cache and its ownership without linking a parser.
#include "context.hpp"
#include "grammar_actions.hpp"
#include "parser.hpp"
#include "statements.hpp"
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

void read_only() {
    auto select = simple_select("select t.a as a, 42, null, 'q''uote' from main.t as t");
    assert(select);
    auto &statement = at<duckdb::SelectStatement>(select.get());
    auto copy = statement.Copy();
    assert(copy->ToString() == statement.ToString());
    select.reset();
    assert(copy->ToString() == R"(SELECT "t"."a" AS "a", 42, NULL, 'q''uote' FROM "main"."t" AS "t")");
    assert(!simple_select("select 1 where false"));
    assert(!simple_select("select 1; select 2"));
    assert(!simple_select("select 1, ?"));
    assert(!simple_select("select distinct a from t"));

    using namespace grammar;
    assert(lower(scenario, {{"show", 1}, {"scenarios", 5}}) == "SELECT * FROM scenario_list()");
    assert(lower(scenario, {{"DIFF", 5}, {"SCENARIO", 5}, {"a", 5}, {"VS", 5}, {"b", 5}, {"ON", 1}, {"t", 5}})
           == "SELECT * FROM scenario_diff('a', 'b', 't')");
    assert(lower(semantic, {{"show", 1}, {"semantic", 5}, {"metrics", 5}})
           == "SELECT * FROM __semantic_view_show_members('METRIC', '', '', '')");
    assert(dax_statement({{"show", 1}, {"semantic", 5}, {"views", 1}}) == "show semantic views");
    assert(!dax_statement({{"drop", 1}, {"semantic", 5}, {"view", 1}, {"v", 5}}));
    assert(lower(predicates, {{"select", 1}, {"x", 5}, {"MEANS", 5}, {"'y'", 2}, {"above", 5}, {"0.4", 3}})
           == "select rvbbit.truth(x, 'y', 0.4) ");
    assert(lower(semantic_case, {{"select", 1}, {"semantic", 5}, {"case", 1}, {"on", 1}, {"x", 5},
                                {"when", 1}, {"'a'", 2}, {"then", 1}, {"'b'", 2}, {"end", 1}})
           == "select struct_extract(rvbbit.decision_tree(x, rvbbit.branch('a', rvbbit.leaf('b'), "
              "rvbbit.leaf('unmatched'), 0.5)), 'label') ");
    assert(lower(interval, {{"select", 1}, {"timestamp", 1}, {"'2020-02-29'", 2}, {"not", 1}, {"in", 1}, {"'2020'", 2}})
           == "select (NOT tick_in(timestamp '2020-02-29', '2020')) ");
    assert(lower(amox, {{"select", 1}, {"amox_yes_no", 5}, {"(", 4}, {"'q'", 2}, {"given", 5}, {"x", 5}, {")", 4}})
           == "select amox_yes_no(amox_state(x), 'q') ");
    assert(lower(onnx, {{"select", 1}, {"decision_choose", 5}, {"(", 4}, {"'q'", 2}, {"among", 5}, {"(", 4},
                       {"a", 5}, {",", 4}, {"b", 5}, {")", 4}, {"given", 5}, {"x", 5}, {")", 4}})
           == "select decision_choose(x, 'q', map(['a', 'b'], [NULL::VARCHAR, NULL::VARCHAR])) ");
    assert(lower(decide_sql, {{"decide", 5}, {"sql", 1}, {"(", 4}, {"select", 1}, {"'a'", 2}, {")", 4}})
           == "SELECT * FROM anofox_decide_compile_sql('select ''a''')");
    assert(!lower(interval, {{"select", 1}, {"position", 1}, {"(", 4}, {"'a'", 2}, {"in", 1}, {"'abc'", 2}, {")", 4}}));
    assert(!lower(predicates, {{"select", 1}, {"x", 5}, {R"("means")", 5}, {"'y'", 2}}));
    assert(!lower(scenario, {{"show", 1}, {"scenarios", 5}, {";", 7}, {"select", 1}, {"1", 3}}));
    assert(!lower(semantic, {{"drop", 1}, {"semantic", 5}, {"view", 1}, {"v", 5}}));
}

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
    read_only();
    check(true);
    check(false);
}
