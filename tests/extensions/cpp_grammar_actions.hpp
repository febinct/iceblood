#pragma once

// Input is the wire token stream from sql.statement_tokens(). Split only
// at spaces here so that each test spells out the intended token boundaries.
void check_grammar_actions() {
    using namespace ibcpp::grammar;
    auto translate = [](unsigned features, const Text &sql) {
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
        return lower(features, tokens);
    };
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
}
