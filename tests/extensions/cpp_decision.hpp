#pragma once

template<class Translate> void check_decision_actions(Translate translate) {
    using namespace ibcpp::grammar;
    auto has = [](const Reply &sql, const Text &expected) { return sql && sql->find(expected) != Text::npos; };
    auto rejects = [&](unsigned feature, const Text &query) {
        try { return !translate(feature, query); }
        catch (const std::runtime_error &) { return true; }
    };

    auto computed = translate(onnx, "select decision_yes_no ( 'q' given x + 1 , lower ( y ) , t . a :: int , "
                                    "x || 'z' , upper ( \"text\" ) , coalesce ( x , 0 ) )");
    assert(has(computed, R"sql(struct_pack("(x + 1)" := x + 1, "lower(y)" := lower ( y ), "CAST(t.a AS INTEGER)" := t . a :: int)sql"));
    assert(has(computed, R"sql("(x || 'z')" := x || 'z', "upper(""text"")" := upper ( "text" ), "COALESCE(x, 0)" :=)sql"));
    assert(has(translate(amox, "select * from t decide ( ask 'q' as ans given t . x , lower ( y ) )"),
               R"sql(amox_state(struct_pack("x" := t . x, "lower(y)" := lower ( y )))sql"));
    assert(rejects(onnx, "select decision_yes_no ( 'q' given x , t . X )"));
    assert(rejects(onnx, "select decision_yes_no ( 'q' given x + 1 , ( x + 1 ) )"));
    assert(rejects(amox, "select amox_choose ( 'q' among ( a , 'a' ) given x )"));
    assert(rejects(amox, "select * from t decide ( ask 'q' as x , ask 'p' as X_confidence given a )"));

    auto history = translate(forecast_call, "select * from t timestral_forecast ( v + 1 partition by lower ( k ) , "
                                            "id % 2 order by ts + 1 horizon 4 with history )");
    assert(has(history, R"sql(SELECT "lower(k)", "(id % 2)", ts, "value", forecast)sql"));
    assert(has(history, R"sql(lower ( k ) AS "lower(k)", id % 2 AS "(id % 2)", ts + 1 AS ts, v + 1 AS "value")sql"));
    assert(has(history, "GROUP BY lower ( k ) , id % 2"));
    assert(has(translate(forecast_call, "from t timestral_forecast ( v order by q99 horizon 3 with history )"),
               "q99 AS ts, v AS v"));
    assert(rejects(forecast_call, "select timestral_forecast ( v order by t horizon 1 with history )"));
    assert(rejects(forecast_call, "from t timestral_forecast ( v order by t horizon 1 horizon 2 )"));

    auto slots = translate(decide_sql, "decide sql ( select ? agg [ sum , avg ] ( ? metric [ * ] ) "
                                       "from ? tbl [ foo , main . bar ] t join ? b using ( id , c ) "
                                       "left join ? a on a . id = t . id where x = ? dept ( select id from d ) "
                                       "order by ? key [ x , y ] ? dir [ asc , desc ] )");
    assert(has(slots, "anofox_decide_compile_sql('select __anofox_slot_call(''agg'', ''sum,avg'', __anofox_slot_wildcard(''metric''))"));
    assert(has(slots, "__anofox_slot_table(''tbl'', ''foo'', ''main.bar'') t JOIN b ON __anofox_opt_join_using(''id'', ''c'')"));
    assert(has(slots, "left JOIN a ON __anofox_opt_join(a . id = t . id)"));
    assert(has(slots, "__anofox_slot_subquery(''dept'', (select id from d))"));
    assert(has(slots, "__anofox_slot_order(''dir'', ''ASC,DESC'', __anofox_slot_expr(''key'', x, y))"));
    assert(has(translate(decide_sql, "select * from ( decide 'q' select ? c [ 1 , 2 ] )"),
               "anofox_decide_query('q', template := 'select __anofox_slot_expr(''c'', 1, 2)')"));
    assert(has(translate(decide_sql, "decide 'q' parts ( a : ( select ? metric [ * ] ) ) combine ( select ? y : date )"),
               "combine := 'select __anofox_slot_typed(''y'', ''DATE'')'"));
    assert(has(translate(decide_sql, "select * from a join ? t [ b , c ] on a . id = t . id"),
               "join __anofox_slot_table('t', 'b', 'c') on"));
    assert(!translate(decide_sql, "select * from t where ? = 1 limit ?"));
    assert(!translate(decide_sql, "select * from t decide join u on t . id = u . id"));
    assert(!translate(decide_sql, "decide sql ( select ? x [ a , ] )"));
    assert(!translate(decide_sql, "decide sql ( select ? x ( delete from t ) )"));

    auto optional = lower(decide_sql, {{"select", 1}, {"x", 5}, {"from", 1}, {"t", 5}, {"where", 1},
        {"?", 4, true}, {"a", 5}, {"or", 1}, {"b", 5}, {"and", 1}, {"?", 4, true}, {"x", 5}, {"between", 1},
        {"?", 4}, {"from", 1}, {":", 4}, {"date", 1}, {"and", 1}, {"?", 4}, {"to", 1}, {":", 4}, {"date", 1},
        {"limit", 1}, {"?", 4, true}, {"?", 4}, {"n", 5}, {":", 4}, {"int", 1}});
    assert(optional == "select x from t WHERE __anofox_opt_where(a or b) AND __anofox_opt_and(x between "
                       "__anofox_slot_typed('from', 'DATE') and __anofox_slot_typed('to', 'DATE')) "
                       "LIMIT __anofox_opt_limit(__anofox_slot_typed('n', 'INT'))");
    auto query = translate(decide_sql, "select decide choice 'q' on t . x [ 'a' , 'b' ] with ( model = 'stub' ) "
                                        "from t where decide 'ok' > 0.5 order by decide score 's' [ 1 , 2 ] desc");
    assert(has(query, "anofox_decide_compile_query('select __anofox_inline_decide(''choice'', ''q'', t . x, "
                      "list_value(''a'', ''b''), \"model\" := ''stub'')"));
    assert(has(query, "__anofox_inline_decide(''binary'', ''ok'', NULL, NULL) > 0.5"));
    assert(has(query, "__anofox_inline_decide(''score'', ''s'', NULL, list_value(1, 2)) desc"));
    assert(translate(decide_sql, "select * from main . a as l decide join b r on 'match' with ( model = 'stub' )")
           == "select * FROM anofox_decide_join('main.a', 'b', 'match', \"model\" := 'stub')");
}
