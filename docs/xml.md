# XML files

iceblood can query standalone XML files directly on local disk, in any [supported object store](storage.md#object-stores), or over HTTP/HTTPS—following DuckDB's `webbed` `read_xml` interface.

```sql
FROM 'items.xml';
SELECT id, v FROM read_xml('items.xml', record_element := 'item') ORDER BY id;
SELECT * FROM read_xml('s3://bucket/data/*/*.xml.gz', hive_partitioning := true, union_by_name := true);
SELECT * FROM read_xml('items.xml', columns := {'id': 'BIGINT', 'tags': 'VARCHAR[]'});
SELECT xml FROM read_xml_objects('items.xml');
```

## File detection and table functions

- **Direct paths in `FROM`**: Paths or globs ending in `.xml` (optionally followed by `.gz` or `.zst`) can be queried directly as tables.
- **Explicit table functions**: Use `read_xml` to parse repeated elements into typed rows, and `read_xml_objects` to return one row per file with a single `xml` (`VARCHAR`) column.
- **Globs, file lists, and Hive partitioning**: Wildcards, path lists, and Hive partition directories (`year=2026/...`) behave the same as in [Parquet files](parquet.md#reading-parquet-files).

## Record selection and schema inference

- **Records**: When `record_element` (or its alias `row_tag`) is omitted, direct children of the root element (or of `root_element`, if set) are rows. When set to `name` or `//name`, outermost matching elements are rows; a matching element nested inside an active record becomes a child field of that record. Other XPath expressions are refused.
- **Columns**: Attributes and child elements of sampled records become columns in order of first appearance. Absent children are `NULL`. Names that differ only in case are disambiguated with a numeric suffix (`id`, `ID_1`).
- **Lists and structs**: A child element seen more than once inside any sampled parent becomes a `LIST` in all rows. A child element with attributes or child elements becomes a `STRUCT`; non-whitespace text alongside them is stored in `"#text"`.
- **Attribute collisions**: With `attr_mode = 'columns'` (default), an attribute whose name collides with a child element on the same element is prefixed with `attr_prefix` (default `'@'`). XML namespace declarations (`xmlns`, `xmlns:*`) are ignored.
- **Types**: Element text is inferred as `BOOLEAN`, `BIGINT`, `DOUBLE`, `DATE`, `TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, or `VARCHAR`. XML attributes default to `VARCHAR` unless typed via `columns`. Values that would lose information—leading zeros (`'007'`), leading `+` (`'+5'`), leading/trailing whitespace (`' 5 '`), scientific notation (`'1e5'`), hex (`'0x10'`), `'-0'`, `'NaN'`, and `'Infinity'`—stay `VARCHAR`. Files up to 16 MB unpacked are sampled in full by default; larger files sample `sample_size` records (default `20480`). After the sample, a value that does not fit its inferred type names the column and file, and an unexpected element or attribute (in single-file inferred reads), a repeat in a non-list column, or child elements/attributes in a non-struct column fails with file, line, and path, naming `sample_size`, `columns`, `force_list`, and `ignore_errors`. With `columns` given, unlisted names are omitted silently while repeats or structs in scalar columns still fail unless `ignore_errors = true`.
- **Encodings and security**: UTF-8 (with or without BOM) is read natively; UTF-16 (by BOM) and ISO-8859-1 / windows-1252 (by XML declaration) are converted first; other encodings are refused by name. `DOCTYPE` declarations without entities are skipped, while any `<!ENTITY` declaration or parameter entity reference is refused (no external entities or entity expansion). Nesting depth is capped at 256 without recursion.

## Options

| Option | Description |
|---|---|
| `record_element`, `row_tag` | Element name or `//name` selecting rows (default: direct children of root) |
| `root_element` | Container element whose children or descendants are scanned (fails if absent) |
| `attr_mode` | `'columns'` (default), `'prefixed'`, or `'discard'` |
| `attr_prefix` | Prefix for prefixed or colliding attributes (default: `'@'`) |
| `force_list` | Element name or list of names forced to `LIST` even when occurring once |
| `nullstr` | Text value or list of values treated as `NULL` |
| `all_varchar` | Keep all leaf values as `VARCHAR` (default: `false`) |
| `empty_elements` | How empty leaf elements are represented: `'null'` (default), `'object'`, or `'string'` |
| `namespaces` | `'strip'` (default, drop prefixes) or `'keep'` (preserve `prefix:name`); `'expand'` is refused |
| `max_depth` | Maximum nesting depth for struct expansion (`-1` for unlimited up to parser limit 256) |
| `columns` | Explicit column name-to-type schema (`STRUCT`, `MAP(VARCHAR, VARCHAR)`, or list of `(name, type)` pairs) |
| `ignore_errors` | Substitute `NULL` for type mismatches and stop cleanly on malformed XML |
| `sample_size`, `maximum_sample_files` | Records sampled per file (default: all records up to 16 MB unpacked, `20480` above that, `-1` for all) and maximum files sampled (default: `32`) |
| `compression` | `'auto'` (detect `.gz`/`.zst` from extension), `'none'`, `'gzip'`, or `'zstd'` |
| `streaming`, `maximum_file_size`, `auto_detect` | Accepted for `webbed` compatibility; no effect |
| `filename`, `hive_partitioning`, `hive_types`, `hive_types_autocast`, `union_by_name`, `allow_empty`, [`schema`](parquet.md#given-schemas) | Same semantics as [`read_parquet`](parquet.md#read_parquet-options) |

## Differences from DuckDB `webbed`

- **Whole numbers**: Inferred whole numbers use `BIGINT` rather than `INTEGER`.
- **Lossless text inference**: Values with leading/trailing spaces (`' 5 '`), leading zeros (`'007'`), leading `'+'`, `'-0'`, scientific notation, hex, `'NaN'`, and `'Infinity'` stay `VARCHAR` (whereas `webbed` trims spaces around numbers and parses `'Infinity'` as `TIMESTAMPTZ`).
- **Empty elements and empty attributes**: `empty_elements = 'string'` emits `""` (`VARCHAR`), `empty_elements = 'object'` emits `{}` (`JSON`), and `empty_elements = 'null'` emits `NULL` (including for empty struct elements); empty attributes (`a=""`) remain `""` rather than `NULL` (whereas `webbed` 2.0.1 turns empty elements and empty attributes into `NULL` and empty struct elements into structs with null fields).
- **Mixed-content `#text` and `nullstr`**: `#text` inside a struct is populated only when the element has direct non-whitespace text or scalar text without children (rather than concatenating child text when no direct text is present), and `nullstr` also turns matching `#text` values into `NULL`.
- **Text of records**: Text directly inside a record, alone or beside attributes and child elements, is in column `"#text"`, without the text of those elements (whereas `webbed` leaves it out).
- **Case-only duplicates inside structs**: Top-level columns differing only in case are disambiguated with `_1` (matching `webbed`); nested struct fields differing only in case fail unless `ignore_errors = true` (matching `read_json`, whereas `webbed` merges them into a list).
- **Namespaces**: `namespaces = 'keep'` preserves `prefix:local` element and attribute names (and `record_element` matches them); `namespaces = 'expand'` is refused.
- **`read_xml_objects` type**: Returns `xml` as `VARCHAR` (iceblood has no separate `XML` type).
- **XPath and writing**: Only element names and `//name` are accepted in `record_element`; arbitrary XPath, HTML parsing, and XML writing are not supported.
- **No entity expansion**: Documents containing `<!ENTITY` declarations are always refused.

## Performance notes

- XML files are converted into canonical newline-delimited JSON objects and read through the JSON scan pipeline, bounded by `most_unpacked` and `--memory`.
- Filters on Hive partition columns or `filename` prune excluded files before opening, sniffing, or decompressing them when `columns` is given or with `read_xml_objects`.
