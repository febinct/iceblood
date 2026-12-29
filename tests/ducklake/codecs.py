"""codecs.py BIN: rows that are inlined in a DuckLake catalog in a DuckDB file, compressed with each of DuckDB's codecs in blocks of each
size, with texts longer than a block. Every value has to be what DuckDB reads."""
import csv, io, os, subprocess, sys, tempfile
import duckdb

BIN = os.path.abspath(sys.argv[1])
CODECS = ['auto', 'uncompressed', 'rle', 'bitpacking', 'dictionary', 'fsst', 'dict_fsst', 'zstd', 'alp', 'alprd', 'roaring']
ROWS = """i::INTEGER i, i * 1000003 b, (i % 7)::HUGEINT h, (i // 900)::UTINYINT runs, CASE WHEN i % 9 > 0 THEN i / 7::DOUBLE END d, (i / 4)::FLOAT f, 'row ' || i % 50 few,
    CASE WHEN i % 5 > 0 THEN 'https://example.com/' || md5(i::VARCHAR) END many, repeat('long ' || i, (CASE WHEN i % 1500 = 7 THEN 40000 ELSE i % 90 END)::INTEGER) long,
    i % 3 = 0 y, CASE WHEN i % 400 > 3 THEN i < 2500 END most, (i / 8)::DECIMAL(9, 3) c, (i / 8)::DECIMAL(30, 3) e, DATE '2024-01-01' + i::INTEGER da, TIMESTAMP '2024-01-01' + i * INTERVAL 1 SECOND ts,
    'ab'::BLOB x, md5(i::VARCHAR)::UUID u, NULL::INTEGER nothing"""


def rows(text): return list(csv.reader(io.StringIO(text)))


wrong = 0
with tempfile.TemporaryDirectory(prefix='iceblood-codecs-') as into:
    into = into.replace('\\', '/')
    for k, codec in enumerate(CODECS):
        size = [16384, 262144][k % 2] if codec != 'zstd' else 16384
        at = f'{into}/{codec}.ducklake'
        db = duckdb.connect()
        db.sql(f"INSTALL ducklake; ATTACH '{at}' AS f (BLOCK_SIZE {size}); DETACH f; ATTACH 'ducklake:{at}' AS lake (DATA_PATH '{into}/{codec}', DATA_INLINING_ROW_LIMIT 100000)")
        db.sql(f'CREATE TABLE lake.t AS SELECT {ROWS} FROM range(5000) q(i); DELETE FROM lake.t WHERE i % 700 = 3')
        # Each value as text, so that both sides print the same.
        names = [r[0] for r in db.sql('DESCRIBE lake.t').fetchall()]
        db.sql(f"DETACH lake; ATTACH '{at}' AS f; PRAGMA force_compression = '{codec}'")
        for t, in db.sql("SELECT table_name FROM duckdb_tables() WHERE database_name = 'f' AND table_name LIKE 'ducklake_inlined_data_%'").fetchall():
            db.sql(f'CREATE TABLE f.again AS FROM f."{t}"; DROP TABLE f."{t}"; ALTER TABLE f.again RENAME TO "{t}"')
        db.sql('CHECKPOINT f')
        db.sql(f"DETACH f; ATTACH 'ducklake:{at}' AS lake")
        query = 'SELECT ' + ', '.join(f'md5({n})' if n in ('long', 'many') else 'hex(x) AS x' if n == 'x' else f'CAST({n} AS VARCHAR) AS {n}' for n in names) + ' FROM lake.t ORDER BY i::INTEGER'
        want = [['NULL' if v is None else str(v) for v in r] for r in db.sql(query).fetchall()]
        db.close()
        run = subprocess.run([BIN, f"ATTACH 'ducklake:{at}' AS lake; {query}"], capture_output=True, text=True, encoding='utf-8')
        got = rows(run.stdout)[1:]
        bad = run.stderr.strip()[:200] if run.returncode else next((f'{w} instead of {g}' for g, w in zip(want, got) if g != w), None) or (f'{len(got)} rows instead of {len(want)}' if len(got) != len(want) else None)
        if bad: wrong += 1
        print(f'{codec}, blocks of {size}: {bad or "ok"}'[:400])
print(f'{len(CODECS)} codecs, {wrong} wrong')
sys.exit(wrong > 0)
