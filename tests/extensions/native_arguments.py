"""Verify argument order, omitted slots, literal masks and partial aggregate states."""


def check_arguments(run):
    run("select arg_sum(3) as a, arg_sum(factor := 5, X => 3) as b, "
        "arg_sum(2, 4, 8, factor := 3) as c, arg_sum(3, factor := null) as d",
        [(6, 15, 42, None)])
    args = ", ".join("1" for _ in range(63))
    run(f"select arg_sum({args}, factor := 4)", [(252,)])
    run(f"select arg_sum({args}, 1)", error="no overload")
    for count in (64, 129):
        wide = ", ".join("1" for _ in range(count))
        run(f"select arg_wide({wide}) as a, arg_wide({wide}, factor := 3) as b, "
            f"arg_wide({wide}, factor := null) as c", [(count * 2, count * 3, None)])
    run(f"select sum(arg_wide({wide}, i, factor := 3)) from range(8193) t(i)",
        [(3 * (129 * 8193 + sum(range(8193))),)])
    for call in ["arg_sum()", "arg_sum(1, x := 2)", "arg_sum(1, unknown := 1)", "arg_total(factor := 2)"]:
        run(f"select {call}", error="no overload")
    run("select arg_sum(1, factor := 2, FACTOR := 3)", error="duplicate argument")
    run("select arg_total(i) as a, arg_total(factor => 3, x := i) as b "
        "from range(8193) t(i)", [(2 * sum(range(8193)), 3 * sum(range(8193)))])
    run("select arg_total(i, factor := 3) from range(0) t(i)", [(0,)])
    run("select i % 2 as k, arg_total(x := i, factor := 5) filter (where i <> 1) as s "
        "from range(6) t(i) group by 1 order by 1", [(0, 30), (1, 40)])
