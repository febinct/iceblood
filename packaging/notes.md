| System | Download |
|---|---|
| macOS 15 or newer, Apple Silicon | `macos-arm64.tar.gz` |
| Debian 12, Ubuntu 22.04 or newer | `.deb`: `sudo apt install ./iceblood_*.deb` |
| Fedora, RHEL 9 or newer | `.rpm`: `sudo dnf install ./iceblood-*.rpm` |
| Other Linux with glibc 2.34 or newer | `linux-x86_64.tar.gz`, `linux-arm64.tar.gz` |
| Windows, x86-64 | `windows-x86_64.zip` |
| [Notebook](https://github.com/nicosuave/iceblood/blob/main/docs/notebook.md), macOS 15 or newer, Apple Silicon | `notebook-…-macos-arm64.zip` |
| Notebook, Windows, x86-64 | `notebook-…-windows-x86_64.zip` |

x86-64 processors need AVX2. Every file has its SHA-256 in a file of the same name with `.sha256` after it.

The macOS command isn't notarized by Apple, unlike the notebook's app, so macOS refuses to open it when a browser downloaded it.

[Getting started](https://github.com/nicosuave/iceblood/blob/main/docs/getting-started.md) · [Documentation](https://iceblood.org)

**If you use an `access` list in `--auth-config`, upgrade.** In 0.4.1, a caller with a right on a view or a table with triggers could read their SQL text, and see in errors the names of tables in it that the caller has no right on. The rows of those tables weren't readable this way.

## New

- **[`DO` blocks](https://github.com/nicosuave/iceblood/blob/main/docs/sql.md)** in PL/pgSQL: variables, `IF`, `LOOP`, `WHILE`, `FOR` over numbers and queries, `EXECUTE .. USING`, `RAISE`, `EXCEPTION WHEN OTHERS`.
- **Symlink manifests**: `CREATE TABLE .. WITH (format = 'parquet', location = '..', input_format = 'symlink')` reads the files that Hive's `SymlinkTextInputFormat` manifests list, in partition folders too. Also for CSV and JSON.
- **SQLAlchemy** connects, reflects tables and streams results through `postgresql+psycopg` and `postgresql+asyncpg`. New for it: `to_regtype()`, `to_regclass()`, and `DECLARE`, `FETCH` and `CLOSE` of cursors.
- **`validate_external_file_cache`**, as in DuckDB: with `NO_VALIDATION`, repeated queries over one remote Parquet file or a table named by its metadata file send no request. Metadata files with a UUID in their name are asked for once in 5 minutes by default.
- **Fixed-length lists** keep their length: `typeof`, `DESCRIBE` and `CREATE TABLE AS` say `INTEGER[3]`, not `INTEGER[]`.

## Faster

- **`COUNT(DISTINCT x)` per group** over Parquet drops rows that repeat the row before them while it scans. ClickBench Q8 takes 32 ms instead of 55 (16 million rows, 4 cores).
- **`iceblood serve` on Linux** keeps a query's memory for the next one while the machine has enough, and gives it back after 10 idle seconds. ClickBench Q32 takes 1.28 s instead of 1.72 (100 million rows, 4 cores). It also loads its own program at the start, so first short queries take 33 ms instead of 63.
- **Aggregates over dictionary-encoded columns**, filtered or grouped by one column, are counted from the encoded runs.
- **`UNNEST`** of long lists runs on all workers and spills under `--memory`. `LEFT`, `RIGHT`, `FULL`, `IN` and `EXISTS` joins no longer store the whole list with each element: 0.07 s instead of over 60 s for 420,000 elements.
- **`row_number()` without an order** no longer builds the places of a sort: 0.16 s instead of 0.55 for 50 million rows (4 cores), and it spills under `--memory`.
- **`GROUP BY` with many groups** stores finished groups at the width of their values.
- **`GROUP BY` of long texts with `ORDER BY count(*) DESC LIMIT n`** keeps its keys in cached pages while the cache has room. ClickBench Q33 takes 0.63 s instead of 1.11 (100 million rows, 16 cores).
- **Repeated queries over local Snappy and LZ4 files**: the page cache also keeps pages that hardly shrank. `AVG` of a `BIGINT` takes 13 ms instead of 20 (25 million rows, 4 cores).
- **First queries over many local Parquet files** read footers without mapping the files, and decode only the columns that the query names.
- **First reads from a local disk on Linux** no longer bring in megabytes of the columns beside those that the query names.
- **Decimals and V2 data pages** as PyArrow writes them, and `ENUM`s with many names, are decoded faster.

## Fixed

- **Access rules**: the SQL text of a view or trigger is `NULL` in `duckdb_views()`, `pg_views` and `duckdb_triggers()` for callers who lack a right on a relation in it, and is refused over MCP and in the notebook. Errors name only the view or trigger. One table with insert rights only no longer empties `duckdb_triggers()`.
- **Order of small tables**: with several workers, `UNNEST`, `UNION ALL`, and `first`, `last`, `any_value` and `list` without `ORDER BY` could ignore the table order that is documented for tables of up to 100,000 rows.
- **`-0.0`** keeps its sign in `DOUBLE` and `FLOAT`. It still equals `0.0` in comparisons, joins and groups.
- **Out of memory on Linux**: a query fails with an error before the kernel kills the process. A CTE joined to itself with contradicting filters on its constants no longer runs at all.
- `GROUP BY` of a struct was refused in some queries that also group by its fields, or read them in windows or `UNNEST`.
- `* EXCLUDE (x.a)` after two joins `USING (a)` in a row dropped the merged column, and `x.* EXCLUDE (x.a)` kept `a`.
