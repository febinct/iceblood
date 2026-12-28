# Composition Metamorphic Oracles

`metamorphic.py` runs three deterministic metamorphic equivalence oracles plus a global NUL-byte (`\x00`) leak check against an `iceblood` binary using isolated multi-statement `--no-init --mode jsonlines` sessions.

## Usage

```bash
python3 tests/composition/metamorphic.py /path/to/iceblood
python3 tests/composition/metamorphic.py /path/to/iceblood --oracle literal --verbose
python3 tests/composition/metamorphic.py /path/to/iceblood --json-report /tmp/report.json
```

Exit code is `0` when all checks pass with zero `\x00` leaks, `1` when any equivalence failure, directory mutation, or `\x00` leak occurs, and `2` if the binary is not executable.

## Oracles

1. **Literal-lifting (`--oracle literal`)** — Compares inline literals (scalars, `NULL`, lists, structs, file paths, globs, regexes, `COLUMNS(...)` regex/lambdas, `read_csv`/`read_parquet`/`read_json` options, `LIMIT`/`OFFSET`, `IN` lists) against:
   - `SET VARIABLE v = <lit>; ... getvariable('v')`
   - scalar subquery `(SELECT <lit>)` where SQL-valid
   - `CREATE MACRO m() AS <lit>; ... m()`
2. **View + catalog-relocation (`--oracle view`)** — Compares a query `Q` (`read_csv`, `read_parquet`, `read_json`, `glob`, Hive-partitioned readers, `VALUES`, `unnest`, CTEs, joins, window functions, aggregates, and unqualified/shadowed catalog tables) against `lab.v1`, stacked `lab.v2`, relocated `USE other; SELECT * FROM lab.v1` / `lab.v2`, `CREATE TEMP VIEW tv`, and relocated `tv`.
3. **External-table / `COPY` round-trip (`--oracle external`)** — Verifies `COPY ... TO` -> `read_<fmt>` round-trip equivalence for CSV, TSV, Parquet, and JSON (unpartitioned and Hive-partitioned `dt=2026-01-01/`, `dt=2026-01-02/`), and tests `CREATE TABLE ... WITH (format = ..., location = ...)` (inferred and explicit columns), requiring either row equivalence with `read_<fmt>` or an explicit error while asserting byte-for-byte directory snapshot immutability across `CREATE` and `DROP`.
4. **Global `\x00` leak check** — Fails immediately if raw `\x00` or JSON-escaped `\u0000` appears in stdout, stderr, or parsed output of any query or error.
