# Native extensions

The local command, shell and pipe can load scalar, aggregate and table functions from a shared library at startup.
Pass `--extension PATH[=CONFIG]` once per library. The first `=` separates the path from an optional string.
Use an explicit path with a directory, or an absolute drive path on Windows. The process passes the string to the
library during initialization. Keep credentials out of command-line arguments.

**Load only trusted code.** A library runs in the process with the permissions of the user running Iceblood.
The loader checks compatibility and does not verify signatures. Safe mode refuses the option before opening a
library. SQL cannot load native code, and the server and MCP commands do not accept this option.

## Write a function

- [Blood SDK and example](../extensions/blood_example/README.md) covers scalar functions, variable-length results,
  an aggregate with portable state, a decimal scalar and a table cursor.
- [C header](../include/iceblood_extension.h) and [C test extension](../tests/extensions/native.c) show the
  descriptors, batch layout, output ownership and aggregate lifecycle. Export `iceblood_extension_init_v1` with
  C linkage and default visibility. Keep the descriptors and callback data live until shutdown.

Functions take up to 16 positional arguments. Names are case-insensitive ASCII identifiers. Overloads may differ by argument type or arity.
Duplicate signatures, overloads of different function kinds and built-in name collisions fail at startup.
Use explicit casts to resolve ambiguous calls.

By default, a NULL argument gives a NULL result or skips the aggregate update. Use `IB_CALLED_ON_NULL` to handle
NULLs inside the function. Mark a scalar `IB_VOLATILE` if calls with identical inputs can give different results.
Aggregates support GROUP BY, grouping sets and FILTER. DISTINCT, ORDER BY within the aggregate and OVER are rejected.
Empty groups receive an initialized state to finalize. Grouped aggregation can sort and spill the input rows.
Live callback states remain in memory.

## Native types

| SQL types | C vector slots |
| --- | --- |
| BOOLEAN, TINYINT, SMALLINT, INTEGER, BIGINT | Signed 64-bit, with 0 or 1 for BOOLEAN |
| UTINYINT, USMALLINT, UINTEGER, UBIGINT | Unsigned 64-bit |
| FLOAT, DOUBLE | `double`, rounded to single precision for FLOAT |
| HUGEINT, UHUGEINT, DECIMAL(p,s) | `ib_wide` in low, high word order. Signed values use two's complement. DECIMAL holds the integer scaled by 10 to the power s |
| DATE, TIME | Signed 64-bit days from 1970-01-01 or microseconds from midnight, respectively |
| TIMESTAMP, TIMESTAMPTZ, TIMESTAMP_NS, TIMESTAMPTZ_NS | Signed 64-bit microseconds or nanoseconds from the Unix epoch. Zoned timestamps use UTC |
| INTERVAL | `ib_interval` with independent microseconds, days and months |
| VARCHAR, BLOB, UUID | `ib_string` with an explicit byte count. Use UTF-8 for VARCHAR and 16 bytes in RFC order for UUID |

Use `IB_DECIMAL(p, s)` for precision 1 through 38 and scale 0 through p. Use a validity byte of 0 for SQL NULL
and 1 for a value, including an empty string or zero-length BLOB. A result outside the declared range fails the call.
The original seven type codes and v1 descriptor sizes are unchanged. The DuckDB adapters have their own type limits.

## Table functions

A table function declares a fixed schema for each overload. Each scan owns a separate cursor.
Use positional constant arguments, including typed NULLs. A table reference can have its own table and column aliases. For example, the Blood example
loaded with `--extension ./blood_example.so=row-` supplies this query.

```sql
select i, label, previous_label
from blood_labels(10000)
where i > 10
limit 3
```

The first row is `(11, 'row-11', 'row-10')`. The binder reads column names and types without opening a
cursor. Dynamic PIVOT discovery requires explicit IN values for native sources, and snapshot selectors cannot
scan them. Correlated arguments are unsupported.

For C, see [the table fixture](../tests/extensions/tables.c). Set `kind = IB_TABLE`, set `result` to the number
of columns (1 through 1,024) and point `user` at an `ib_table` with an array of named fields. The callbacks
receive the table's own user pointer. Column names are unique case-insensitive ASCII identifiers.

1. `init` gets one row of arguments, including NULLs, and zeroed state. Clean up partial initialization on failure.
2. `update` reads capacity from `count`, writes all declared vectors in schema order and sets `count` to the
   rows produced. A short batch continues the scan. Zero ends it. The host copies variable-length results
   before invoking the optional per-call release hook.
3. After successful initialization, `destroy` runs once, including on errors, cancellation and early LIMIT.

## Parallel callbacks

Callbacks are serialized by default. Set `IB_PARALLEL` in C or `parallel: true` in Blood for each function
that can run concurrently. The host can split scalar batches and reassemble results in input order.
Each parallel aggregate update gets a distinct state. The host combines partial states in input order.
Table calls on a single cursor stay sequential. Independent cursors may overlap.

The process limits callback concurrency by `--workers` and available runtime threads. Use `--workers 1`
for serial operation. There is no thread affinity. An opted-in callback can overlap a serialized callback,
including one from the same library. Synchronize shared data and release hooks accordingly. Cancellation
waits for in-flight native callbacks to return.

## DuckDB C API v2

The optional adapter builds on Linux and macOS. Use the official
[DuckDB 2.0.1 headers](https://github.com/duckdb/duckdb/tree/v2.0.1/src/include) or the
[2.0.0 headers](https://github.com/duckdb/duckdb/tree/v2.0.0/src/include) for the exact version recorded in the
extension. Each build uses a single version. It requires a C11 compiler, Python 3, Make, `duckdb_v2.h` and
`duckdb_extension_v2.h`. It has no link dependency on DuckDB.

```sh
make -C extensions/duckdb DUCKDB_INCLUDE=/path/to/duckdb/src/include
./iceblood --no-init --extension ./target/duckdb.so=/path/to/iban.duckdb_extension \
  "select iban_bank_id('GB29NWBK60161331926819')"
```

This returns `NWBK` with the Linux ARM64 community build of `iban` for DuckDB 2.0.1. Keep the original filename,
which determines the entry point. Verify the binary in the matching DuckDB installation before loading it.

The adapter accepts packaged `C_STRUCT_UNSTABLE` v2 extensions matching the host platform and the adapter's header
version. It implements fixed scalar and aggregate signatures, primitive types, flat vector access, validity,
strings, scratch chunks and basic function metadata. Standard parameters are passed positionally. Registration
of unsupported features can prevent the entire extension from loading, even if some functions use only supported
types. Examples include table functions, macros, nested and custom types, and scalar bind or worker initialization.
Single-cell value APIs and constant result vectors are outside this subset. C++ binaries and unstable C extensions built for
DuckDB 1.x require different runtimes.

## DuckDB stable C API v1

Build the separate adapter with DuckDB 2.0.1's `duckdb.h` and `duckdb_extension.h`. It accepts packaged
`C_STRUCT` binaries for API versions 1.2.0 through 1.5.6 on the same platform. The version here identifies
the C API. Both adapters can run in the same process.

```sh
make -C extensions/duckdb/v1 DUCKDB_INCLUDE=/path/to/duckdb/src/include
./iceblood --no-init --extension ./target/duckv1.so=/path/to/h3.duckdb_extension \
  "select h3_latlng_to_cell_string(37.7887987, -122.3931578, 9)"
```

This returns `89283082a0fffff` with the Linux ARM64 community build of `h3`. The adapter splits batches at
2,048 rows. TINYINT, SMALLINT, UTINYINT and USMALLINT use INTEGER arguments, UINTEGER uses BIGINT and
FLOAT uses DOUBLE. A narrowing conversion can fail at execution. Overloads that become indistinguishable
fail at startup. Overload selection uses these wider types. Cast to BIGINT explicitly to avoid selecting
a narrow integer overload for an INTEGER argument. Aggregate state size must be fixed at registration.
Aggregate updates receive nullable rows after FILTER. Default scalars receive mixed batches and propagate NULLs.

A `DuckDB partial` warning names each skipped table function, variadic or aliased signature, or unsupported argument
or result type. For example, H3 cell lookup works and functions returning lists are omitted. At least one
scalar or aggregate must register. Calls into unsupported services such as executing SQL, preparing statements
or adding a replacement scan fail with the API name. These calls can occur at startup or during a query.
A successful load alone does not establish that a function works.

## Verification

Test the native ABI and SQL execution with Python 3, a C11 compiler and the local CLI. Add `--blood`
to exercise the [compiled Blood example](../extensions/blood_example/README.md) and call both libraries
in the same query. These tests run without DuckDB.

```sh
blood test pkg/extsdk pkg/extension
python3 tests/extensions/check.py ./iceblood --blood ./blood_example.so
```

To check the optional adapters, use DuckDB 2.0.1's Python package and headers:

```sh
python3 tests/extensions/check.py ./iceblood ./target/duckdb.so /path/to/duckdb/src/include
python3 tests/extensions/check_v1.py ./iceblood ./target/duckv1.so /path/to/duckdb/src/include
```

Each test compiles one C extension against DuckDB's headers, packages it once and runs the same file in both engines.
Only the test's in-memory DuckDB connection accepts the locally built unsigned fixture.
