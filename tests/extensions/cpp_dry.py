"""Check the signed dryrun function against Iceblood's Parquet metadata."""

import argparse
from pathlib import Path
import tempfile

from check import cli


def quote(value):
    return "'" + str(value).replace("'", "''") + "'"


def checks(binary, bridge, package):
    run = cli(binary, f"{bridge}={package}")
    with tempfile.TemporaryDirectory() as folder:
        a = quote(Path(folder, "day-a.parquet"))
        b = quote(Path(folder, "day-b.parquet"))
        glob = quote(Path(folder, "day-*.parquet"))
        for path, start in [(a, 0), (b, 10)]:
            run(f"copy (select i as id, 'row' || i::varchar as label from range({start}, {start + 10}) t(i) "
                f"order by i) to {path} (format parquet, row_group_size 5)", [(10,)])

        full = quote(f"select * from read_parquet({a})")
        run(f"select count(*) from dryrun({full})", [(1,)])
        run(f"select estimated_bytes = (select sum(total_compressed_size) from parquet_metadata({a})) as chunks, "
            f"estimated_metadata_bytes = (select footer_size + 8 from parquet_file_metadata({a})) as footer, "
            f"estimated_files, estimated_row_groups, total_row_groups, confidence, notes from dryrun({full})",
            [(True, True, 1, 2, 2, 'high', '')])
        projected = quote(f'select "ID" from {a} where 4 < id and id < cast(\'10\' as int8)')
        run(f"select estimated_bytes = (select total_compressed_size from parquet_metadata({a}) "
            f"where path_in_schema = 'id' and row_group_id = 1) as projected, "
            f"estimated_files, estimated_row_groups, total_row_groups, confidence from dryrun({projected})",
            [(True, 1, 1, 2, 'medium')])
        count = quote(f"select count(*) from read_parquet([{a}, {b}, {a}])")
        run(f"select estimated_bytes, estimated_files, total_row_groups from dryrun({count})", [(0, 2, 4)])
        with Path(folder, "day-a.parquet").open("rb") as source:
            source.seek(-8, 2)
            metadata = 8 + int.from_bytes(source.read(4), "little")
        one_count = quote(f"select count(*) from {a}")
        run(f"call dryrun({one_count})", [(0, 1, 2, 2, "high", "", metadata)])
        union = quote(f"select id from {a} where id < 5 union all select id from {a} where id >= 5")
        run(f"select estimated_bytes = (select sum(total_compressed_size) from parquet_metadata({a}) "
            f"where path_in_schema = 'id') as chunks, estimated_files, estimated_row_groups, total_row_groups, "
            f"estimated_metadata_bytes, confidence from dryrun({union})", [(True, 1, 2, 2, metadata, "low")])
        empty = quote(f"select label from parquet_scan({glob}) where id >= 20")
        run(f"select estimated_bytes, estimated_files, estimated_row_groups, total_row_groups, estimated_metadata_bytes > 0 "
            f"from dryrun({empty})", [(0, 0, 0, 4, True)])
        join = quote(f"select count(*) from {a} x join {b} y using (id)")
        run(f"select estimated_bytes = (select sum(total_compressed_size) from parquet_metadata({glob}) "
            f"where path_in_schema = 'id') as keys, confidence from dryrun({join})", [(True, 'low')])
        for join_op in ("cross join", ","):
            filtered = quote(f"select * from {a} x {join_op} {b} y where x.id < 5")
            run(f"select estimated_files, estimated_row_groups, total_row_groups, confidence "
                f"from dryrun({filtered})", [(2, 4, 4, 'low')])

        digits = quote(Path(folder, "digits.parquet"))
        run(f"copy (select s, 2 as id from (values ('10'), ('2')) t(s)) to {digits} (format parquet)", [(2,)])
        for value, groups in [('2', 1), ('3', 0)]:
            lexical = quote(f"select s from {digits} where s = '{value}'")
            run(f"select estimated_row_groups, total_row_groups, confidence from dryrun({lexical})",
                [(groups, 1, 'medium')])
        rounded = quote(f"select id from {digits} where id = cast(1.7 as int)")
        run(f"select estimated_row_groups, confidence, notes like '%filter not analyzable%' "
            f"from dryrun({rounded})", [(1, 'low', True)])
        complex_filter = quote(f"select error('must not run') from {a} where id = cast('invalid' as int)")
        run(f"select estimated_row_groups, confidence, notes like '%filter not analyzable%' "
            f"from dryrun({complex_filter})", [(2, 'low', True)])

        run(f"set enable_external_access = false; select * from dryrun({full})", error="external access is disabled")
        for query, message in [
            ("create table t(i int)", "read-only SELECT"),
            (f"select * from {a}; select 1", "exactly one SQL statement"),
            ("select 1", "requires Parquet file paths"),
            ("select * from read_csv('data.csv')", "only supports Parquet"),
            ("select * from 'https://example.invalid/*.parquet'", "does not support HTTP/HTTPS globbing"),
        ]:
            run(f"select * from dryrun({quote(query)})", error=message)
        run("select * from dryrun(null)", error="non-NULL constant SQL string")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    checks(args.iceblood, args.bridge.resolve(), args.package.resolve())
