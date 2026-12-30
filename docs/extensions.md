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
  an aggregate with portable state, decimals, table cursors and nested values.
- [C header](../include/iceblood_extension.h) and [C test extension](../tests/extensions/native.c) show the
  descriptors, batch layout, output ownership and aggregate lifecycle. Export `iceblood_extension_init_v1` with
  C linkage and default visibility. Keep the descriptors and callback data live until shutdown.

Functions accept 64 arguments after expansion, including omitted slots, or up to 4,096 with
`IB_WIDE_ARGS`. Names may contain non-ASCII letters. Only ASCII letters fold case. Quote symbolic
function names when calling them directly. Overloads may differ by argument type or arity.
A table function or table macro can share a name with a scalar or aggregate. By default, duplicate
signatures and built-in name collisions within one namespace fail at startup. A module can request
a schema-qualified name on conflict with `IB_QUALIFY_ON_CONFLICT`. The C v1 and C++ adapters do this
automatically. Call the conflicting function as `package_name.function_name(...)`. The built-in
retains its unqualified name.
Use explicit casts to resolve ambiguous calls. `duckdb_functions()` lists public extension
signatures and macro owners. A qualified name has a separate schema and function name.

By default, a NULL argument gives a NULL result or skips the aggregate update. Use `IB_CALLED_ON_NULL` to handle
NULLs inside the function. Use `IB_VOLATILE` if calls with identical inputs can give different results.
A statement-stable scalar with constant arguments shares one result per statement. Use
`IB_EXPRESSION_NAMES` to receive the argument labels as well as the values.

An aggregate can specify its own `ORDER BY`, including direction and NULL placement. Iceblood
orders the input for each call and preserves group membership. Ordered updates use a single
state per group across batches. Extension aggregates do not support DISTINCT or window syntax.

Use `IB_PARAMETERS` to declare scalar and aggregate parameter names and optional slots.
The presence mask distinguishes an omitted argument from an explicit NULL. For `IB_VARIADIC`,
the final positional slot repeats zero or more times before any named-only slots. A fixed
signature wins an otherwise equal match. Untyped catch-all keywords arrive as a single
STRUCT. Its constant bit covers the entire value.

For a wide signature, use `ib_wide_parameters` and `ib_call_with_arguments`. The original masks
still describe slots 0 through 63. Starting at slot 64, a byte per slot records optional and
keyword flags on the declaration, and presence and literal flags on the call. A nonzero
`keyword_type` casts each supplied catch-all argument before packing it into the STRUCT.

A C scalar or aggregate initializer can set `IB_CONSTANT_ARGUMENTS` to receive a pointer to a read-only `uint64_t` bit mask
in `call.other` during each callback. Bit `i` identifies a bound constant, including a literal NULL.
The mask survives parallel batch splits. A clear bit gives no guarantee about the argument, even
if the batch has only one row or every value is equal.

Set `IB_IGNORE_COLLATION` on scalars or aggregates that compare raw bytes. Each argument can
then have a different collation, and VARCHAR results have no collation.

Aggregates support GROUP BY, grouping sets, FILTER and ordering within the aggregate.
Empty groups receive an initialized state to finalize. Grouped aggregation can sort and spill the input rows.
Live callback states remain in memory.

## SQL from a callback

Export `iceblood_extension_init_host_v1` to receive an `ib_host` alongside the configuration.
Iceblood prefers that entry point and falls back to `iceblood_extension_init_v1`. Copy the host
table at initialization and call it synchronously from a callback. The [query fixture](../tests/extensions/host_query.c)
shows how to retain a result while a table cursor is open.

- `query` runs up to 1 MiB of UTF-8 SQL and returns the last statement's result. `describe` binds
  one statement without executing it. `extract` returns the text, parameter count and kind of
  each statement without binding. Check `host->size` before using appended callbacks.
- `query_params` and `describe_params` accept one row of scalar vectors in parameter order.
  Use at most 65,535 values. A NULL binds as an untyped NULL. Generated plans use `query_plan`
  and `describe_plan`, which require a single read-only query.
- `catalog` lists visible databases with the current one first. `geometry` converts WKT to
  a one-row WKB result using Iceblood's parser. Iceberg tables and mounted sources share
  first-open pins across callbacks.
- Initialization shares a session across all modules. Successful registration publishes its
  changes to the CLI session. During an executing SELECT, writes are serialized and staged until
  the outer statement succeeds. An open transaction retains those writes until COMMIT or ROLLBACK.
  Failed batches discard their changes. As with temporary tables, committing several
  session-private tables writes them sequentially. A partial commit reports which writes succeeded.
  A query can create tables, temporary views, session variables
  and in-memory databases, and insert, update or delete rows. With no database configured,
  creating a table uses session-private storage. A read-only session or transaction refuses writes.
- During initialization, a module can query scalars registered by earlier modules. Recursive
  registration queries are rejected. Statement callbacks cannot invoke other native functions,
  control transactions, attach external catalogs,
  change sequences, run COPY or write while the outer statement is itself writing. Planning,
  metadata and setup callbacks see a read-only session snapshot. Ordinary
  file reads follow session permissions. SQL rollback cannot undo a native library's own I/O.
- Zero the `ib_query_result` before each call. The return value is 1 on success. The schema and
  vectors belong to the result. Call `release(owner)` exactly once when set, including on error.
  Results are materialized in memory, with room reserved for copies and the same limits on
  vector values, columns and type descriptors as native calls.

During module initialization, BEGIN, COMMIT and ROLLBACK delimit changes to the startup session.
A module must close its transaction before returning. Committed changes stay staged until all
registrations succeed. A private in-memory database supports immediate foreign keys between
distinct tables in the same schema. Reference a primary key or a complete UNIQUE key in column
order. A NULL in any referencing column exempts that row. Both endpoints are checked on writes.
Cascading actions and changes that require publishing both existing tables together are unsupported.

## Registered settings

A setting can use a dotted name such as `ducknng.csv_max_columns`. SET, RESET and
`current_setting` use the complete key. `duckdb_settings()` includes an `aliases` list.

An `IB_SETTING` entry publishes a typed option for `SET`, `RESET`, `current_setting` and
`duckdb_settings()`. Settings and functions have separate names. Settings already implemented
by Iceblood take precedence. A module can supply an option that Iceblood otherwise accepts
without using. The CLI applies extension assignments from the startup file in order once
registration finishes.

The setter receives a scope and the new value. It can reject a change or normalize the
value. A session override takes precedence over a global value. Reset behavior follows
the package version. The effective type can differ from the input type, for example when
a BOOLEAN option has an INTEGER default. The [C header](../include/iceblood_extension.h)
describes the callback operations and result encoding. Text values are limited to 8 MiB.
A conversion that needs nested SQL must also fit the nested statement limit.

## Replacement scans and COPY

An `IB_REPLACEMENT` entry runs during binding when a table name could not be resolved.
Existing tables, views and CTEs take precedence. Iceblood calls the registered handlers in
load order with the original name as a VARCHAR. A NULL result declines the name. Otherwise
return one call to a registered table function with positional or named constant arguments, up to 1 MiB. SQL
statements, subqueries and expressions referring to the outer row are invalid. Aliases and
column names on the original reference still apply. With `IB_REPLACEMENT_PATH`, NUL bytes
separate the original identifiers, preserving dots inside quotes. A handler may prefix the
returned call with a default alias and one NUL byte. An explicit SQL alias takes precedence.

An `IB_COPY` entry names a format. Use `COPY (SELECT ...) TO 'file' (FORMAT name)` or
`COPY table FROM 'file' (FORMAT name)`. The [C fixture](../tests/extensions/native_copy.c)
shows both directions. Init receives an `ib_copy` with the path, schema, direction and
scalar options in name order. Bare options are true. Quote text to distinguish it from
numeric or boolean options. All pointers in that descriptor are borrowed during init.

COPY TO passes input batches of up to 2,048 rows. COPY FROM supplies writable output vectors.
Return the number of rows in `count`, including zero at EOF. Iceblood inserts the rows using
the target table's defaults, constraints and transaction. A registered reader cannot be
replayed automatically after a commit conflict. Finalize runs on success, including empty
files. Destroy runs after every successful init. Writers must clean up partial files on
failure. Registered formats require external access and a writable session, and cannot run
through nested SQL.

## Native types

| SQL types | C vector slots |
| --- | --- |
| BOOLEAN, TINYINT, SMALLINT, INTEGER, BIGINT | Signed 64-bit, with 0 or 1 for BOOLEAN |
| UTINYINT, USMALLINT, UINTEGER, UBIGINT | Unsigned 64-bit |
| FLOAT, DOUBLE | `double`, rounded to single precision for FLOAT |
| HUGEINT, UHUGEINT, DECIMAL(p,s) | `ib_wide` in low, high word order. Signed values use two's complement. DECIMAL holds the integer scaled by 10 to the power s |
| DATE, TIME | Signed 64-bit days from 1970-01-01 or microseconds from midnight, respectively |
| TIME_NS, TIME WITH TIME ZONE | Nanoseconds since midnight or a packed local time and UTC offset as specified in the C header |
| BIT, BIGNUM | `ib_string` with ASCII binary digits or a length-prefixed big-endian integer as specified in the C header |
| TIMESTAMP_S, TIMESTAMP_MS | Signed 64-bit microseconds since the Unix epoch, at second or millisecond precision |
| TIMESTAMP, TIMESTAMPTZ, TIMESTAMP_NS, TIMESTAMPTZ_NS | Signed 64-bit microseconds or nanoseconds from the Unix epoch. Zoned timestamps use UTC |
| INTERVAL | `ib_interval` with independent microseconds, days and months |
| VARCHAR, BLOB, UUID, JSON | `ib_string` with an explicit byte count. VARCHAR and JSON use UTF-8, UUID uses 16 bytes in RFC order |
| GEOMETRY, GEOGRAPHY | `ib_string` holding little-endian ISO WKB. The type descriptor carries the coordinate reference system (CRS) |

Use `IB_DECIMAL(p, s)` for precision 1 through 38 and scale 0 through p. Use a validity byte of 0 for SQL NULL
and 1 for a value, including an empty string or zero-length BLOB. A result outside the declared range fails the call.
The original seven type codes and v1 descriptor sizes are unchanged. The DuckDB adapters have their own type limits.

### Polymorphic inputs

Use `IB_ANY` for a whole argument. `IB_ANY_LIST`, `IB_ANY_MAP`, `IB_ANY_STRUCT` and `IB_ANY_UNION` restrict the
outer shape. `IB_ANY_DECIMAL` accepts a concrete DECIMAL precision and scale. `IB_STRING_LITERAL` accepts a text constant. For a scalar with an `IB_ANY` result, set `IB_RESOLVE_SCALAR`.
Its `init` callback receives one row with constants and typed NULLs for other expressions.
The mask in `call.other` distinguishes literal NULLs. Write a single concrete field to the
`ib_table_schema` at `call.out`. Nested fields always require concrete types.
Exact matches take precedence over ANY, followed by conversions. An untyped NULL prefers
ANY and arrives as a NULL INTEGER. A typed NULL retains its type. Aggregate initialization
receives empty vectors with the bound types, including for an empty group.

Read each argument's actual tag from `ib_vector.type`. For a scalar resolver or a call with ANY
parameters and nonzero `argc`, cast the frame to `ib_call_with_types`. Additional shapes start at the module's
type count and are valid for this invocation. See [the ANY fixture](../tests/extensions/any.c).
Dynamic tables can mark typed catch-all keyword slots using `IB_TYPED_OPTIONS` and
`ib_table_with_options`. These slots score as ANY during overload selection.

### Spatial types

Declare an `IB_GEOMETRY` or `IB_GEOGRAPHY` shape with one BLOB field. Set the field name
to the CRS, or an empty string for an unspecified CRS. Use `IB_NESTED(index)` as the type
tag. Iceblood validates WKB, including dimensionality, child types and length, and normalizes
big-endian input. Keep the SRID out of the payload. See [the spatial fixture](../tests/extensions/geo.c).

## Lists, structs, maps and unions

A native `IB_UNION` shape starts with an unnamed UTINYINT tag followed by 1 to 255 named
members. The zero-based tag identifies the active member even when its value is NULL.

In Blood, declare shapes in `Extension.types` and use `.Nested(i)` in the signature.
The [nested example](../extensions/blood_example/nested.blood) passes a struct to a scalar,
returns a map, scans its entries and aggregates lists into a struct.

In C, return the base of an `ib_extension_with_types` and set `base.size` to the size of the whole descriptor.
Use `IB_NESTED(i)` for a constant zero-based index or `ib_nested_type_id(i)` for a computed one.
An `ib_nested_type` has one field for a list, key then value for a map, or named fields in order
for a struct. Fields may refer to other entries in either direction. Overloads compare the complete
types across libraries. Struct names match by position, ignoring ASCII case. Cast explicitly to reorder fields.

A library may declare 1 to 1,024 shapes. No cycles are allowed. Each expanded shape has at most
32 container levels and 4,096 nodes including leaves. A 64 MiB schema budget covers descriptors
and expanded signatures, including repeated references and table columns.

Each non-NULL nested slot holds an `ib_string` of packed little-endian bytes without padding.
The vector carries the root validity. Each child has a one-byte tag, 0 for NULL or 1 followed by the value.
Lists and maps start with a four-byte unsigned count of elements or pairs. Alternate keys and values in a map.
Keys must be present and unique. A struct contains its fields in order with no count.
See [the C fixture](../tests/extensions/nested.c) for examples.

- VARCHAR, BLOB, UUID, JSON, GEOMETRY and GEOGRAPHY start with a four-byte unsigned byte count. UUID has 16 bytes.
- UBIGINT, HUGEINT and UHUGEINT use 16 bytes, low word first. Zero-extend UBIGINT and flip the high
  word's sign bit for UHUGEINT.
- DECIMAL stores the signed unscaled integer in 8 bytes through precision 18 and 16 bytes above it.
- INTERVAL stores microseconds in the low word. The high word is `months * 2^32 + days` minus one
  if microseconds are negative, modulo 2^64.
- Other leaves use the same eight bytes as flat slots, including double precision for FLOAT.

A single packed value can occupy up to 512 MiB. The host checks the whole batch, including repeated
values and space to validate map keys. Scalar and aggregate result batches have a 1 GiB ceiling.
The query memory budget can impose a smaller limit.

## Table functions

By default, a table function declares a fixed schema for each overload. Each scan owns a separate cursor.
Pass positional expressions, including typed NULLs and columns from earlier tables. A table reference can have its own table and column aliases. For example, the Blood example
loaded with `--extension ./blood_example.so=row-` supplies this query.

```sql
select i, label, previous_label
from blood_labels(10000)
where i > 10
limit 3
```

The first row is `(11, 'row-11', 'row-10')`. The binder reads column names and types without opening a
cursor. Dynamic PIVOT discovery requires explicit IN values for native sources, and snapshot selectors cannot
scan them.

A correlated call opens a new cursor for each outer row it reaches, even for repeated arguments.
`LATERAL` is optional. Comma, CROSS, INNER and LEFT joins support correlated calls.
LEFT JOIN emits a NULL-extended row when no row satisfies ON. For example, this returns
`(0, NULL)`, `(1, 0)`, `(2, 0)` and `(2, 1)`.

```sql
select n, i
from range(3) t(n)
left join lateral blood_labels(n) r on true
order by n, i
```

Direct table arguments cannot contain subqueries or volatile expressions. Correlated RIGHT and FULL
joins are unsupported. A correlated CTE runs per reference even with a materialization hint.

For fixed schemas in C, see [the table fixture](../tests/extensions/tables.c). Set `kind = IB_TABLE`, set `result` to the number
of columns (1 through 1,024) and point `user` at an `ib_table` with an array of named fields. The callbacks
receive the table's own user pointer. Column names are unique case-insensitive ASCII identifiers.

1. `init` gets one row of arguments, including NULLs, and zeroed state. Clean up partial initialization on failure.
2. `update` reads capacity from `count`, writes all declared vectors in schema order and sets `count` to the
   rows produced. A short batch continues the scan. Zero ends it. The host copies variable-length results
   before invoking the optional per-call release hook.
3. After successful initialization, `destroy` runs once, including on errors, cancellation and early LIMIT.

### Tables with a schema determined by arguments

In C, set `kind = IB_TABLE`, `flags = IB_DYNAMIC_SCHEMA`, `result = 0` and point `user` at an
`ib_dynamic_table`. Declare positional slots first. Give a positional slot a name to let callers
supply it by name as well. All remaining slots require names. Mark optional slots in the
`optional` bit mask. Arguments must be constant and cannot call scalar extensions. Use a fixed
schema for correlated calls.

The `scalar` callback describes the result during planning without opening a cursor. The `init`
callback binds again when execution opens the cursor. Both receive one row of arguments and a
64-bit presence mask through `other`. A clear bit means the argument was omitted and the
callback should supply its default. An explicit NULL has its bit set.

Return an `ib_table_schema` through `out` in both callbacks. Nested type indexes refer to that
schema's own type array. Iceblood copies the schema before release and compares column order,
names and complete types at open. A mismatch closes the cursor and fails the query. Separate
executions of a prepared statement can return different schemas. Fetch and destroy work as
for fixed schemas.

## Parallel callbacks

Callbacks are serialized by default. Set `IB_PARALLEL` in C or `parallel: true` in Blood for each function
that can run concurrently. The host can split scalar batches and reassemble results in input order.
Each parallel aggregate update gets a distinct state. The host combines partial states in input order.
Table calls on a single cursor stay sequential. Independent cursors may overlap.

The process limits callback concurrency by `--workers` and available runtime threads. Use `--workers 1`
for serial operation. There is no thread affinity. An opted-in callback can overlap a serialized callback,
including one from the same library. Synchronize shared data and release hooks accordingly. Cancellation
waits for in-flight native callbacks to return.

## DuckDB C extensions

Both adapters support scalar, aggregate and table functions. They translate LIST, STRUCT and MAP
values recursively, including NULL children, empty containers and the native leaf types above.
A fixed-size ARRAY travels as a LIST. The adapter checks the declared length. The adapters implement
selected value constructors and conversions. Extensions that need arbitrary DuckDB casts or string
formatting of nested or temporal values can fail.

Table functions use the dynamic schema contract above. The adapters scan with one worker and
request all columns. Iceblood applies projections and rechecks filters, including predicates
sent to remote services by the C++ adapter. When a DuckDB chunk exceeds the
requested capacity, the adapter keeps the remaining rows for the next fetch.

A `DuckDB partial` warning names a skipped signature or planning phase. Other unsupported
registrations can prevent the entire extension from loading. An unsupported parameter, callback or private engine service can also fail when
a statement binds or executes. Test the functions you intend to use. Use the separate adapter below for C++ binaries.
Choose the adapter from the package footer. A download path can identify a newer engine than the binary targets.

### DuckDB C API v2

The optional adapter builds on Linux and macOS. Use the official
[DuckDB 2.0.1 headers](https://github.com/duckdb/duckdb/tree/v2.0.1/src/include) or the
[2.0.0 headers](https://github.com/duckdb/duckdb/tree/v2.0.0/src/include) for the exact version recorded in the
extension. Each build uses a single version. It requires C11 and C++17 compilers, Python 3, Make, `duckdb_v2.h` and
`duckdb_extension_v2.h`. It has no link dependency on DuckDB.

```sh
make -C extensions/duckdb DUCKDB_INCLUDE=/path/to/duckdb/src/include
./iceblood --no-init --extension ./target/duckdb.so=/path/to/iban.duckdb_extension \
  "select iban_bank_id('GB29NWBK60161331926819')"
```

This returns `NWBK` with the Linux ARM64 community build of `iban` for DuckDB 2.0.1. Keep the original filename,
which determines the entry point. Verify the binary in the matching DuckDB installation before loading it.

The adapter accepts packaged `C_STRUCT_UNSTABLE` v2 extensions matching the host platform and the adapter's header
version. Table parameters may be positional only, named only or both. A default value must already
have its declared type. The adapter accepts partition and progress declarations but does not use
them to schedule scans. ANY arguments receive the bound type. GEOMETRY, JSON, aliases with
supported storage types and BLOB-to-GEOMETRY vector casts are supported.

Scalar type resolution sees concrete types and literal arguments. Bind and worker state last
for one Iceblood invocation. Dynamic aliases use their storage type. Aggregate bind gets
typed references and defaults per group and cannot change the result type. Scalar and
aggregate calls accept named arguments, defaults and variadic parameters up to the
64-slot limit. Typed catch-all keyword arguments require matching types.

The adapter registers replacement scans with positional and named literal arguments.
Iceblood applies all filters even when the package provides a filter pushdown callback.
Registered casts can participate in CAST and TRY_CAST. PRAGMA accepts scalar literals.
Unsupported signatures produce partial registration warnings. The C++17 guard
rejects initializers that request a private database through the opaque C factory.
For a package that registers a secret provider through the factory, use a standalone worker,
for example `--extension './target/duckcpp.so=capi:/path/to/duckdb.so=/path/to/quack_weave.duckdb_extension'`.
The worker supplies the supported factory services. Credential discovery and persistent storage
still require separate permission.

C v2 packages can register settings for booleans, integers up to 64 bits, floating-point
values, text and lists of text. Session values shadow global values. For extension settings,
`RESET SESSION` restores the declared default in 2.0.0 and exposes the global value
in 2.0.1. SQL macros can declare typed parameters and scalar defaults. A package can register only macros.
Calls in their bodies must still bind in Iceblood. Multi-file readers accept paths, lists and globs and require
matching field IDs and schemas. File callbacks support regular local files and nonrecursive
POSIX globs. Remote files, custom search paths, rename and deletion are unavailable.

The Arrow importer and exporter exchange flat scalar columns, including decimal128 and
temporal types. Imports copy data into writable chunks and accept large and view layouts
for UTF-8 and binary columns. Nested, dictionary and UUID layouts are unsupported.

### DuckDB C API v1

The stable adapter supports scalar binding, folding, bind-data copies, local state, JSON,
ANY arguments, variadic signatures and registered casts.
Bindings last for one Iceblood invocation across its DuckDB chunks. Replacement scans and
COPY formats use the native callbacks above. Registered primitive settings are available
through SQL and the client context. Overloads of the same arity retain their declared
integer and floating-point widths.

The v1 file service lets trusted readers such as `read_stat` and `zarr` open regular local
files for reading, seek and inspect file sizes. It rejects remote URLs, special files,
extension package paths and write requests. These calls use the operating system permissions
of the process hosting the package. Iceblood's SQL path restrictions do not apply to them.

A stable C alias can refer to an explicitly supplied package. For example, the `arrow`
alias delegates to `nanoarrow`. This uses the already loaded dependency for the alias's
installation and load requests without downloading anything.

```sh
./iceblood --no-init \
  --extension './target/duckv1.so=adapter:./target/duckcpp.so=/path/to/nanoarrow.duckdb_extension;/path/to/arrow.duckdb_extension' \
  "select nanoarrow_version()"
```

Connections can run batches through `duckdb_query`, fetch chunks, read individual values
and append rows. Extract statements separately to prepare each after the preceding statements
have run. Prepared statements support scalar parameters and repeated execution. The adapter
can export primitive, text, binary, temporal, decimal and supported LIST columns through the Arrow C Data
Interface. Spatial query results require a different interface.

Build the separate adapter with DuckDB 2.0.1's `duckdb.h` and `duckdb_extension.h`. It accepts packaged
`C_STRUCT` binaries for API versions 1.2.0 through 1.5.6 on the same platform. The version here identifies
the C API. The v1 adapter also accepts `C_STRUCT_UNSTABLE` packages for v1.3.0, v1.4.4 and
v1.5.2 through v1.5.6. The footer selects a verified function table. The entry point must request
that version or its supported minimum (v1.2.0 for v1.3.0 and v1.4.4, v1.0.0 for v1.5.4). Both adapters can run in the same process.

```sh
make -C extensions/duckdb/v1 DUCKDB_INCLUDE=/path/to/duckdb/src/include
./iceblood --no-init --extension ./target/duckv1.so=/path/to/h3.duckdb_extension \
  "select h3_latlng_to_cell_string(37.7887987, -122.3931578, 9)"
```

This returns `89283082a0fffff` with the Linux ARM64 community build of `h3`. The adapter splits batches at
2,048 rows. For top-level scalar and aggregate arguments, TINYINT, SMALLINT, UTINYINT and USMALLINT use INTEGER arguments, UINTEGER uses BIGINT and
FLOAT uses DOUBLE. A narrowing conversion can fail at execution. Overloads that become indistinguishable
fail at startup. Overload selection uses these wider types. Cast to BIGINT explicitly to avoid selecting
a narrow integer overload for an INTEGER argument. Aggregate state size must be fixed at registration.
Aggregate updates receive nullable rows after FILTER. Default scalars receive mixed batches and propagate NULLs.

Table arguments and nested children retain their declared widths. The adapter skips unsupported
signatures, including unsupported argument or result types. A module must register a function
or leave a new or changed SQL macro in the startup session. To check a list result with the same H3 library, run
`select len(h3_get_res0_cells())` and expect 122 cells.

For an isolated v1 package use
`--extension './target/duckcpp.so=capi:/path/to/duckv1.so=/path/to/python_udf.duckdb_extension'`.
Set `PYUD_PYTHON_LIB` to the absolute path of a trusted CPython shared library. For
`quackformers`, use the worker and set both `BERT_MODEL_FOLDER` and `JINA_MODEL_FOLDER`
to absolute directories containing `tokenizer.json` and `model.safetensors`. The adapter
checks the files before loading the package. It does not download models.

Use the same worker form for `semantic_views` 0.22.2 with C API 1.5.6. The package
can register its catalog entries and validate YAML. Iceblood reads the session's
`semantic_layer._definitions` table for listings, descriptions, columns, dimensions,
facts, metrics and materializations. These reads see staged changes and rollback.
A missing source or an expression that cannot be bound can leave the displayed type
empty. Inspection does not run the stored expressions. The adapter rejects DuckFlight
0.2.7 before its bundled core can initialize against an incompatible database handle.

## DuckDB C++ extensions

The experimental C++ adapter accepts Linux ARM64 packages for DuckDB 2.0.0 and 2.0.1.
Build it with Make, a C++17 compiler, the libstdc++ C++11 ABI, glibc 2.34 or newer
and the libcurl development headers for version 7.85 or newer.
Neither the build nor execution requires a DuckDB installation, headers or library.

```sh
make -C extensions/duckdb/cpp
./iceblood --no-init --extension ./target/duckcpp.so=/path/to/poached.duckdb_extension \
  "select byte_position, category from tokenize_sql('select x from t') order by byte_position"
```

The 2.0.1 community build of `poached` returns four tokens at byte positions 0, 7, 9 and 14.
Keep the original package filename. Install `duckcpp.so` and `duckcpp-worker` from the same build
in the same directory. Each `--extension` group runs in its own Iceblood helper process. Iceblood plans and
executes the SQL. The helper calls the package's native code and exchanges batched values with
Iceblood over a private socket.

### Explicit dependencies

List trusted packages in load order, separated by semicolons, with the C++ parent last.
Quote the whole argument in a shell. For example, to load Delta with Parquet, run

```sh
./iceblood --no-init \
  --extension './target/duckcpp.so=/path/to/parquet.duckdb_extension;/path/to/delta.duckdb_extension' \
  "select * from delta_scan('/path/to/table')"
```

The group shares a worker and a catalog. Use the same platform and DuckDB patch release
throughout. Duplicate names and version mismatches fail before initialization. Loading a
package does not authorize downloads or a search for adjacent libraries.

For a C v2 dependency such as Avro in 2.0.1, use
`capi:/path/to/adapter.so=/path/to/avro.duckdb_extension` as one entry in the list. C
functions are visible to Iceblood SQL. They have no private C++ catalog objects. Mixed
groups require compatible nested type registries. The worker forwards COPY, replacement
scans, settings, casts and private callbacks. Load the C adapter separately for macros
that need the SQL host during initialization. Partial registration warnings apply to the group.

**Load only trusted packages.** The helper inherits your permissions. It isolates process faults
but provides no sandbox or signature verification. A worker that exits unexpectedly fails the
current operation. Restart the CLI to reload that package. Cancellation waits for a running
callback. Worker allocations are separate from the query memory budget. A message can occupy
up to 1 GiB, including framing, with a 512 MiB limit per variable-length value.

### Compatibility

- Scalars and aggregates support named and optional parameters, variadic calls and
  keyword options, up to 4,096 slots. Scalar and aggregate signatures can use native leaves, LIST, STRUCT, MAP and UNION. Aggregate
  updates see NULLs after FILTER. Scalar bind and local state last for one Iceblood callback.
  Scalar bind callbacks see literal arguments as constants, including casts and negation of
  literals. Aggregate bind can also receive constants. Other inputs are typed references. Scalar and aggregate
  bind callbacks can supply the result type. A scalar expression callback can return a constant,
  an input reference, the original implementation, a range-guarded temporal predicate or
  division of its two original operands. Iceblood executes the `core_functions` list
  transform, filter and reduce overloads with its own vector kernels. They accept captures,
  element positions and a seed for reduction. Custom lambda callbacks, arbitrary expression
  trees, argument rewrites and writes to foreign databases are unsupported.
- Dynamic tables accept constants, named arguments, typed defaults and supported typed keyword
  options and their aliases. A name and its alias cannot both supply the same argument.
  A table function may select its scan during binding, including a projected logical GET.
  A replacement can pass opaque objects to a table function inside the same worker. SQL cannot
  supply a pointer as a number or BLOB. Plan-only scans appear in the
  function catalog and reject direct calls when they have no bind callback. For Arrow IPC buffer inputs, pass a
  list of BLOBs. The worker owns the bytes until the cursor closes.
  Option values are cast after overload selection. Scans request all columns on one worker.
  A table in/out callback can consume a constant row or a single positional TABLE argument.
  Iceblood describes a self-contained read-only subquery, materializes it for execution,
  sends batches and drains the final output. A TABLE input cannot depend on outer bindings,
  parameters or recursive extension calls.
  Table replacements can return a query or a constant projection over a dummy scan. Iceblood
  binds the generated SQL for its schema and materializes it at execution. Outer CTEs,
  correlated plans, arbitrary operators, and asynchronous scans are unsupported.
- Airport's `airport_take_flight` and VGI's `vgi_table_scan` can send predicates to the
  remote service. A VGI worker must enable filter pushdown. A filter directly above a scan
  can push comparisons between a column and a constant, `IS NULL` and `IS NOT NULL`,
  including multiple conditions joined by `AND`. Supported columns are booleans, integers
  through 64 bits, floating-point numbers, VARCHAR, DATE, TIME and TIMESTAMP. Disjunctions,
  casts on columns and computed expressions stay local. Iceblood rechecks the full filter
  even when the service returns unfiltered rows.
- Packages can open local files for reading or writing, seek, sync, inspect metadata,
  list or create directories, create parent directories recursively and scan globs. For example, `select count(*) from read_lines('logs/*.txt')`
  scans matching text files. Path expansion honors the file opener's home and search path.
  A package can register filesystem providers and compression codecs. A provider that returned
  a handle or extended glob result stays alive until worker exit, even after unregistration.
  To use a provider with Iceblood's CSV, JSON, `read_text`, `read_blob` or single-file COPY
  paths, set `ICEBLOOD_EXTENSION_FILESYSTEM_PATHS` to the exact paths, one per line. A shell
  pipeline can execute commands. Only allow commands you trust. External access must be enabled
  and the filesystem must be permitted. Streams are limited to 32 MiB per call.
  Memory mapping, extended directory listings, directory changes, renames and general deletion
  are unsupported. Aborting an exclusive creation can remove the newly created file.
- The worker catalog exposes `read_csv` for a path or list of paths. For example, the Glue
  package can supply the Hive file list and column types. Iceblood reads the selected files,
  checks the schema at execution and materializes the result. Per-file open options and
  projection pushdown are unavailable.
- The worker publishes settings for booleans, numbers, text, ENUM labels, temporal values, UUIDs
  and supported lists and maps of scalar values. Changing a setting does not activate an unsupported provider or planner hook.
  Debug and deprecated options are hidden from `duckdb_settings()`.
- Extension observers receive load success and failure events. Worker clients invoke
  connection and state callbacks for scalar batches, table cursors and imported SQL calls.
  Statement callbacks require 2.0.1. A failed cursor reports rollback at close.
- A parser callback can supply a single query or a synchronous read-only table plan.
  Iceblood checks returned SQL before binding it. Parser overrides, dialects and grammar
  selection use the session settings offered by the loaded packages. Grammar selection
  must stay within one worker. Some grammars need an exported package parser. The adapter
  matches supported PEG rules, including multiword CAST and TRY_CAST alternatives,
  and handles nested query pipelines. Private parser transformations still require a
  compatible exported callback.
  A pipeline can end in COPY TO. Iceblood binds the destination expression, options and
  parameters from the original final top-level stage. An extension cannot substitute a destination.
  Parser failures can pass to registered operator binders that return constant projections,
  literal VALUES, ordered and limited results or a retained PRQL SELECT. A standalone
  operator can handle a failed SELECT bind. Unary operators can emit several batches per
  input and flush at the end. Custom DDL and arbitrary physical operators remain unsupported.
- Pre-bind observers can inspect SELECTs with parameters, joins, subqueries, recursive CTEs,
  windows and UNION. Post-bind and optimizer callbacks can rewrite supported expressions
  in scans, filters, projections, joins, grouping sets, windows, set operations and CTEs.
  These include correlated aggregates, dependent ranges, dynamic window offsets and
  list lambdas with captures. Callbacks can inspect ordered `list` and `string_agg`
  aggregates, including DISTINCT, FILTER and constant separators. These plans allow
  inspection only. Their internal windows depend on the surrounding aggregate and
  the order of equal values. Nested lambdas and some packed
  list literals still skip planning callbacks. When a plan cannot be represented,
  the warning identifies the skipped phase and the unsupported part of the plan.
  A replacement subtree must bind to its actual inputs and preserve the result schema.
  It can retain existing scans but cannot invent scan arguments. Structural replacements
  exclude recursive plans and plans with existing physical taps. Keyed recursion, offset
  RANGE frames and arbitrary extension expressions remain unsupported.
  Set `ICEBLOOD_TRACE_PLANNING=1` to log callback invocations, unsupported shapes and rewrite
  decisions to stderr. Unary physical taps receive in-memory batches on the selected edges.
  The worker checks that the tap preserves the input rows.
  SQL value callbacks run after column lookup and before built-in fallback.
- Catalog lookups include window metadata and coordinate systems.
  Buffer services provide bounded in-memory file reads without persistent caching or spilling.
  CSV and JSON scans and COPY can use registered compression codecs by name or suffix.
  The 32 MiB stream limit applies. `read_blob` and `read_text` still read the original bytes.
- Loading spatial enables RTREE indexes on geometry columns and the 2.0.1 clustering
  windows `ST_ClusterDBSCAN` and `ST_ClusterKMeans`. Clustering processes whole partitions.
  Dense DBSCAN partitions can take quadratic time. DuckIR enables `DUCKIR_VSS` indexes
  on fixed-length FLOAT arrays with `cosine` or `l2sq`. These use Iceblood index storage.
  Matching single-key distance queries can use approximate nearest neighbors.
  Create and drop indexes outside transactions. Use `REINDEX` to repair damaged parts.
  DuckDB storage objects and package-specific index inspection remain unavailable.
- With `query_condition_cache`, build or inspect a filter on a temporary table with
  an unshadowed `rowid`. Use a standalone SELECT for builds and statistics resets.
  Iceblood caches candidate vectors for deterministic filters, rechecks the predicate
  and invalidates entries when the snapshot or schema changes. Memory statistics count
  the native bitmaps.
- With the standalone 2.0.1 `semantic_layer` package at `a361b69211`, define a local
  semantic view over Iceberg tables and query it with `semantic_view(...)`. The package
  binds dimensions and metrics, including grouped `sum`, `count(*)` and `count(column)`.
  Changes to source rows follow the transaction. The package keeps a new model
  after `ROLLBACK`, as it does in DuckDB. Model creation permits one read-only catalog
  transaction. Queries through the package's own SQL engine and persistent
  materializations remain unsupported.
- With `anofox_scenario`, local delta scenarios support creation, parent links, freeze,
  unfreeze and drop. Use standalone statements for changes. `SHOW SCENARIOS` and
  `scenario_list()` read the same session table, including uncommitted changes.
  The registry is separate for each local database and expires at session close.
  Materialized scenarios, declared keys, foreign bases, named scenario reads,
  merges and diffs are unsupported.
- With `duck_schema`, use `duck_schema_version()` to list histories or pass a table
  name to look up one history. The `catalog_name` and `schema_name` options select
  the namespace. Iceblood reads `_duck_schema.table_versions` in the caller's
  transaction. A staged migration is visible until rollback. The package's separate
  connection in DuckDB sees only committed versions. This support covers inspection.
- Load `duck_schema` before `filesystem_metadata`. In a writable session database,
  Iceblood creates the version 1 cache table and records its migration.
  `fs_metadata_schema_version()` reads the current history. Use `catalog_name` to
  inspect another database. Persistent folders require an existing migration.
- With `dqtest`, use `CALL dq_init()` or a direct scan of `dq_init()` to create
  the test and result tables and their indexes in a session database. Check the
  returned status for DDL errors. The changes participate in the caller's transaction.
- With `dryrun`, pass a single SELECT over explicit Parquet paths to `dryrun(sql)`.
  Iceblood estimates compressed column and footer bytes from file metadata without
  running the SELECT. Joins and set operations use conservative row group estimates.
- With `table_inspector`, use `inspect_database()` or pass a persistent Iceberg
  database name. Sizes measure live data files and separate search index parts.
  Bloom filters embedded in data files count toward data bytes.
- With `erpl_odata`, `odp_odata_list_subscriptions()` reads version 2 rows from
  `erpl_web.odp_subscriptions` in a writable persistent local database. A missing
  table returns no rows. Listing never creates or migrates subscription state.
- With `delta_export`, run `CALL delta_export()` or
  `SELECT table_name, status FROM delta_export(tables := ['inventory.stock'])`.
  Put the DuckLake metadata tables in the default database or attach one
  metadata catalog named `__ducklake_metadata_<name>`. Include the inline data
  registry, its tables and any `ducklake_inlined_delete_<table_id>` tables
  when copying a metadata snapshot. Keep the column history. For imported
  files include `ducklake_column_mapping` and `ducklake_name_mapping`. Select tables before
  export with `tables` and `schemas`. Use a direct call outside a transaction.
  Only summaries that need no writes can be joined or filtered with `WHERE`.
  The package reports `needs_export` for a successful export.
  Iceblood writes Delta JSON commits, Parquet checkpoints and deletion vectors
  beside the data. Use absolute local paths or prefixes in S3-compatible storage,
  Google Cloud Storage or Azure Blob Storage. Configure credentials and endpoints
  as for other Iceblood reads and writes. Keep the DuckLake metadata and data files
  stable during export and retain the complete JSON history. Use stable table and
  schema UUIDs. A commit is atomic for one table. A retry can repair an interrupted
  checkpoint or pointer update. Unchanged tables reuse the same version.

  DuckLake 1.0 and 1.1 inline inserts become content-addressed Parquet files.
  Iceblood keeps the original catalog intact, reads live row versions by column ID
  and applies inline and Parquet deletes. Generated files and row IDs share a
  quarter of the session memory limit across the export.

  Renames, dropped columns, reused names, imported files and names containing
  spaces can enable Delta name mapping. Readers then need support for the
  `columnMapping` table feature. Physical names and field IDs stay stable
  across renames, including inside structs. A replacement gets a different
  identity even when the SQL name is unchanged. Supported widening steps
  are recorded with `typeWidening`. An incompatible change can return
  `needs_rewrite` without publishing a version.

  Files that need projection, including imports from outside the table,
  become immutable Parquet files beneath the table root. Iceblood preserves
  physical row positions for deletion vectors and fills absent fields with
  their initial defaults, leaving stored nulls intact. The original files
  remain available to earlier snapshots. Rewriting requires room for a file's
  sorted rows and encoded output. Unsupported layouts and lossy timestamp
  conversions fail before publication.

  An unfiltered call or a schema selection also cleans up dropped tables. A
  table-only selection skips cleanup. Iceblood requires a dropped catalog row,
  no live table sharing the identity or location, and a verifiable Delta history.
  It removes the owned log files and matching Iceblood deletion vectors, leaving
  data files, unrelated objects and the local lock directory intact. Expired
  catalog entries and unverified sidecars are insufficient evidence for deletion.
  A failed cleanup can be retried while the remaining history proves ownership.

  Remote writers use conditional writes and deletes and a renewable 15-minute
  lease. Allow object listing, reads, conditional creation, replacement and
  deletion. Keep clocks synchronized and allow each mutation to finish
  within the lease’s two-minute safety margin. An uncertain write can leave a lease until it expires.
  Coordinate other writers separately, including local processes that do not
  honor the log lock. Always export from a current metadata snapshot.
- With standalone DuckDB 2.0.1 `duckpgq` at `7e300af593`, run
  `SET active_grammar_extensions = ['duckpgq']` in each session before
  `CREATE PROPERTY GRAPH`, `DESCRIBE PROPERTY GRAPH`, `DROP PROPERTY GRAPH`
  or `GRAPH_TABLE`. Iceblood stores definitions in `main.__duckpgq_internal`
  and reads the current vertex and edge tables for each match. Use a persistent
  database to reopen the graph. For example, given `people(id, name)` and
  `links(src, dst)` in the same database, the following query returns the
  length of a shortest path of one to four edges from person 1 to each match.

  ```sql
  set active_grammar_extensions = ['duckpgq'];
  create property graph social vertex tables (people)
    edge tables (links source key (src) references people(id)
                      destination key (dst) references people(id));
  from graph_table(social match p = any shortest (a:people)-[e:links]->{1,4}(b:people)
                   where a.id = 1 columns(b.name, path_length(p) as hops));
  ```

  Repeated steps can cross vertex tables. In Iceblood an anonymous quantified
  edge such as `(a:author)-[]->{2}(p:press)` can follow two different edge
  tables through an intermediate book. A named or labeled edge must resolve
  unambiguously. As in DuckPGQ, `{0,1}` selects a single edge. Use `?` for an
  optional edge. A zero-hop path stays on the same vertex in the same table.
  Path functions return table-local row IDs, so numbers can repeat.
  Provide unique, valid keys on every candidate edge table within the upper
  bound, even on shorter routes excluded by the lower bound. Recursive
  traversal can visit every reachable pair.
  For weighted paths, Iceblood adds `ANY CHEAPEST`, `COST` and `path_cost`.
  Given a numeric `fare` property on links, this returns the cheapest routes
  from person 1 and the edge IDs in traversal order.

  ```sql
  from graph_table(social match p = any cheapest (a:people)-[e:links]->+(b:people)
                   cost e.fare where a.id = 1
                   columns(b.name, path_cost(p) as fare, edges(p) as route));
  ```

  Use an unqualified property such as `COST fare` across several steps or
  edge tables. A null weight or endpoint excludes the edge. Weights must be
  finite and nonnegative. Integer paths sum as BIGINT. For decimal and
  integer weights, Iceblood compares and adds costs exactly as DECIMAL(38,s),
  where s is the largest decimal scale among the candidate edge tables.
  Totals outside that precision fail. A step with floating-point weights
  uses DOUBLE, as does the final total for a chain containing such a step.
  Ties favor fewer hops, then the lexicographically first row IDs. Put edge
  filters inside the pattern to exclude candidates before ranking. The outer
  `WHERE` filters the winners. The search evaluates all endpoint pairs,
  so overflow on another pair can still fail the query.

  Use `(a:people)-[e:links]->?(b:people)` for an optional weighted edge.
  If no eligible edge matches, the path keeps its prefix, cost and hop
  count. The new edge and destination variables are NULL. A real edge
  with zero cost still counts as one hop. Both variables must be new.

  ```sql
  summarize property graph social;
  from pagerank(social, people, links);
  from weakly_connected_component(social, people, links);
  from local_clustering_coefficient(social, people, links);
  ```

  Use graph, vertex label and edge label in that order. Both endpoint
  tables contribute to the calculation. The vertex label selects which
  table's rows to return. For example, for loans from readers to books,
  `pagerank(library, books, loans)` returns the book keys and scores.
  Equal keys in different tables identify distinct vertices. Iceblood
  joins complete composite keys and honors sub-labels. Results show the
  first key column of the selected table and the score or component ID.

  PageRank follows directed edges. Components and local clustering use
  undirected neighbors. With two different endpoint tables, edges with
  a null endpoint are omitted, isolated vertices remain and clustering
  is zero because no triangle is possible. Component IDs depend on
  traversal order. The estimated graph working set is limited to 1 GiB
  or the lower session limit. Materializing input rows can raise peak
  memory above that estimate.
  Summaries use the first key column for degrees and approximate quartiles.
  `PRAGMA show_property_graphs` lists definitions. The catalog follows the
  database's transaction limits, including single-table commits in local folders.
- The same package exposes session-local compressed sparse row arrays via
  `create_csr_vertex` and `create_csr_edge`. Use a constant integer ID and
  supply all degrees before edges. Scan vertices, edges or weights with
  `get_csr_v`, `get_csr_e` and `get_csr_w`. Traversal consumes the array at
  the end of the statement. Otherwise release it with `delete_csr`.
  Use `iterativelength2` for sparse IDs and directed paths. Bidirectional
  search requires symmetric edges. Weighted searches require nonnegative
  finite weights. The worker limits CSR and traversal storage to 1 GiB
  and blocks mutations during scans.
- Each worker tracks its loaded package, connections, function catalog and object cache.
  Each client gets its own settings, random generator and read-only catalog transaction.
  Extensions can look up schemas, tables, views and column types in the current Iceblood
  database, attached databases and temporary catalog. A package can scan Iceberg tables
  by column, including repeated projections, integer comparisons and null tests. Each
  scan materializes one read-only query and returns up to 2,048 rows per batch. A
  changed table UUID, schema or snapshot requires a fresh bind. Row IDs, sampling,
  partial reads of nested columns and direct access to DuckDB storage are unavailable.
  The worker can ask Iceblood for casts
  and reports one execution thread. Nested namespaces, constraints, generated
  expressions, storage blocks, task scheduling and the DuckDB OS utility service
  are unavailable.
- Packages importing the supported C++ connection and result methods can issue nested SQL
  during startup and callbacks. Prepared statements accept consecutive positional scalar
  parameters. A package can extract SELECT statements and inspect the result columns
  of a bound statement without running it. Parameter types are unknown at bind time.
  The worker binds parameter-dependent metadata at execution. Batches return the
  final result. Retained results support both sequential and random reads. Submission is synchronous. Typed value access requires a non-NULL value of
  the requested type. Write metadata identifies a modification without naming its catalog.
- A package can open and close its own connection. Its local settings are separate, but
  SQL forwarded to Iceblood sees the calling session. A statically linked copy of
  `Connection::Query` calls the package's private planner. The connection guard rejects
  those queries. A direct call to a private client method outside that guard can still
  terminate the worker.
  Package authors can include [iceblood_duckdb.h](../include/iceblood_duckdb.h) and test the weak
  symbol `iceblood_duckdb_host_v1`. If absent, use the usual DuckDB connection. When present,
  call it on the callback thread. A null result means host SQL is unavailable. Use
  `host->query_plan` for a single read-only query and release the returned result after use.
  Existing packages with private query code need to adopt this interface.
  A writable callback can register a macro in the default catalog using the session transaction.
- The worker resolves unbound DECIMAL and named template parameters from concrete input types.
  Supported signatures include BIT, BIGNUM, TIME_NS and TIME WITH TIME ZONE.
  ANY parameters can receive primitive and nested types. The adapter also accepts LIST(ANY)
  and checks the outer list type before calling the package. GEOMETRY preserves its CRS and JSON
  retains its SQL type. Text assigned to a geometry column goes through Iceblood's WKT parser.
  Top-level aliases participate in overload resolution and registered casts. For example, the
  community `geography` package uses tagged S2 bytes. Use `s2_aswkb` and `s2_geogfromwkb` for explicit conversion.
- ARRAY values use LIST storage with an exact length. A wildcard length requires a non-null
  input and a consistent length across the batch. ENUM uses labels. TUPLE uses an ordered
  STRUCT. UNION retains its tag and member names. VARIANT uses JSON for representable values and rejects
  unsupported payloads, including binary and temporal values. Alias identity can be lost inside
  STRUCT fields, through ANY parameters and when values are persisted.
- Scalar and table macros expand through Iceblood's macro binder. Overloads that require
  type resolution at the same arity are skipped. Use `system.main` to qualify an extension
  scalar macro shadowed by a session macro. A PRAGMA may execute a callback or return
  one parameterless query. Describing an extension PRAGMA without running it is unsupported.
- Use ATTACH with a registered storage type for read-only catalog listings and table scans.
  A provider can expose a path prefix, typed options and on-demand table lookup.
  Registrations that delegate storage to the host can use a native `:memory:` attachment.
  One statement shares a snapshot of each external attachment. Scans inside explicit transactions,
  generated columns, time travel, native views and writes to these attachments are unsupported.
- Replacement scans can supply a table call with constant arguments. Registered COPY
  formats support synchronous readers, ordinary writers and ordered prepare/flush batches.
  A writer can rebind to another registered format while preserving its source and destination.
  The adapter also recognizes a matching document formatter and row writer in one package.
  A rewrite can also redirect to a built-in format. The host checks the destination, input,
  scalar options and result schema and rejects cycles. Local files publish after successful
  finalization. A paired MIINT writer requires new destinations with one `{ORIENTATION}`
  in the filename. GFF3 output includes the version line.
- A local Hudi append requires autocommit, an unpartitioned append-only table and a clean
  timeline. Iceblood stages the new files and publishes the completed commit last. Use one
  writer at a time. DuckPort Iceberg COPY requires a unique matching attached REST catalog
  with staged creation and a matching storage root.
- Google Sheets, SharePoint and Feishu Bitable writers receive provider resource identifiers.
  External access and the provider's filesystem must be enabled. The provider owns publication.
  A failure can leave a partial write. Check the destination before retrying.
- Extension secret providers can create, match and drop temporary secrets from explicit
  scalar, list and map options. Built-in authentication takes precedence. Request a specific
  worker with a qualified provider such as `PROVIDER 'httpfs.config'`. The extension path
  uses explicit credentials by default. To allow credential discovery, list qualified
  providers in `ICEBLOOD_EXTENSION_CREDENTIAL_PROVIDERS`, separated by commas, and request
  the qualified provider in SQL. To enable an extension store, list `worker.store` in
  `ICEBLOOD_EXTENSION_SECRET_STORES`. Use `CREATE PERSISTENT SECRET name IN store` for a
  durable entry and `DROP SECRET name FROM store` to remove it. Metadata is redacted.
- Select a registered profile renderer with `SET enable_profiling = 'format_name'`. The
  chosen renderer receives the query text and plan. Scan metrics can also appear in JSON profiles.
- Logging is off by default. For a package that registers log types or sinks, call
  `iceblood_<module>_logging(action, value)`. Use `types`, `sinks`, `read`, `flush`, `clear`
  or `disable` with an empty value. `enable` takes a type or an empty value for all types,
  and `sink` selects a registered sink or `memory`. The memory log retains up to 1,024 entries
  and 1 MiB. Reading a custom sink is unsupported.
- A `DuckDB partial` warning identifies skipped registrations or hooks. A package can load
  with only a subset of its functions. The adapter disables automatic dependency installation
  and loading.
- Packages can register HTTP transports. The built-in provider dynamically loads libcurl
  7.85 or newer, verifies TLS certificates and follows same-origin GET and HEAD redirects.
  It does not retry POST or streaming callbacks.
- C++ packages can contain statically linked DuckDB code and use private engine objects.
  Matching version and platform metadata alone cannot guarantee compatibility. Check the
  particular queries you intend to run.

## Verification

Test the native ABI and SQL execution with Python 3, a C11 compiler and the local CLI. Add `--blood`
to exercise the [compiled Blood example](../extensions/blood_example/README.md) and call both libraries
in the same query. These tests run without DuckDB.

```sh
blood test pkg/extsdk pkg/extension
python3 tests/extensions/check.py ./iceblood --blood ./blood_example.so
```

To exercise the C++ adapter, including registration, callback ownership and process failures,
use the native fixture suite with OpenSSL available for its loopback TLS test. The community runner accepts explicit paths to trusted packages
and compares against recorded rows. Both commands run without DuckDB.

```sh
make -C extensions/duckdb/cpp check ICEBLOOD="$PWD/iceblood"
python3 tests/extensions/cpp_community.py ./iceblood ./target/duckcpp.so /path/to/poached.duckdb_extension
```

For an optional comparison against a signed community installation, add
`--reference /path/to/python --extension-directory /path/to/extension-directory` to the
community runner. It checks that the two engines use byte-identical packages. To check
layouts against upstream declarations, run `make -C extensions/duckdb/cpp layout PATCH=1
DUCKDB_INCLUDE=/path/to/duckdb/src/include` with the 2.0.1 headers, or `PATCH=0` with 2.0.0.

For core packages, run the signed comparison offline with a matching Python interpreter.
The runner verifies each package and checks that the probe cannot already run in plain Iceblood.
Supply Parquet for Delta, Glue and Iceberg. Include Avro for Iceberg as well. The runner
checks that the dependencies alone cannot answer a query meant for the parent package.

```sh
python3 tests/extensions/cpp_core.py ./iceblood ./target/duckcpp.so --reference /path/to/python \
  --v1 ./target/duckv1.so --v2 ./target/duckv2.so /path/to/core/*.gz
```

To check the C adapters, use DuckDB 2.0.1's Python package and headers. Add
`--cpp ./target/duckcpp.so` to the first command to include mixed dependency groups.

```sh
python3 tests/extensions/check.py ./iceblood ./target/duckdb.so /path/to/duckdb/src/include
python3 tests/extensions/check_v1.py ./iceblood ./target/duckv1.so /path/to/duckdb/src/include
python3 tests/extensions/cpp_v1_catalog.py ./iceblood ./target/duckcpp.so ./target/duckv1.so /path/to/duckdb/src/include
```

The runners compile and package each public C fixture once and run the same binary in both engines.
They compare nested results and table scans, then check Iceblood-specific error and cleanup paths.
Only the test's in-memory DuckDB connection accepts the locally built unsigned fixture.
