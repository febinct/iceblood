#pragma once

#include "grammar_graph.hpp"

void check_peg() {
    using namespace ibcpp::grammar;
    auto words = [](const Text &sql) {
        Tokens tokens;
        for (size_t pos = 0; pos < sql.size();) {
            auto end = sql.find(' ', pos);
            auto word = sql.substr(pos, end - pos);
            int kind = word[0] == 39 ? 2 : word[0] >= '0' && word[0] <= '9' ? 3 :
                       word == ";" ? 7 : word.find_first_of("()[],.=:+*->") == 0 ? 4 : 5;
            tokens.push_back({word, kind});
            if (end == sql.npos) break;
            pos = end + 1;
        }
        return tokens;
    };
    struct Change {
        int kind;
        Text name, definition;
        duckdb::Cursor cursor;
    };
    peg::Program program;
    auto define = [&](const Text &production) {
        program.apply(Change{0, peg::Reader{production}.head(), production, {}});
    };
    define("Item <- Identifier / StringLiteral");
    define("Command <- ('SET' / 'SHOW') 'ALL'? List(Item) NumberLiteral*");
    auto accepts = [&](const Text &sql) {
        auto tokens = words(sql);
        Input in(tokens);
        peg::Match match{program, in};
        return match.rule("Command", 0) == in.end;
    };
    assert(accepts("set a"));
    assert(accepts("show all a , 'b' 1 2 ;"));
    assert(!accepts("show all a ,"));
    assert(!accepts("show all 'a' 2 x"));
    assert(!accepts("show"));
    define("Loop <- Loop / 'x'");
    auto one = words("x");
    Input input(one);
    bool refused = false;
    try { peg::Match{program, input}.rule("Loop", 0); } catch (const peg::Invalid &) { refused = true; }
    assert(refused);

    define("QwPgqVertex <- '(' Identifier ':' Identifier ')'");
    define("QwPgqEdge <- '[' Identifier ':' Identifier ']'");
    define("QwPgqStep <- '-' QwPgqEdge '->' QwPgqVertex");
    auto table = words("select * from graph_table ( g match ( p : Person ) - [ r : Knows ] -> ( q : Person ) "
                       "where q . id = 5 columns ( p . name , P . name as n , r . id ) ) as t");
    auto sql = graph_tables(Input(table), program);
    assert(sql == "select * from (SELECT qw_col0 AS \"name\", qw_col0 AS \"n\", qw_col1 AS \"id\" FROM "
                  "qw_graph_query('g', 'cypher', 'MATCH (p:Person)-[r:Knows]->(q:Person) RETURN "
                  "p.name AS qw_col0, r.id AS qw_col1, q.id AS qw_col2', pgq := "
                  "'v1|n:p:Person,e:r:Knows,n:q:Person|p.name,r.id,q.id') WHERE qw_col2 = 5) as t");
    auto invalid = words("from graph_table ( g match ( p : Person ) columns ( * ) )");
    assert(!graph_tables(Input(invalid), program));
    auto standalone = words("MATCH ( p ) RETURN 'a' ;");
    assert(graph_source(Input(standalone), "/* outside */ MATCH (p) /* keep */ RETURN 'a';") ==
           "SELECT * FROM qw_graph_query(current_setting('qw_selected_graph'), current_setting('qw_graph_dialect'), "
           "'MATCH (p) /* keep */ RETURN ''a''')");
    auto nested = words("select concat ( 'ok' , cast ( 'a' means 'b' as varchar ) ) means 'c'");
    assert(lower(predicates, nested) == "select rvbbit.means(concat ( 'ok' , cast ( rvbbit.means('a', 'b') as varchar ) ), 'c') ");
    auto tree = words("select semantic case on x when 'a' then case when 'a' means 'b' then 'y' else 'n' end end");
    auto value = lower(predicates | semantic_case, tree);
    assert(value && value->find("case when rvbbit.means('a', 'b') then") != Text::npos);
}
