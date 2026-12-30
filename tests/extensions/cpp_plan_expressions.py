"""Exercise typed scalar and window plans through a real C++ hook."""


def checks(run):
    captured = "select list_transform([i,i+1],lambda x: x+i)[2] as {}, j from (values (2::bigint, 8::bigint)) t(i,j)"
    run(captured.format("change_capture"), [(11, 8)])
    for alias in ("bad_lambda_body", "bad_lambda_slot"):
        run(captured.format(alias), error="unsupported C++ logical plan rewrite")
    gather = "select string_agg(distinct s, '|' order by s) as {} from (values ('b'),('a'),('b')) t(s)"
    run(gather.format("copy_gather"), [("a|b",)])
    run(gather.format("bad_gather"), error="invalid extension projection rewrite")
    for sql, expected in (
        ("select list(distinct s order by s) as cities from (values ('York'),('Paris'),('York')) t(s)",
         [("[Paris, York]",)]),
        ("select string_agg(s, ':|' order by i) filter (where i > 1) as cities "
         "from (values (2, 'Paris'),(1, 'Rome'),(3, 'York')) t(i,s)", [("Paris:|York",)]),
        ("select list_transform([i,i+1],lambda x: x+i)[2] as a from range(2) t(i) order by i", [(1,), (3,)]),
        ("select list_transform([i,i+1],lambda x,k: x+i+k)[2] as a, "
         "list_filter([i,i+1],lambda x: x>i)[1] as b from range(2) t(i) order by i", [(3, 1), (5, 2)]),
        ("select list_reduce([i,i+1],lambda acc,x: acc+x+i) as a, "
         "list_reduce([i,i+1],lambda acc,x,k: acc+x+k, 4::bigint) as b from range(2) t(i) order by i",
         [(1, 8), (4, 10)]),
        ("select cpp_identity([i, null])[1] as n from range(2) t(i) order by i", [(0,), (1,)]),
        ("select lag(i, i + 1, 9::bigint) over (order by i) as l, "
         "nth_value(i, 1) over (order by i groups between 1 preceding and current row exclude current row) as n "
         "from range(3) t(i) order by i", [(9, None), (9, 0), (9, 1)]),
        ("select max(i) over (order by i rows between i preceding and current row exclude current row) as m "
         "from range(3) t(i) order by i", [(None,), (0,), (1,)]),
    ):
        result = run(sql, expected)
        for phase in ("post_bind", "pre_optimize", "optimize"):
            assert f" {phase} callback 0" in result.stderr, result.stderr
            assert f" {phase} unsupported " not in result.stderr, result.stderr
