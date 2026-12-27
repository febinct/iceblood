"""Exercise the native C ABI against a local Iceblood CLI. Requires Python 3 and a C11 compiler."""

import argparse
from pathlib import Path
import sys
import tempfile

from check import build, cli, native_checks
from native_arguments import check_arguments


def checks(binary, path):
    def configured(config):
        return cli(binary, f"{path}={config}", lifecycle=("native",))

    check_arguments(configured("arguments"))
    configured("arguments")("select function_name, function_type, parameters[1] as x, parameters[2] as y, "
                            "parameter_types[2] as t, varargs from duckdb_functions() "
                            "where extension_name='native' order by function_name",
                            [("arg_sum", "scalar", "x", "factor", "BIGINT", "BIGINT"),
                             ("arg_total", "aggregate", "x", "factor", "BIGINT", None),
                             ("arg_wide", "scalar", "x", "factor", "BIGINT", "BIGINT")])
    run = configured("")
    configured("volatile-agg")("select native_total(i) from range(4) t(i)", [(6,)])
    run("select native_shift(5::bigint)", [(7,)])
    configured("label=café = ok")("select native_shift(5::bigint)", [(12,)])

    # Argument positions and validity must survive compaction of a partially NULL batch.
    args = ", ".join("nullif(i, 3)" if j == 0 else f"i + {j}" for j in range(64))
    run(f"select native_many({args}) from range(9) t(i) order by i",
        [(None if i == 3 else sum((i + j) * (j + 1) for j in range(64)),) for i in range(9)])
    run("select native_bool(i = 1) as b, native_int((i * 4294967295 - 2147483648)::integer) as n, "
        "native_double(i::double - 0.25) as d, "
        "native_unsigned((18446744073709551615 - i)::ubigint) as u from range(2) t(i) order by i",
        [(False, -(2**31), -0.25, 2**64 - 1), (True, 2**31 - 1, 0.75, 2**64 - 2)])

    run("select native_text(s) as s, hex(native_blob(unhex(b))) as b from (values "
        "(0, '', ''), (1, 'café', '00FF00'), (2, null, null), "
        "(3, 'abcdefghijklmnop', '80FF0123456789ABCDEF001122334455')) t(i,s,b) order by i",
        [("", ""), ("café", "00FF00"), (None, None), ("abcdefghijklmnop", "80FF0123456789ABCDEF001122334455")])
    run("select hex(native_text('a' || chr(0) || 'b'))", [("610062",)])
    run("select count(*) from range(8193) t(i) "
        "where native_text('café-' || i::varchar) = 'café-' || i::varchar", [(8193,)])
    text_total = configured("text-total")
    text_total("select i % 2 as k, native_total(i) as s from range(9001) t(i) group by i % 2 order by k",
               [(k, str(sum(range(k, 9001, 2)))) for k in range(2)])
    text_total("select native_total(i) from range(0) t(i)", [(None,)])

    # Private callbacks do not shadow builtins or SQL aggregates with the same name.
    hooks = configured("hooks")
    hooks("select abs(-2), native_total(i) from range(3) t(i)", [(2, 3)])
    hooks("select private_hook('action', 'key', 'payload')", error="there is no function private_hook")
    hooks("select function_name, function_type from duckdb_functions() where extension_name='native' "
          "and function_name in ('private_hook','abs','native_total')", [("native_total", "aggregate")])
    run("select has_side_effects, stability, len(parameters) from duckdb_functions() "
        "where function_name='native_next'", [(True, "VOLATILE", 0)])

    # Every failure below must still release returned buffers and destroy initialized states.
    for phase in ("init", "combine", "finalize"):
        configured(f"fail-{phase}")("select native_total(i) from range(8193) t(i)", error="callback rejected")
    for kind, error in [
        ("blob", "invalid extension result string"), ("oversize", "extension result string exceeds 512 MiB"),
        ("vector", "replaced its output vector"),
    ]:
        configured(f"malformed-{kind}")("select native_shift(0::bigint)", error=error)

    # A compatible ABI prefix lets the loader call close even when registration fails.
    for config, error in [
        ("name", "empty extension name"), ("version", "extension version isn't UTF-8"),
        ("table", "invalid extension function table"), ("empty", "invalid extension function table"),
        ("identifier", "invalid function name"), ("kind", "unsupported extension function kind"),
        ("flags", "unsupported extension flags"),
        ("state", "invalid aggregate state size"), ("init", "missing init callback"),
        ("update", "missing update callback"), ("finalize", "missing finalize callback"),
        ("argc", "more than 64 arguments"), ("args", "invalid argument types"),
        ("hook-duplicate", "duplicate extension hook private_hook"),
        ("hook-state", "invalid hook descriptor"), ("hook-type", "invalid hook descriptor"),
        ("hook-flags", "invalid hook descriptor"),
        ("mixed", "duplicate extension function native_sub"),
    ]:
        configured(config)("select 1", error=error)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp).resolve() / ("native.dylib" if sys.platform == "darwin" else "native.so")
        build("native.c", Path(__file__).resolve().parents[2] / "include", path)
        native_checks(args.iceblood, path)
        checks(args.iceblood, path)
        print("ok Iceblood C ABI", flush=True)


if __name__ == "__main__":
    main()
