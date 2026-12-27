"""Run macro registration and expansion through the native dispatch queue."""

import sys

from check import cli


def checks(binary, library):
    run = cli(binary, library)
    result = run("select m_add(v, extra := 2) as a, m_multi() as b, m_multi(v, 3) as c "
                 "from m_add(3) order by v", [(7, "a;b", 15), (8, "a;b", 18), (9, "a;b", 21)])
    assert "partial:" not in result.stderr, result.stderr
    run("select typeof(m_multi(1, 2))", [("BIGINT",)])
    run("prepare q as select m_add(m_add(?)); execute q(32)", [(42,)])
    run("select m_cycle()", error="calls itself without an end")
    run("select m_multi(3)", error="don't fit the macro")
    run("create macro m_add(n) as n - 1; select m_add(42)", [(41,)])
    run("create macro m_add(n) as n - 1; drop macro m_add; select m_add(37)", [(42,)])
    run("drop macro m_add", error="there is no macro called m_add")

    bad = cli(binary, f"{library}=malformed")
    result = bad("select m_ok() as a, m_last() as b, abs(-5) as c, getvariable('bad') as d",
                 [(7, 11, 5, None)])
    assert result.stderr.count("partial:") == 7, result.stderr
    for reason in ("expected one CREATE MACRO", "duplicate extension macro m_ok",
                   "conflicts with a built-in", "invalid extension macro name", "invalid macro at byte"):
        assert reason in result.stderr, result.stderr


if __name__ == "__main__":
    checks(*sys.argv[1:])
