## New

- **[DuckLake](https://github.com/nicosuave/iceblood/blob/main/docs/storage.md#ducklake) writes**: `ATTACH` writes to DuckLake 1.0 and 1.1 catalogs in local SQLite (initialized automatically as 1.1 if absent), PostgreSQL, and MySQL, with `CREATE`/`DROP SCHEMA`, `CREATE`/`DROP`/`ALTER TABLE` (including `CREATE TABLE AS`, `CREATE OR REPLACE`, column changes, defaults, nullability, types, renames, and comments), `CREATE`/`ALTER`/`DROP`/`COMMENT ON VIEW`, `INSERT` (including `INSERT OVERWRITE` and `RETURNING`), `UPDATE`, `DELETE`, `MERGE`, and `TRUNCATE`. SQLite writes take SQLite's locks and update the file under a rollback journal; concurrent writers retry commit conflicts. Pass `READ_ONLY` to reject mutations.
- **DuckLake catalogs in MySQL and DuckDB**: `ATTACH 'ducklake:mysql:..'` reads and writes catalogs in MySQL over TLS 1.3 (`caching_sha2_password` and `mysql_native_password`). `ATTACH 'ducklake:/path/catalog.ducklake'` and `read_ducklake(..)` read catalogs stored in DuckDB database files (read-only), replaying `.wal` files across DuckDB codecs and 16–256 KiB block sizes.
- **DuckLake views and encrypted Parquet files**: views in DuckLake catalogs can be read and created, including nested views, column aliases, comments, `AT (VERSION => ..)` / `AT (TIMESTAMP => ..)`, `duckdb_views()`, and `COPY FROM DATABASE`. Encrypted Parquet data and position-delete files (AES-GCM-V1) can be read and, with `ENCRYPTED true`, written.
- **DuckLake limits**: each statement commits its own snapshot, so changes between `BEGIN` and `COMMIT` are refused. Writes to DuckDB-backed catalogs and remote SQLite catalogs, encrypted DuckDB catalog files, branches, and tags are not supported. SQLite catalogs in WAL mode can only be written while no other connection has them open, `ADD COLUMN` takes constant defaults only, and lists, maps, and structs have no defaults.

## Faster

- **Cached local Parquet scans**: cached pages are lent in place with only page headers read, local files stay open across queries, page indexes and Bloom filters are read without mapping whole files, and page-cache eviction uses inter-request byte gaps instead of raw hit counts. Selective scans split few surviving row groups into smaller pieces, skip copying filtered-out plain numbers, test small dictionary filters directly on packed codes, search plain text pages 64 bytes at a time, skip storing filter-only text columns and re-evaluating filters applied during scan, and wake idle scan workers instead of polling. On 16M rows of ClickBench (warm, 4 workers, ARM64 Linux), Q20 (`URL LIKE '%google%'`) is 1.4x faster and Q21 (`Title LIKE '%google%'`) is 1.35x faster; through `iceblood serve` with a single client, Q20 is 3.0x faster and Q21 is 2.9x faster.
- **Text groupings over cached pages**: `GROUP BY` over plain text columns holds keys in cached Parquet pages instead of copying them into worker string tables (1.2x faster on ClickBench Q33, 16M rows, warm, 4 workers), including multi-key and `CASE`/`COALESCE` text keys, and in `iceblood serve` across private and shared `/dev/shm` pages.
- **Recursive CTEs**: `WITH RECURSIVE .. UNION ALL` compiles the recursive step once per query and spills output past `--memory` (14.4x faster on 100,000 steps, 4 workers). `WITH RECURSIVE .. UNION` keeps seen rows in one persistent hash table across turns instead of rebuilding an anti-join each turn.
- **Joins and set operations**: joins on differences (`a.x - b.y < c`, `abs(a.x - b.y) < c`, `date_diff(..) <= c`, `a.ts - b.ts < interval`) run as range or hash joins instead of nested loops, and `ON` predicates simplify like `WHERE`. `POSITIONAL JOIN` pushes `LIMIT` into both sides, skips unread columns, and answers `count(*)` from row counts (25.8x faster for `count(*)` and 35.1x faster for `SELECT * .. LIMIT 10` on 2M rows, 4 workers). `INTERSECT ALL` and `EXCEPT ALL` run as parallel grouping (2.5x faster on `EXCEPT ALL` over 2M rows, 4 workers).
- **Aggregates, windows, and subqueries**: `count(DISTINCT x)` by group uses bitmaps over small value ranges, `arg_max`, `arg_min`, `first`, `last`, and `any_value` over whole partitions run as grouped joins (3.7x faster for `arg_max` over 2M rows, 4 workers), and moving variances and standard deviations over exact numbers slide their sums. Concatenated keys such as `a || '-' || b` in `GROUP BY`, `count(DISTINCT)`, `PARTITION BY`, and joins rewrite to their parts (4.2x faster on 2M rows, 4 workers). Conditional `SUM`/`AVG(CASE WHEN ..)` pivots into one grouping across more shapes, `UNION ALL` branches with differing decimal precisions run concurrently, value subqueries such as `x > (SELECT avg(x) FROM t WHERE c) AND c` share one scan of `t` (1.6x faster on 2M rows, 4 workers), and top-N over partitioned tables finds leading groups in parallel.
- **Top-N, expressions, lists, JSON, and text**: late materialization applies to `LIMIT` above 1,024, filters on rounded dates rewrite to exact ranges, and `MIN`/`MAX` of multiple text columns run as top-1 scans. `regexp_replace` with anchored captures, grouped text `MIN`/`MAX`, `last(x)` by group, `list_has_any` with constants (10.8x faster on 2M rows, 4 workers), `list_avg` (5.0x faster), `list_product`, `list_position`, `json_keys`, `json_contains` with constants, `||`, `concat`, `concat_ws`, range `CASE`, and `md5`/`sha1`/`sha256` (including repeating formatted numbers) are faster.
- **Long conditions and planning**: wide `OR`, `AND`, and `CASE` expressions reuse worker registers and materialize constants on demand so they run faster and avoid running out of memory under tight `--memory` limits. Deeply nested `BETWEEN` expressions plan in linear time instead of exponential, and `rewrite_data_files` with many partitions and more than 256 position delete files groups delete files by partition once instead of per batch.
- **Memory discipline**: `iceblood serve` sizes cached lent-page header buffers to the headers read instead of whole compressed chunks, spilling `GROUP BY` and writes stay closer to small `--memory` limits, and on macOS the data cache grows only where free memory and file cache leave room.

## Fixed

- **Shared page cache regression in `iceblood serve`**: in 0.3.0, a single engine moved decompressed pages of 64 KiB and larger into `/dev/shm` on their second read even when no other engine read them, slowing repeated single-client queries. Decompressed pages now stay in the engine's private cache until another engine asks for the same column chunk within 60 s.
- **Server memory limit regression in `iceblood serve`**: in 0.3.0, pages in `/dev/shm` counted toward an engine's private memory limit so engines could exceed `--total-memory` without spilling, and the server could end a sole running query under memory pressure before it finished spilling. `/dev/shm` pages are now accounted separately from private memory, engine limits follow available machine or cgroup memory, and a sole running query is given a chance to spill while swap is free or it is spilling.
- **Join conditions that can fail**: a later `ON` condition that can overflow or fail could be evaluated on pairs already excluded by an earlier false or `NULL` join condition.
- **`POSITIONAL JOIN` over ordered CTEs**: a positional join reading a `WITH` query with `ORDER BY` failed with a missing pipeline column error.
- **`last(x)` by group**: results could vary with worker scheduling order; `last(x)` now follows row order.
- **`ALTER VIEW .. RENAME TO` in `--folder`**: renaming a view by its full three-part name (`iceberg.s.v`) failed with `there is no view`.
- **Snapshot maintenance during concurrent table replacement**: `expire_snapshots` and `cherrypick_snapshot` failed with a missing-table or conflict error when another client dropped or replaced the table right after their commit; they now report the completed commit.
- **DuckLake `TIMESTAMP_S` and `TIMESTAMP_MS` columns**: columns with second or millisecond precision were read as microsecond `TIMESTAMP` instead of preserving `TIMESTAMP_S` and `TIMESTAMP_MS`.

## Changed

- **DuckLake `ATTACH` mode**: `ATTACH .. (TYPE ducklake)` now defaults to `READ_WRITE` instead of read-only. Pass `READ_ONLY` to disallow writes.
- **[Node.js](https://github.com/nicosuave/iceblood/blob/main/docs/node.md) `VARIANT` values**: `rows()`, `values()`, and `first()` now decode `VARIANT` columns to JavaScript values (with integers as `BigInt`, or numbers when `bigint: false`) instead of returning raw `{metadata, value}` buffers. `arrow()` and `batches()` keep the encoded form.

Differences from DuckDB that remain are listed in the [SQL reference](https://github.com/nicosuave/iceblood/blob/main/docs/sql.md).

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
