#pragma once
#include "cpp_decision.hpp"

// Input is the wire token stream from sql.statement_tokens(). Split only
// at spaces here so that each test spells out the intended token boundaries.
void check_grammar_actions() {
    using namespace ibcpp::grammar;
    auto split = [](const Text &sql) {
        Tokens tokens;
        for (size_t i = 0; i < sql.size();) {
            auto j = sql.find(' ', i);
            auto word = sql.substr(i, j - i);
            int type = word[0] == 39 ? 2 : word[0] >= '0' && word[0] <= '9' ? 3 :
                       word == ";" ? 7 : word.find_first_of("()[],.=:+*") == 0 ? 4 : 5;
            tokens.push_back({word, type});
            if (j == sql.npos) break;
            i = j + 1;
        }
        return tokens;
    };
    auto translate = [&](unsigned features, const Text &sql) {
        return lower(features, split(sql));
    };
    check_decision_actions(translate);
    assert(translate(similarity, "select similarity score a against b using weighted tversky ( beta 2 , alpha 1 )")
           == "select weighted_tversky(a, b, 1, 2) ");
    assert(translate(similarity, "select similarity satisfies 'x' for y")
           == "select value_satisfies(y, parse_quantity('x')) ");
    assert(translate(similarity, "similarity search 'x' in main . t using wl kernel ( depth 2 ) top 5")
           == "SELECT * FROM find_similar_materials_wl_kernel('x', 5, bom_table := 'main.t', iterations := 2)");
    assert(!translate(similarity, "select similarity score a against b using weighted maxsim"));
    assert(!translate(similarity, "similarity search 'x' top 3 trailing"));
    assert(translate(scenario, "compare scenarios ( a , 'b' ) as ( select 'x' )")
           == "SELECT * FROM scenario_compare(['a', 'b'], 'select ''x''')");
    assert(translate(scenario, "select * from main . t at ( scenario => 's' )")
           == "select * from scenario_table('main.t', 's') AS t ");
    assert(!translate(scenario, "in scenario s ( delete from t )"));
    assert(!translate(scenario, "show scenarios ; drop scenario s"));
    assert(translate(semantic, "show semantic views like 'a%' in schema d . s")
           == "SELECT * FROM __semantic_view_show_views('d', 's') WHERE \"name\" ILIKE 'a%'");
    assert(translate(semantic, "show semantic dimensions in v for metric s . m")
           == "SELECT * FROM __semantic_view_show_dimensions_for_metric('', '', 'v', ['s', 'm'])");
    assert(!translate(semantic, "show semantic metrics in v for metric x"));
    assert(translate(decide_sql, "decide map sql from main . x into y")
           == "SELECT * FROM anofox_decide_map_columns('main.x', 'y')");
    assert(translate(decide_sql, "decide 'p' with ( model := 'x' ) select 'hi'")
           == "SELECT * FROM anofox_decide_query('p', \"model\" := 'x', template := 'select ''hi''')");
    assert(translate(decide_sql, "decide check summary on t ( a 'q' )")
           == "SELECT * FROM anofox_decide_check_summary('t', [struct_pack(\"name\" := 'a', \"rule\" := 'q')])");
    assert(!translate(decide_sql, "decide sql 'p' with ( x = 1 , )"));
    assert(!translate(decide_sql, "decide sql ( update t set x = 2 )"));
    assert(translate(forecast_call, "select timestral_forecast ( x order by t horizon 4 every 2 using model 'm' )")
           == "select timestral_forecast(t, x, 4, struct_pack(model := 'm', every := 2)) ");
    auto table = translate(forecast_call, "select * from t timestral_forecast ( x partition by g order by ts horizon 3 )");
    assert(table && table->find("timestral_forecast(ts, x, 3) AS __timestral_forecast FROM t GROUP BY g") != Text::npos);
    assert(!translate(forecast_call, "select timestral_forecast ( ts , x , 3 )"));
    assert(translate(amox, "select amox_yes_no ( 'q' given t . x , b + 1 as 'c' )")
           == "select amox_yes_no(amox_state(struct_pack(\"x\" := t . x, \"c\" := b + 1)), 'q') ");
    auto decision_table = translate(onnx, "select * from t decide ( ask 'q' as ans , choose 'm' among ( a , b ) as c given x )");
    assert(decision_table && decision_table->find("decision_yes_no(x, 'q') AS __decision_0") != Text::npos);
    assert(decision_table->find("struct_extract(__decision_1, 'probabilities') AS \"c_probabilities\"") != Text::npos);
    assert(!translate(onnx, "select * from t decide ( ask 'q' as ans )"));
    assert(translate(decision, "select decide tree for x || y from t") == "select rvbbit.run_tree('tree', x || y) from t");
    auto tree = translate(semantic_case, "select semantic case on a || b when 'k' then case when x then 'x' else 'y' end end");
    assert(tree && tree->find("rvbbit.leaf(case when x then 'x' else 'y' end)") != Text::npos);
    assert(yardstick_query("SELECT * FROM yardstick('SELECT ''a''')") == "SELECT 'a'");
    assert(!yardstick_query("SELECT * FROM other('SELECT 1')"));
    for (auto sql : {"SELECT * FROM yardstick('SELECT 1', 'warning')", "SELECT * FROM yardstick('SELECT 1') LIMIT 1"}) {
        bool rejected = false;
        try { yardstick_query(sql); } catch (const std::runtime_error &) { rejected = true; }
        assert(rejected);
    }
    assert(translate(similarity, "similarity search sql from items using containment with ( threshold = 0.8 )")
           == "SELECT 'SELECT * FROM find_similar_materials_jaccard(10, materials_table := ''items'', mode := ''containment'', threshold := 0.8)' AS \"sql\"");
    assert(translate(similarity, "similarity analogs of from ids movements m in bom")
           == "SELECT * FROM cold_start_analogs(5, materials_table := 'ids', bom_table := 'bom', movements_table := 'm')");
    assert(translate(similarity, "similarity predecessors from ids")
           == "SELECT * FROM infer_predecessors(materials_table := 'ids')");
    assert(translate(similarity, "bom explode 'p' from h , c depth 1")
           == "SELECT * FROM bom_explosion_1level('p', 'h', 'c')");
    assert(translate(similarity, "similarity bom fingerprint 'x'")
           == "SELECT * FROM wl_fingerprint('x', 3, 'bom_items')");
    assert(translate(similarity, "similarity movements from t min quantity 8")
           == "SELECT * FROM filter_recent_movements('t', 365, 8)");
    assert(translate(similarity, "select similarity score a against b using coverage kernel with ( t := f ( x , y ) )")
           == "select coverage_kernel(a, b, struct_pack(\"t\" := f ( x , y ))) ");
    assert(translate(similarity, "select similarity satisfies 'x' for y lang l with ( default_bound = 2 )")
           == "select value_satisfies(y, parse_quantity('x', l), NULL, 0.02, 0.05, 2) ");
    assert(translate(similarity, "select similarity aas from coverage ( q , c , s , r ) prefix 'abc'")
           == "select coverage_result_to_aas(q, c, s, r, 'abc') ");
    assert(translate(similarity, "select similarity fuse ( textual a ) weights ( textual 1 )")
           == "select fuse_embeddings(NULL::FLOAT[256], a, NULL::FLOAT[128], struct_pack(structural := 0.0, textual := 1, transactional := 0.0)) ");
    assert(!translate(similarity, "similarity analogs from ids top 2 top 3"));
    assert(!translate(similarity, "similarity search 'x' with ( t = 1 , T = 2 )"));
    assert(!translate(similarity, "select similarity satisfies x for y units u"));
    assert(!translate(similarity, "select similarity satisfies x for y with ( typo = 1 )"));
    assert(!translate(similarity, "select similarity fuse ( textual a ) weights ( 1 , 2 )"));
    assert(!translate(similarity, "bom convert i to components source 's'"));
    assert(translate(scenario, "create materialized scenario s from a comment 'O''Neil'")
           == "SELECT * FROM scenario_create('s', 'O''Neil', mode := 'materialized', from_scenario := 'a')");
    assert(translate(scenario, "alter scenario s add keys ( main . t ( x , y ) , other . t ( id ) )")
           == "SELECT * FROM scenario_refresh('s', key_columns := map(['t', 'other.t'], [['x', 'y'], ['id']]))");
    assert(translate(scenario, "alter scenario s freeze") == "SELECT * FROM scenario_freeze('s')");
    assert(translate(scenario, "unfreeze scenario s") == "SELECT * FROM scenario_unfreeze('s')");
    assert(translate(scenario, "drop scenario if exists s") == "SELECT * FROM scenario_drop('s', if_exists := true)");
    assert(translate(scenario, "what if ( update t set x = 'a' ) compare ( select x from t )")
           == "SELECT * FROM scenario_what_if('update t set x = ''a''', 'select x from t', compare := true)");
    assert(!translate(scenario, "what if ( drop table t ) select x from t"));
    assert(!translate(scenario, "what if ( delete from t ) compare ( insert into t values ( 1 ) )"));
    assert(!translate(scenario, "create scenario s with keys ( t ( a ) , main . t ( b ) )"));
    assert(!translate(scenario, "create scenario s over remote"));
    assert(!translate(scenario, "create scenario s attach"));
    assert(!translate(scenario, "merge scenario s"));
    assert(!translate(scenario, "select * from ( drop scenario s )"));
    assert(!translate(scenario, "create scenario s from a from b"));
    assert(dax_statement(split("with v as ( select * from ( show semantic views ) ) select * from v")));
    assert(dax_statement(split("select agg ( orders ) from model")));
    assert(!dax_statement(split("with c as ( select * from t ) delete from t")));
    assert(!dax_statement(split("create semantic view v from 'remote'")));
    assert(!dax_statement(split("select * from v ; drop semantic view v")));
    auto compiler = [&](const Text &sql) { return semantic_compiler(Input(split(sql))); };
    assert(compiler("create semantic view v tables ( t )") == "semantic_layer_peg_parse");
    assert(compiler("drop semantic view if exists v") == "semantic_layer_peg_parse");
    assert(compiler("select * from semantic view ( v metrics n )") == "semantic_view_sql");
    assert(!compiler("create semantic view db . schema . v tables ( t )"));
    assert(!compiler("alter semantic view v refresh materialization m"));
    assert(!compiler("drop semantic view v ; select * from t"));
    Text warning;
    auto report = [&](const Text &message) { warning += message; };
    assert(yardstick_query("SELECT * FROM yardstick('SELECT 1', 'can''t preserve filter')", report) == "SELECT 1");
    assert(warning == "can't preserve filter");
    warning.clear();
    bool invalid = false;
    try { yardstick_query("SELECT * FROM yardstick('SELECT 1', 'warn', 'extra')", report); }
    catch (const std::runtime_error &) { invalid = true; }
    assert(invalid && warning.empty());
}
