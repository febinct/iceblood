#!/usr/bin/env python3
"""Iceberg tables whose data files store a column as another type than the table says.

    python3 tests/conformance/stored_types.py ./iceblood        (needs duckdb with its iceberg extension, fastavro and pyarrow)

Every stored type under every table type, as a column and as a field of a struct, found by field id: iceblood has DuckDB's value or an error, never another value.
The same value has to come from the column, from `s.x` and from the whole struct. Then groups, lists and numbers out of range, by field id and by name mapping, are errors.
Errors where DuckDB casts are counted apart."""
import csv, datetime as dt, decimal, io, json, os, shutil, subprocess, sys, tempfile, uuid
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import duckdb, fastavro, pyarrow as pa, pyarrow.parquet as pq

BINARY = os.path.abspath(sys.argv[1]); W = tempfile.mkdtemp(); total = Counter(); wrong = []
con = duckdb.connect(); con.execute("install iceberg; load iceberg; set TimeZone = 'UTC'")

def record(name, fields): return {'type': 'record', 'name': name, 'fields': [{'name': n, 'type': t, 'field-id': i} for n, t, i in fields]}
FILE = record('r2', [('content', 'int', 134), ('file_path', 'string', 100), ('file_format', 'string', 101), ('partition', record('r102', []), 102), ('record_count', 'long', 103), ('file_size_in_bytes', 'long', 104)])
ENTRY = record('manifest_entry', [('status', 'int', 0), ('snapshot_id', ['null', 'long'], 1), ('sequence_number', ['null', 'long'], 3), ('file_sequence_number', ['null', 'long'], 4), ('data_file', FILE, 2)])
LIST = record('manifest_file', [('manifest_path', 'string', 500), ('manifest_length', 'long', 501), ('partition_spec_id', 'int', 502), ('content', 'int', 517), ('sequence_number', 'long', 515), ('min_sequence_number', 'long', 516),
    ('added_snapshot_id', 'long', 503), ('added_files_count', 'int', 504), ('existing_files_count', 'int', 505), ('deleted_files_count', 'int', 506), ('added_rows_count', 'long', 512), ('existing_rows_count', 'long', 513), ('deleted_rows_count', 'long', 514)])

def table(fields, arrow, mapping=None):
    """A table of one file with the row of `arrow`, without statistics in its manifest. Gives the path of its metadata."""
    at = tempfile.mkdtemp(dir=W); os.mkdir(f'{at}/metadata'); file, manifest, listed = f'{at}/f.parquet', f'{at}/metadata/m.avro', f'{at}/metadata/snap.avro'
    pq.write_table(arrow, file, store_schema=False)
    schema = {'type': 'struct', 'schema-id': 0, 'fields': fields}
    with open(manifest, 'wb') as f:
        fastavro.writer(f, ENTRY, [{'status': 1, 'snapshot_id': 1, 'sequence_number': 1, 'file_sequence_number': 1, 'data_file': {'content': 0, 'file_path': file, 'file_format': 'PARQUET', 'partition': {}, 'record_count': 1, 'file_size_in_bytes': os.path.getsize(file)}}],
            metadata={'schema': json.dumps(schema), 'schema-id': '0', 'partition-spec': '[]', 'partition-spec-id': '0', 'format-version': '2', 'content': 'data'})
    with open(listed, 'wb') as f:
        fastavro.writer(f, LIST, [{'manifest_path': manifest, 'manifest_length': os.path.getsize(manifest), 'partition_spec_id': 0, 'content': 0, 'sequence_number': 1, 'min_sequence_number': 1, 'added_snapshot_id': 1, 'added_files_count': 1,
            'existing_files_count': 0, 'deleted_files_count': 0, 'added_rows_count': 1, 'existing_rows_count': 0, 'deleted_rows_count': 0}], metadata={'format-version': '2', 'snapshot-id': '1', 'sequence-number': '1'})
    meta = {'format-version': 2, 'table-uuid': str(uuid.uuid4()), 'location': at, 'last-sequence-number': 1, 'last-updated-ms': 1700000000000, 'last-column-id': 9, 'current-schema-id': 0, 'schemas': [schema],
        'default-spec-id': 0, 'partition-specs': [{'spec-id': 0, 'fields': []}], 'last-partition-id': 999, 'default-sort-order-id': 0, 'sort-orders': [{'order-id': 0, 'fields': []}],
        'properties': {'schema.name-mapping.default': json.dumps(mapping)} if mapping else {}, 'current-snapshot-id': 1, 'refs': {'main': {'snapshot-id': 1, 'type': 'branch'}},
        'snapshots': [{'snapshot-id': 1, 'sequence-number': 1, 'timestamp-ms': 1700000000000, 'manifest-list': listed, 'summary': {'operation': 'append'}, 'schema-id': 0}]}
    with open(f'{at}/metadata/v1.metadata.json', 'w') as f: json.dump(meta, f)
    return f'{at}/metadata/v1.metadata.json'

def ours(sql):
    p = subprocess.run([BINARY, '--no-init', sql], capture_output=True, text=True, errors='replace')
    if p.returncode not in (0, 1): return f'CRASH {p.returncode}'
    return 'error' if p.returncode else list(csv.reader(io.StringIO(p.stdout)))[1][0]

def theirs(sql):
    try: return con.execute(sql).fetchone()[0]
    except duckdb.Error: return 'error'

def field(name, typ, id): return pa.field(name, typ).with_metadata({'PARQUET:field_id': str(id)})
def column(typ, id=1, name='c'): return {'id': id, 'name': name, 'type': typ, 'required': False}
def money(digits, scale=2): return pa.array([decimal.Decimal('12.34' if scale else '12')], pa.decimal128(digits, scale))

NOW, HALF = dt.datetime(2024, 1, 1), b'0123456789abcdef'
STORED = {
    'bool': pa.array([True]), 'int8': pa.array([7], pa.int8()), 'int32': pa.array([7], pa.int32()), 'int64': pa.array([7]), 'uint32': pa.array([7], pa.uint32()), 'uint64': pa.array([7], pa.uint64()),
    'half': pa.array([1.5], pa.float16()), 'float': pa.array([1.5], pa.float32()), 'double': pa.array([1.5]), 'date': pa.array([NOW.date()]), 'time': pa.array([dt.time(1)], pa.time64('us')), 'time_ms': pa.array([dt.time(1)], pa.time32('ms')),
    'timestamp': pa.array([NOW], pa.timestamp('us')), 'timestamp_ms': pa.array([NOW], pa.timestamp('ms')), 'timestamp_ns': pa.array([NOW], pa.timestamp('ns')), 'timestamptz': pa.array([NOW], pa.timestamp('us', tz='UTC')),
    'decimal(9,2)': money(9), 'decimal(18,2)': money(18), 'decimal(18,0)': money(18, 0), 'decimal(38,2)': money(38), 'string': pa.array(['ab']), 'binary': pa.array([b'ab']),
    'fixed(16)': pa.array([HALF], pa.binary(16)), 'uuid': pa.ExtensionArray.from_storage(pa.uuid(), pa.array([HALF], pa.binary(16))),
}
TYPES = ['boolean', 'int', 'long', 'float', 'double', 'date', 'time', 'timestamp', 'timestamptz', 'timestamp_ns', 'decimal(9, 2)', 'decimal(18, 2)', 'decimal(18, 0)', 'decimal(38, 2)', 'string', 'binary', 'uuid', 'fixed[16]']

def pair(job):
    stored, typ = job; a = STORED[stored]
    top = table([column(typ)], pa.Table.from_arrays([a], schema=pa.schema([field('k', a.type, 1)])))
    held = pa.StructArray.from_arrays([a], fields=[field('p', a.type, 2)])
    s = table([column({'type': 'struct', 'fields': [column(typ, 2, 'x')]}, 1, 's')], pa.Table.from_arrays([held], schema=pa.schema([field('k', held.type, 1)])))
    return stored, typ, top, ours(f"select c::varchar from iceberg_scan('{top}')"), ours(f"select s.x::varchar from iceberg_scan('{s}')"), ours(f"select s.x::varchar from (select s from iceberg_scan('{s}') offset 0)")

with ThreadPoolExecutor(os.cpu_count()) as pool: done = list(pool.map(pair, [(s, t) for s in STORED for t in TYPES]))
for stored, typ, at, *got in done:
    want = theirs(f"select c::varchar from iceberg_scan('{at}')")
    # A value of a wrong length for fixed[n] is given as it is stored.
    if len(set(got)) > 1: wrong.append(f'{stored} as {typ}: {got} from the column, s.x and s')
    elif got[0] == want: total['same'] += 1
    elif got[0] == 'error': total['error where DuckDB casts'] += 1
    elif (stored, typ) == ('binary', 'fixed[16]'): total['fixed of another length'] += 1
    else: wrong.append(f'{stored} as {typ}: {got[0]!r}, DuckDB has {want!r}')

L = pa.array([5]); inner = pa.StructArray.from_arrays([L], names=['z'])
for title, typ, a in [('list', 'long', pa.array([[1, 2]])), ('struct', 'long', inner), ('5000000000', 'int', pa.array([5_000_000_000])), ('1234567890123.45', 'decimal(10, 2)', pa.array([decimal.Decimal('1234567890123.45')], pa.decimal128(18, 2)))]:
    for by, schema, mapping in [('id', pa.schema([field('k', a.type, 1)]), None), ('name', pa.schema([('k', a.type)]), [{'field-id': 1, 'names': ['k']}])]:
        got = ours(f"select c::varchar from iceberg_scan('{table([column(typ)], pa.Table.from_arrays([a], schema=schema), mapping)}')")
        if got == 'error': total['refused'] += 1
        else: wrong.append(f'{title} as {typ}, by {by}: {got!r} instead of an error')
twice = table([column('long')], pa.Table.from_arrays([L, L], schema=pa.schema([field('k', L.type, 1), field('z', L.type, 1)])))
if ours(f"select c from iceberg_scan('{twice}')") == 'error': total['refused'] += 1
else: wrong.append('two columns with one field id: a value instead of an error')

shutil.rmtree(W); print(*wrong, sep='\n'); print(dict(total), len(wrong), 'wrong'); sys.exit(bool(wrong))
