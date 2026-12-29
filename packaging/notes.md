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

- **[Arrow Flight SQL](https://github.com/nicosuave/iceblood/blob/main/docs/flight.md)**: `iceblood serve --flight-listen ADDRESS` answers the Flight SQL drivers of ADBC and `pyarrow.flight`, with prepared statements, transactions, cancellation and table metadata. Off by default. Loading rows with `DoPut` isn't supported.
- **[Access rules for tables](https://github.com/nicosuave/iceblood/blob/main/docs/authentication.md#table-access)**: an `access` list in `--auth-config` says which tables and views a caller may read, insert into, change or own, over HTTP, PostgreSQL's protocol, Flight and MCP. With it, everything else is refused, and other tables look as if they didn't exist.
- **`IDENTIFIER(expr)` and `EXECUTE IMMEDIATE`**, as in Spark: table names and statements from constant expressions and variables.

## Faster

- **`iceblood serve` on machines with 16 GB**: groupings with many groups spilled to disk while memory was free, a regression of 0.4.0. ClickBench Q33 takes 4.4 s instead of 12.4 (100 million rows, 4 cores).
- **Local Parquet files on machines with little memory**: the page cache makes room for files that fit in memory only without it. ClickBench Q20, Q21 and Q27 on 4 GB take half the time or less.
- **`GROUP BY` over texts and pairs of integers**, above all with `ORDER BY count(*) DESC LIMIT n` and on many cores. Filtered texts are grouped where they lie in cached pages.
- **Local Parquet files**: workers plan row groups in parallel, dictionaries rule out row groups before other columns are read, and the last row groups are split evenly. A scan of 8,000 small row groups takes 82 ms instead of 199 on 4 cores.
- **Top-N by a text**: workers share the best values while they scan. `max` of random texts under a filter takes 66 ms instead of 220 (6 million rows, 4 cores).
- **`min` and `max` of a text column** over a whole table come from the Parquet footers where these mark their bounds as exact: under 1 ms.
- **`INSERT .. VALUES` with many rows** takes linear time for every type.
- **Planning**: less of it for short queries over many files, whose bounds and listings are kept between queries.
- **Cached pages** are read with less locking on many cores.

## Fixed

- **`ENUM` inside lists, structs, maps and unions** keeps its type: `list_sort` and `ORDER BY` follow the declared order, and `INSERT` refuses names that the type doesn't have. Both were wrong. `union_tag` returns an `ENUM`. Nested columns of tables that 0.4.0 made stay `VARCHAR`.
- **`x <> v` over several Parquet files** also counted `NULL`s where a file's footer doesn't say how many it has and the first file declares the column as required.
- **PostgreSQL's protocol**: elements of arrays with quotes or backslashes and arrays of `BLOB`, `INTERVAL` and `JSON` arrived wrong. `TIMESTAMP_S` and `TIMESTAMP_MS` were wrong in binary results, and some values ended the query's engine process.
- **PostgreSQL's protocol**: a cancel that came between two messages of one statement was ignored.
- `GROUP BY` and `DISTINCT` of the same columns in one query could fail with "no column #22 in the pipeline".
- `GROUP BY -1` is refused, as in DuckDB. It grouped by the constant.
- `COPY` to CSV and JSON writes `TIMESTAMPTZ` in the session's time zone, not in UTC.
- `range` and `generate_series` in `FROM` refuse a step of 0. They returned no rows.
- `strptime` takes `%Z` together with `%n`, and `hash` takes a `GEOMETRY`.
- Columns called `É` and `é` were taken for one name in wide tables, CSV and JSON files, and `COPY`.
- Folders of OneLake and of Azure accounts with a hierarchical namespace were read as empty files by `read_csv` and tables over existing files.
