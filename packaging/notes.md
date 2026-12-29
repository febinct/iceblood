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

## New

- **Writes to [DuckLake](https://github.com/nicosuave/iceblood/blob/main/docs/storage.md#ducklake)** 1.0 and 1.1 catalogs in local SQLite files, PostgreSQL and MySQL: schemas, tables, views, `ALTER TABLE`, `INSERT`, `UPDATE`, `DELETE`, `MERGE` and `TRUNCATE`. A SQLite catalog that doesn't exist yet is created. Each statement commits a snapshot of its own; changes between `BEGIN` and `COMMIT` are refused.
- **More DuckLake catalogs**: `ATTACH 'ducklake:mysql:..'` reads and writes catalogs in MySQL, over TLS 1.3. Catalogs in DuckDB database files can be read.
- **DuckLake views and encrypted Parquet files**: views can be read and created. Encrypted data files can be read and, in catalogs with `ENCRYPTED true`, written.
- **Sign-in for `iceblood serve`**: `--auth-config FILE` lets callers in with OIDC tokens, API keys, or users with passwords, each with scopes for reading, writing and transactions. `iceblood login` signs in with a browser. Off by default; there are no permissions per table.
- **PostgreSQL protocol**: `iceblood serve --pg-listen ADDRESS` answers psql, psycopg 2 and 3, asyncpg and SQLAlchemy, with `COPY` in both directions, transactions, cancellation, TLS and SCRAM. Off by default. `LISTEN`, savepoints and `SERIALIZABLE` aren't supported.
- **[Tables over existing files](https://github.com/nicosuave/iceblood/blob/main/docs/tables.md#tables-over-existing-files)**: `CREATE TABLE .. WITH (format = .., location = ..)` reads CSV, TSV, Parquet, JSON and NDJSON files where they are. These tables are read-only, and `DROP TABLE` leaves the files.
- **File readers**: a subquery can give the paths, as in `read_csv((SELECT list(path) FROM files))`, and struct variables the options.

## Faster

- **Scans of cached local Parquet files**: `LIKE` on plain texts, filters on dictionaries, and selective filters. ClickBench Q20 takes 21 ms instead of 30 (16 million rows, warm, 4 threads), and 29 ms instead of 87 through `iceblood serve`.
- **`GROUP BY` over texts**: keys stay in cached pages instead of being copied, also with several keys, `CASE` and `COALESCE`, and in `iceblood serve`.
- **Recursive CTEs**: the recursive step is compiled once, not at each step. 100,000 steps of `UNION ALL` take 38 ms instead of 544. `UNION` keeps the known rows in one hash table.
- **Repeated joins**: filtered build sides and their hash indexes are kept for later queries of a session or server, in up to 64 MiB. A commit to the table makes them invalid. Building large indexes takes fewer parallel steps.
- **Small groupings and many files**: merging few groups, opening hundreds of local Parquet files, and `x <> v`, which skips row groups by their statistics now. Page headers stay cached with their pages, so a warm scan reads up to 95% less from disk.
- **`MERGE` and joins against `VALUES` or small tables** skip more data files.
- **Joins on differences**, such as `abs(a.x - b.y) < 3` or `date_diff('day', a.d, b.d) <= 7`, run as range or hash joins instead of nested loops.
- **`POSITIONAL JOIN`** reads only the rows and columns that are needed. `INTERSECT ALL` and `EXCEPT ALL` run in parallel.
- **Parquet V2 pages** with `DELTA_BINARY_PACKED` integers, as DuckDB writes them, are decoded batch by batch. TPC-H at SF1 over such files takes 727 ms instead of 892 (warm, 4 threads).
- **`min`, `max` and `count(DISTINCT ..)` of texts made from columns**, such as `max(md5(id::varchar))`, make each text once per different input.
- **Aggregates**: `count(DISTINCT x)` by group, over small ranges and over tens of thousands of groups, `arg_max`, `arg_min`, `first` and `last` over whole partitions, moving variances, several `AVG(CASE ..)`, and keys such as `a || '-' || b`. `x > (SELECT avg(x) FROM t ..)` reads `t` once.
- **Functions**: `regexp_replace`, `min` and `max` of texts, `list_has_any`, `list_avg`, `json_keys`, `json_contains`, `concat_ws` and hashes.
- **Planning**: nested `BETWEEN`, and `rewrite_data_files` with many partitions and delete files. Conditions and `CASE` with hundreds of operands take a fraction of the memory: 124 MB instead of 702 for 1,600 `OR`s.
- **macOS**: the data cache only grows to what fits beside other programs.

## Fixed

- **Wrong rows with several `LEFT JOIN`s**: `WHERE b.id IS NULL AND c.id IS NULL` also returned rows that had a match.
- **`row_number() OVER ()`** over several Parquet files could number rows out of file order, with more than one worker.
- **`read_csv`** took texts such as `2026-01-01 12:00:00 v1` for timestamps and dropped the rest. Partition folders keep the text after a time of day too, such as a time zone. Several Parquet files read together gave wrong numbers where a value didn't fit the first file's type; that is an error now.
- **Variables** lost their type in `SET VARIABLE`: `NULL`, `UNION`, `VARIANT`, `JSON`, `HUGEINT` and `TIMETZ` values, also inside lists and structs. The column of `SELECT $name` is called `$name`.
- `read_csv` reads times that end in ` UTC` as `TIMESTAMP`, as DuckDB does.
- **Macros with a lambda** took the lambda's parameter for a column of the same name in the call. Macros of the same name in two schemas overwrote each other.
- Views: one named like a schema was taken for it by `USE` and `DROP SCHEMA`, and files that a view in another schema reads weren't found.
- `first(x)` in several subqueries over one table could be `NULL`, and `ALL` and `ANY` ignored the collation of the column on the left.
- Options that were ignored without an error: `USE_TMP_FILE false` in `COPY`, all but the first column in lists for `WRITE ORDERED BY` and `rewrite_data_files`, `WITH ORDINALITY` on `repeat()`, and unknown options of secrets and indexes.
- **Two regressions of 0.3.0 in `iceblood serve`**: with a single client, repeated queries were slower, because pages were moved to shared memory that no other engine read. With a shared cache, engines could pass `--total-memory` without spilling, and the only running query could be ended before it had spilled.
- A join failed with an overflow in a later `ON` condition for pairs that an earlier condition had ruled out.
- `POSITIONAL JOIN` over a `WITH` query that has an `ORDER BY` failed.
- `last(x)` by group could change from run to run. It follows the order of the rows now.
- `ALTER VIEW .. RENAME TO` with the full name of a view in a `--folder` failed.
- `expire_snapshots` and `cherrypick_snapshot` reported an error after their commit when another client dropped or replaced the table at that moment.
- `TIMESTAMP_S` and `TIMESTAMP_MS` columns of DuckLake tables were read as `TIMESTAMP`.

## Changed

- `ATTACH` of a DuckLake catalog allows writes now. Add `READ_ONLY` to refuse them.
- [Node.js](https://github.com/nicosuave/iceblood/blob/main/docs/node.md): `rows()`, `values()` and `first()` return `VARIANT` columns as JavaScript values instead of encoded buffers. `arrow()` and `batches()` keep the encoded form.

Differences from DuckDB that remain are listed in the [SQL reference](https://github.com/nicosuave/iceblood/blob/main/docs/sql.md).
