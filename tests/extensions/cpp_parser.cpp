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

void replacement_arguments() {
    auto statement = select_statement(
        "select * from (select * from read_csv_auto(['x'], delim := '|', header := true)) t");
    assert(statement);
    auto expected = statement->ToString();
    auto from = [](void *stmt) { return at<void *>(at<void *>(stmt, 120), 144); };
    auto *outer = from(statement.get());
    auto *table = from(at<void *>(outer, 104));
    struct Argument {
        std::string name;
        void *expression;
    };
    auto &args = at<std::vector<Argument>>(at<void *>(table, 104), 120);
    assert(args.size() == 3);
    // A package constructing a call from aliased expressions can leave
    // FunctionArgument::name empty. Keep the explicitly named option too.
    args[1].name.clear();
    name_table_arguments(outer);
    assert(statement->ToString() == expected);
    args[2].name.clear();
    name_table_arguments(table);
    assert(statement->ToString() == expected);

    auto rejects = [&](const char *what) {
        try {
            name_table_arguments(outer);
            assert(false);
        } catch (const std::runtime_error &e) {
            assert(e.what() == std::string(what));
        }
    };
    args[1].name.clear();
    at<std::string>(args[1].expression, 16).push_back('\0');
    rejects("invalid C++ replacement argument name");
    at<uint8_t>(args[1].expression, 56) = 8;
    rejects("cannot render a C++ POINTER argument");
}

void read_only() {
    auto select = simple_select("select t.a as a, 42, null, 'q''uote' from main.t as t");
    assert(select);
    auto &statement = at<duckdb::SelectStatement>(select.get());
    auto copy = statement.Copy();
    assert(copy->ToString() == statement.ToString());
    select.reset();
    assert(copy->ToString() == R"(SELECT "t"."a" AS "a", 42, NULL, 'q''uote' FROM "main"."t" AS "t")");
    auto copied = [](const std::string &sql) {
        auto original = simple_select(sql);
        assert(original);
        auto copy = at<duckdb::SelectStatement>(original.get()).Copy();
        auto rendered = at<duckdb::SelectStatement>(original.get()).ToString();
        original.reset();
        assert(copy->ToString() == rendered);
        return rendered;
    };
    assert(copied("select 1 where false") == "SELECT 1 WHERE false");
    assert(copied("select distinct a from t") == R"(SELECT DISTINCT "a" FROM "t")");
    assert(copied("select t.* from db.s.t t where x > 1 and y is not null order by t.x desc nulls first limit 3 offset 1")
           == R"sql(SELECT "t".* FROM "db"."s"."t" AS "t" WHERE (("x" > 1) AND ("y" IS NOT NULL)) ORDER BY "t"."x" DESC NULLS FIRST LIMIT 3 OFFSET 1)sql");
    assert(copied("select a + b * 2 as n, f(g(1), v := 'x') from t")
           == R"sql(SELECT ("a" + ("b" * 2)) AS "n", "f"("g"(1), "v" := 'x') FROM "t")sql");
    assert(copied("select 1 + 2 /* a /* nested */ block */ * 3; -- end") == "SELECT (1 + (2 * 3))");
    assert(copied("select count(*) from mesh_links()")
           == R"sql(SELECT "count_star"() FROM "mesh_links"())sql");
    copied("with x(i) as materialized (select 1) select * from x union all select 2 order by 1");
    copied("select * from (values (1), (2)) t(i) left join (select 2 as i) s using (i) where t.i in (1, 2)");
    copied("from t join r on t.id = r.id select t.a, sum(distinct x) filter (where ok) group by t.a having sum(x) > 0");
    copied("select case when i between 2 and 4 then coalesce(x, -2.1e3) else try_cast(y as decimal(8,2)) end from t");
    copied("select (select max(j) from y) from x where exists (select 1 from y where x.i = y.j)");
    copied("select [1, 2, 3][1]::bigint, date '2024-01-01' where 1 not in (select n from q)");
    copied("select distinct on (i) i from range(10) t(i) order by i");
    copied("select * from mesh_status() where 1 = 1");
    copied("select quack_mesh_version(), mesh_active_tx_count()");
    assert(!simple_select("select 1 where"));
    assert(!simple_select("select f(1, ) from t"));
    assert(copied("select row_number() over () from t") == R"sql(SELECT "row_number"() OVER () FROM "t")sql");
    copied("select lag(i, 1, 0 ignore nulls) over (partition by k order by j desc nulls last) from x");
    copied("select sum(distinct i order by j) filter (where i>0) over (order by j groups between 1 preceding "
           "and 2 following exclude ties) from x");
    copied("select first(i respect nulls) over (w range between 1 preceding and unbounded following) "
           "from x window w as (order by i)");
    copied("select (select rank() over w from x window w as (order by s)), count(*) over w "
           "from y window w as (partition by k) qualify row_number() over w > 0 order by rank() over w");
    copied("with recursive x(i) as (select 1 union all select i+1 from x where i<3) "
           "select list_transform([i, i+1], lambda x: x+1) from x");
    copied("select (a,b), list_transform([1,2], lambda x, i: x+i), list_filter([2,3], x -> x>2)");
    copied("select case i when 1 then {'x': [i, i+1]}.x[1:2] else [2,3][:1] end, map {'a':i} from x");
    copied("select 1 union select 2 intersect select 3 except all (select 4 union all select 5)");
    copied("select t.i from t asof left join u on t.i >= u.i");
    copied("select * from t, lateral (select t.i as i) u");
    copied("select * from t natural join u positional join v");
    assert(copied("select grouping(i), count(*) from t group by grouping sets ((i),())")
           == R"sql(SELECT GROUPING("i"), "count_star"() FROM "t" GROUP BY GROUPING SETS (("i"), ()))sql");
    copied("select a, b, c from x group by rollup(a, b), cube(c)");
    assert(!simple_select("select * from x group by cube(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p)"));
    assert(!simple_select("select rank() over unknown from t"));
    assert(!simple_select("select sum(i) over (order by i rows between current row and 1 preceding) from t"));
    assert(!simple_select("select rank() over w from x window w as (), w as ()"));
    assert(!simple_select("select row_number() over (partition by row_number() over ()) from t"));
    assert(!simple_select("select sum(i) over w from (select i from x window w as ()) q"));
    assert(!simple_select("with recursive q as (select 1 union all select 2 limit 1) select * from q"));
    assert(!simple_select("select 1, 'open"));
    assert(!simple_select("select (select 1; select 2)"));
    assert(copied("select * from (select ? as x) s") == R"sql(SELECT * FROM (SELECT $1 AS "x") AS "s")sql");
    assert(!simple_select("select * from t join u"));
    assert(!simple_select("select 1 /* open"));
    assert(!simple_select("select " + std::string(120, '(') + "1" + std::string(120, ')')));
    assert(!simple_select("select 1; select 2"));
    assert(copied("select 1, ?") == "SELECT 1, $1");
    auto params = simple_select("with x as (select ? as i) select sum(i+?) over w from x window w as (order by ?)");
    assert(params);
    auto bound = at<duckdb::SelectStatement>(params.get()).Copy();
    params.reset();
    assert(bound->anonymous && bound->parameters.size() == 3 && bound->parameters.at("3") == 3);
    assert(bound->ToString() == R"sql(WITH "x" AS (SELECT $1 AS "i") SELECT "sum"(("i" + $2)) OVER (ORDER BY $3) FROM "x")sql");
    params = simple_select("select $2, $1, $2");
    assert(params);
    bound = at<duckdb::SelectStatement>(params.get()).Copy();
    assert(bound->anonymous && bound->parameters.size() == 2 && bound->parameters.at("2") == 2);
    params = simple_select("select $Param, $PARAM, $other");
    assert(params);
    bound = at<duckdb::SelectStatement>(params.get()).Copy();
    assert(!bound->anonymous && bound->parameters.size() == 2 && bound->parameters.at("other") == 2);
    assert(!simple_select("select $0"));
    assert(!simple_select("select $1, $name"));
    assert(!simple_select("select $9999999999999999999999999"));
    assert(parsed_expression_name("t.n") == "n");
    assert(parsed_expression_name("case when a then 1 else 2 end") == R"sql(CASE  WHEN ("a") THEN (1) ELSE 2 END)sql");
    assert(!parsed_expression_name("a as b"));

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
           == "@tick");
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

#include "cpp_peg.hpp"

void check_grammar_actions();

int main() {
    check_peg();
    check_grammar_actions();
    replacement_arguments();
    read_only();
    check(true);
    check(false);
}

#include "cpp_grammar_actions.hpp"
