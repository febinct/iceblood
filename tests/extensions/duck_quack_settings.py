"""Compare VARCHAR[] setting callbacks in the signed rusty_quack package."""

import sys

from check import cli
from host_query import script


def checks(run):
    run("select typeof(current_setting('quack_emojis')) as t, len(current_setting('quack_emojis')) as n",
        [("VARCHAR[]", 3)])
    values = ["a,b", "x'y", "NULL", "", "a\\b", "é", 'a"b', " x "]
    literal = ", ".join("'" + item.replace("'", "''") + "'" for item in values)
    set_list = f"set quack_emojis = [{literal}]; "
    columns = ", ".join(f"current_setting('quack_emojis')[{i}] as v{i}" for i in range(1, len(values) + 1))
    run(set_list + "select " + columns, [tuple(values)])
    run(set_list + "select name, icon from rusty_quack(['hi', 'bye']) order by name",
        [("bye", "a,b"), ("hi", "x'y")])
    run("set quack_emojis = '[first, \"x,y\"]'; select current_setting('quack_emojis')[2]", [("x,y",)])
    run(set_list + "reset quack_emojis; select len(current_setting('quack_emojis'))", [(3,)])
    run("set quack_emojis = null", error="The emojis must not be NULL")
    run("set quack_emojis = []", error="The emojis must not be empty")
    run("set quack_emojis = ['ok', null]", error="The emojis must not contain NULL values")


if __name__ == "__main__":
    binary, bridge, package = sys.argv[1:]
    plugin = f"{bridge}={package}"
    checks(cli(binary, plugin))
    script(binary, plugin, [
        "set quack_emojis = ['keep']", "set quack_emojis = [null]",
        "select current_setting('quack_emojis')[1] as id",
    ], [("keep",)], error="The emojis must not contain NULL values")
