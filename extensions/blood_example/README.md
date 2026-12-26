# Writing an Iceblood extension in Blood

From the repository root with the [pinned Blood toolchain](../../docs/getting-started.md) and
an Iceblood executable built from this checkout, build the extension as a shared library and load it at startup.

```sh
blood build extensions/blood_example --emit cdylib -o blood_example.so
./iceblood --no-init --extension './blood_example.so=Hi, ' \
  "select blood_square(3::bigint), blood_greet('Nico')"
./iceblood --no-init --extension ./blood_example.so \
  "select blood_sum_squares(i) from range(4) t(i)"
```

The first query returns `9` and `Hi, Nico`. The second returns `14`. The text after `=` is the
configuration passed to the extension, empty by default. Load only trusted libraries. They run
inside the database process.

## Add a function

- [package.blood](package.blood) depends on [extsdk](../../pkg/extsdk) with `allow_ffi: true`.
  Its FFI symbol list covers the entry point and the example's callback names.
- [functions.blood](functions.blood) implements `extsdk.Scalar` on a type per scalar and
  `extsdk.Aggregate` on the state of one group. Arguments and results use `extsdk.Value`.
  Match on `.Bool`, `.Integer`, `.Bigint`, `.Ubigint`, `.Double`, `.Varchar`, `.Blob` or `.Null`.
  Return `.Ok(.Null)` for SQL NULL and `.Err("reason")` for a query error.
- [export.blood](export.blood) declares each SQL signature in `extsdk.Function`. Pair each
  `@c_fn` with a matching `@c_symbol` to supply the callback address. Keep the single
  `@export("iceblood_extension_init_v1")` entry point. The SDK copies the configuration
  and descriptors and manages result buffers through the host's release callback.

By default a NULL argument produces a NULL scalar result or skips an aggregate update.
Set `called_on_null: true` to receive those rows. Set `volatile: true` for a scalar whose
result can change between calls with the same arguments.

An aggregate starts with `extsdk.initialize` and receives one `update` per input row. In `combine`, merge
the other state into the first and leave the other valid. In `finalize`, handle a group that
received no rows. The SDK owns destruction. Use a portable, storable Blood state, which can
include strings and vectors. Report arithmetic errors explicitly, as in `SumSquares`, so
the caller gets a diagnostic.
