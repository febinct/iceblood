# unread_texts.py BIN SEED N: random aggregates over text/blob columns filtered without reading their text,
# grouped by them, measured with length/strlen, or shared via UNION ALL / a second subquery, against DuckDB.
# Covers nulls, empty strings, long strings (>4096 bytes), dict/plain/mixed pages, V1/V2 pages,
# a file without the text column, a CSV file, and an Iceberg table with position and equality deletes.
import csv, io, json, os, random, shutil, struct, subprocess, sys, tempfile
import duckdb
import pyarrow as pa
import pyarrow.parquet as pq
from pyiceberg.catalog.sql import SqlCatalog
from pyiceberg.manifest import (
    DataFile,
    DataFileContent,
    FileFormat,
    ManifestContent,
    ManifestEntry,
    ManifestEntryStatus,
    ManifestWriterV2,
    write_manifest_list,
)
from pyiceberg.typedef import Record

BIN = os.path.abspath(sys.argv[1])
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1
N = int(sys.argv[3]) if len(sys.argv) > 3 else 120
R = random.Random(SEED)

LONG_A = "a" + "x" * 4500
LONG_M = "m" + "y" * 5200
LONG_U = "é" + "z" * 4200
SHORT = ["", "", "", "a", "ab", "abc", "b", "m", "mz", "z", "A", "AB", "é", "a_1", "a%1"]


def make_rows(count, seed_off, mixed=False):
    rng = random.Random(SEED * 97 + seed_off)
    rows = []
    for i in range(count):
        k = None if i % 17 == 0 else (i % 7 - 2)
        r = rng.random()
        if r < 0.14:
            s = None
        elif r < 0.34:
            s = ""
        elif r < 0.42:
            s = rng.choice([LONG_A, LONG_M, LONG_U])
        elif mixed and i >= count // 2:
            # Overflow dictionary with unique strings in the second half.
            s = f"{rng.choice(['a', 'b', 'm', 'z', 'é'])}_{i}_" + ("p" * (i % 60))
        else:
            s = rng.choice(SHORT)
        b = None if s is None else s.encode("utf-8")
        t = rng.choice([None, "", "p", "q", "r"])
        rows.append((i, k, s, b, t))
    return rows


def to_table(rows, with_sb=True):
    if with_sb:
        schema = pa.schema([
            ("id", pa.int64()),
            ("k", pa.int32()),
            ("s", pa.string()),
            ("b", pa.binary()),
            ("t", pa.string()),
        ])
        return pa.table({
            "id": pa.array([r[0] for r in rows], type=pa.int64()),
            "k": pa.array([r[1] for r in rows], type=pa.int32()),
            "s": pa.array([r[2] for r in rows], type=pa.string()),
            "b": pa.array([r[3] for r in rows], type=pa.binary()),
            "t": pa.array([r[4] for r in rows], type=pa.string()),
        }, schema=schema)
    schema = pa.schema([
        ("id", pa.int64()),
        ("k", pa.int32()),
        ("t", pa.string()),
    ])
    return pa.table({
        "id": pa.array([r[0] for r in rows], type=pa.int64()),
        "k": pa.array([r[1] for r in rows], type=pa.int32()),
        "t": pa.array([r[4] for r in rows], type=pa.string()),
    }, schema=schema)


class DeleteManifestWriter(ManifestWriterV2):
    def content(self):
        return ManifestContent.DELETES

    @property
    def _meta(self):
        return {**super()._meta, "content": "deletes"}


def make_iceberg_with_deletes(root, rows):
    ice_dir = os.path.join(root, "ice")
    os.makedirs(ice_dir, exist_ok=True)
    cat = SqlCatalog("x", uri=f"sqlite:///{ice_dir}/cat.db", warehouse=f"file://{ice_dir}")
    cat.create_namespace("m")
    schema = pa.schema([
        ("id", pa.int64()),
        ("k", pa.int32()),
        ("s", pa.string()),
        ("b", pa.binary()),
        ("t", pa.string()),
    ])
    tbl = cat.create_table("m.ice_del", schema, location=f"file://{ice_dir}/ice_del", properties={"format-version": "2"})
    chunk = len(rows) // 3
    for p in range(3):
        part = rows[p * chunk : (p + 1) * chunk if p < 2 else len(rows)]
        tbl.append(to_table(part))
    io_ = tbl.io
    snap = tbl.current_snapshot()
    ms = snap.manifests(io_)
    files = [(e.data_file.file_path, e.sequence_number) for m in ms for e in m.fetch_manifest_entry(io_)]
    by_part = {}
    for f, _ in files:
        first_id = pq.read_table(f.replace("file://", "")).column("id")[0].as_py()
        by_part[first_id // chunk] = f

    gone = set()
    # Position deletes on file 1.
    pos = sorted(R.sample(range(chunk), min(250, chunk // 4)))
    for x in pos:
        gone.add(chunk + x)
    pf = f"{ice_dir}/ice_del/data/pos.parquet"
    ps = pa.schema([
        pa.field("file_path", pa.string(), False, {b"PARQUET:field_id": b"2147483546"}),
        pa.field("pos", pa.int64(), False, {b"PARQUET:field_id": b"2147483545"}),
    ])
    pq.write_table(pa.table({"file_path": [by_part[1]] * len(pos), "pos": pos}, schema=ps), pf)

    # Equality deletes on id (field_id=1).
    eq_ids = sorted(R.sample(range(len(rows)), min(200, len(rows) // 10)) + [9999999])
    gone |= set(eq_ids)
    ef_id = f"{ice_dir}/ice_del/data/eq_id.parquet"
    es_id = pa.schema([pa.field("id", pa.int64(), True, {b"PARQUET:field_id": b"1"})])
    pq.write_table(pa.table({"id": eq_ids}, schema=es_id), ef_id)

    # Equality deletes on s (field_id=3): delete rows where s = 'mz'.
    eq_s = ["mz", "never_present"]
    for r in rows:
        if r[2] in eq_s:
            gone.add(r[0])
    ef_s = f"{ice_dir}/ice_del/data/eq_s.parquet"
    es_s = pa.schema([pa.field("s", pa.string(), True, {b"PARQUET:field_id": b"3"})])
    pq.write_table(pa.table({"s": eq_s}, schema=es_s), ef_s)

    def make_df(content, path, cnt, eq, lo, hi):
        d = DataFile.from_args(
            content=content,
            file_path="file://" + path,
            file_format=FileFormat.PARQUET,
            partition=Record(),
            record_count=cnt,
            file_size_in_bytes=os.path.getsize(path),
            column_sizes={},
            value_counts={k: cnt for k in lo},
            null_value_counts={k: 0 for k in lo},
            nan_value_counts={},
            lower_bounds=lo,
            upper_bounds=hi,
            split_offsets=None,
            equality_ids=eq,
            key_metadata=None,
            sort_order_id=None,
        )
        d.spec_id = 0
        return d

    seq = snap.sequence_number + 1
    del_m = f"{ice_dir}/ice_del/metadata/del-m0.avro"
    with DeleteManifestWriter(tbl.spec(), tbl.schema(), io_.new_output("file://" + del_m), snap.snapshot_id, "deflate") as mw:
        for d in (
            make_df(DataFileContent.POSITION_DELETES, pf, len(pos), None, {2147483546: by_part[1].encode()}, {2147483546: by_part[1].encode()}),
            make_df(DataFileContent.EQUALITY_DELETES, ef_id, len(eq_ids), [1], {1: struct.pack("<q", min(eq_ids))}, {1: struct.pack("<q", max(eq_ids))}),
            make_df(DataFileContent.EQUALITY_DELETES, ef_s, len(eq_s), [3], {3: min(eq_s).encode()}, {3: max(eq_s).encode()}),
        ):
            mw.add_entry(ManifestEntry.from_args(status=ManifestEntryStatus.ADDED, snapshot_id=snap.snapshot_id, sequence_number=None, file_sequence_number=None, data_file=d))
    mf = mw.to_manifest_file()
    lp = f"{ice_dir}/ice_del/metadata/snap-del.avro"
    with write_manifest_list(2, io_.new_output("file://" + lp), snap.snapshot_id, snap.parent_snapshot_id, seq, "deflate") as lw:
        lw.add_manifests([mf] + ms)
    md = json.load(open(cat.load_table("m.ice_del").metadata_location.replace("file://", "")))
    for s in md["snapshots"]:
        if s["snapshot-id"] == md["current-snapshot-id"]:
            s["manifest-list"] = "file://" + lp
            s["sequence-number"] = seq
    md["last-sequence-number"] = seq
    with open(f"{ice_dir}/ice_del/metadata/v1.metadata.json", "w") as fh:
        json.dump(md, fh)
    with open(f"{ice_dir}/ice_del/metadata/version-hint.text", "w") as fh:
        fh.write("1")
    live = [r for r in rows if r[0] not in gone]
    return f"{ice_dir}/ice_del", live


def build_sources(work):
    db = duckdb.connect()
    sources = []

    # 1. Dictionary-encoded V1 pages.
    r_dict = make_rows(4500, 1, mixed=False)
    p_dict = f"{work}/dict_v1.parquet"
    pq.write_table(to_table(r_dict), p_dict, use_dictionary=True, data_page_version="1.0", row_group_size=1500, data_page_size=8192, compression="zstd")
    db.register("tmp_dict", to_table(r_dict))
    db.execute("CREATE TABLE src_dict AS SELECT * FROM tmp_dict")
    sources.append(("dict_v1", f"'{p_dict}'", "src_dict", True))

    # 2. Plain-encoded V1 pages.
    r_plain = make_rows(4000, 2, mixed=False)
    p_plain = f"{work}/plain_v1.parquet"
    pq.write_table(to_table(r_plain), p_plain, use_dictionary=False, data_page_version="1.0", row_group_size=1300, data_page_size=8192, compression="snappy")
    db.register("tmp_plain", to_table(r_plain))
    db.execute("CREATE TABLE src_plain AS SELECT * FROM tmp_plain")
    sources.append(("plain_v1", f"'{p_plain}'", "src_plain", True))

    # 3. Mixed dict + plain pages in DataPage V2.
    r_mixed = make_rows(6000, 3, mixed=True)
    p_mixed = f"{work}/mixed_v2.parquet"
    pq.write_table(
        to_table(r_mixed),
        p_mixed,
        use_dictionary=True,
        dictionary_pagesize_limit=2048,
        data_page_version="2.0",
        row_group_size=3000,
        data_page_size=8192,
        compression="zstd",
    )
    db.register("tmp_mixed", to_table(r_mixed))
    db.execute("CREATE TABLE src_mixed AS SELECT * FROM tmp_mixed")
    sources.append(("mixed_v2", f"'{p_mixed}'", "src_mixed", True))

    # 4. Multi-file Parquet where one file lacks the text/blob columns.
    r_with = make_rows(2000, 4, mixed=False)
    r_without = make_rows(1500, 5, mixed=False)
    r_without = [(r[0] + 10000, r[1], None, None, r[4]) for r in r_without]
    p_with = f"{work}/with_s.parquet"
    p_without = f"{work}/without_s.parquet"
    pq.write_table(to_table(r_with, with_sb=True), p_with, use_dictionary=True, data_page_version="1.0", row_group_size=1000)
    pq.write_table(to_table(r_without, with_sb=False), p_without, use_dictionary=True, data_page_version="1.0", row_group_size=1000)
    db.register("tmp_missing", to_table(r_with + r_without, with_sb=True))
    db.execute("CREATE TABLE src_missing AS SELECT * FROM tmp_missing")
    sources.append(("missing_col", f"read_parquet(['{p_with}', '{p_without}'], union_by_name=true)", "src_missing", True))

    # 5. CSV file (nulls, empty strings, long strings >4096B).
    r_csv = make_rows(2000, 6, mixed=False)
    p_csv = f"{work}/data.csv"
    with open(p_csv, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["id", "k", "s", "t"])
        for row in r_csv:
            # Represent NULL as \N so empty string "" stays distinct from NULL in both engines.
            w.writerow([
                row[0],
                "\\N" if row[1] is None else row[1],
                "\\N" if row[2] is None else row[2],
                "\\N" if row[4] is None else row[4],
            ])
    csv_expr = f"read_csv('{p_csv}', header=true, nullstr='\\N', columns={{'id':'BIGINT','k':'INTEGER','s':'VARCHAR','t':'VARCHAR'}})"
    db.execute(f"CREATE TABLE src_csv AS SELECT * FROM {csv_expr}")
    sources.append(("csv", csv_expr, "src_csv", False))

    # 6. Iceberg V2 table with position deletes + equality deletes (on id and on s).
    r_ice = make_rows(4500, 7, mixed=True)
    ice_path, live_ice = make_iceberg_with_deletes(work, r_ice)
    db.register("tmp_ice", to_table(live_ice))
    db.execute("CREATE TABLE src_ice AS SELECT * FROM tmp_ice")
    sources.append(("ice_del", f"'{ice_path}'", "src_ice", True))

    return db, sources


def pred_atom(has_blob):
    atoms = [
        "s <> ''",
        "'' <> s",
        "s = ''",
        "'' = s",
        "s = 'a'",
        "'a' = s",
        "s = 'ab'",
        f"s = '{LONG_A}'",
        "s IN ('a', 'ab', 'm')",
        "s IN ('', 'a', 'z')",
        "s IN ('a', NULL)",
        "s IN ('a', 'ab', 'abc', 'b', 'm', 'mz', 'z', 'A', 'AB', 'é')",
        "s LIKE 'a%'",
        "s LIKE 'm%'",
        "s LIKE 'é%'",
        "s LIKE 'a%x'",
        "s LIKE 'a_'",
        "s ILIKE 'a%'",
        "s NOT LIKE 'a%'",
        "starts_with(s, 'a')",
        "s >= 'a' AND s < 'm'",
        "s BETWEEN 'a' AND 'm'",
        "s > ''",
        "s >= '' AND s < 'm'",
        "s IS NOT NULL",
        "s IS NULL",
        "(s IS NULL OR s <> '')",
        "(s IS NULL OR s = 'a')",
        "(s <> '' OR k < 1)",
        "(s = 'a' OR k = 2)",
        "(s LIKE 'a%' OR k % 2 = 0)",
        "(s <> '' OR t <> '')",
        "(s = 'a' OR t LIKE 'p%')",
        "(s LIKE 'a%' OR t = 'q')",
        "lower(s) LIKE 'a%'",
        "upper(s) LIKE 'A%'",
        "trim(s) LIKE 'a%'",
        "lower(s) <> ''",
        "substr(s, 1, 2) = 'ab'",
        "s LIKE 'a%' AND length(s) > 1",
        "s <> '' AND strpos(s, 'a') > 0",
        "s >= 'a' AND s < 'm' AND s LIKE '%b%'",
        "s IN ('a', 'ab', 'm') AND upper(s) <> 'M'",
        "NOT (s = '')",
        "NOT (s <> '')",
        "NOT (s = 'a')",
        "NOT (s IN ('a', 'b'))",
        "NOT (s IN ('a', NULL))",
        "NOT (s >= 'a' AND s < 'm')",
        "s = 'a' COLLATE NOCASE",
        "s <> '' COLLATE NOCASE",
        "s <> '' AND k > 0",
        "s LIKE 'a%' AND k >= 0",
        "s <> '' AND 100 / NULLIF(k, 0) > 10",
    ]
    if has_blob:
        atoms += [
            "b <> ''::BLOB",
            "b = ''::BLOB",
            "b = 'a'::BLOB",
            "b >= 'a'::BLOB AND b < 'm'::BLOB",
            "b IS NOT NULL",
            "b IS NULL",
            "b IN ('a'::BLOB, 'ab'::BLOB, 'm'::BLOB)",
            "(b <> ''::BLOB OR k = 1)",
        ]
    return R.choice(atoms)


def make_pred(has_blob):
    p = pred_atom(has_blob)
    if R.random() < 0.35:
        p = f"({p}) AND ({pred_atom(has_blob)})"
    return p


def make_query(src, has_blob):
    kind = R.choices(
        ["unread", "output", "grouped", "having", "agg_filter", "measured", "union", "subquery", "spill"],
        weights=[30, 12, 12, 10, 12, 10, 10, 8, 8],
    )[0]
    p1 = make_pred(has_blob)
    if kind == "unread":
        aggs = R.choice([
            "COUNT(*) c, COUNT(s) ns, SUM(k) sk",
            "COUNT(*) c, MIN(id) lo, MAX(id) hi",
            "COUNT(s) ns, SUM(id) sid",
        ])
        if R.random() < 0.7:
            return f"SELECT k, {aggs} FROM {src} WHERE {p1} GROUP BY k ORDER BY k NULLS LAST"
        return f"SELECT {aggs} FROM {src} WHERE {p1}"
    if kind == "output":
        if R.random() < 0.5:
            return f"SELECT id, s, t FROM {src} WHERE {p1} ORDER BY id LIMIT 40"
        return f"SELECT k, COUNT(*) c, MIN(s) lo, MAX(s) hi FROM {src} WHERE {p1} GROUP BY k ORDER BY k NULLS LAST"
    if kind == "grouped":
        if R.random() < 0.5:
            return f"SELECT s, COUNT(*) c, SUM(k) sk FROM {src} WHERE {p1} GROUP BY s ORDER BY s NULLS LAST LIMIT 40"
        return f"SELECT k, s, COUNT(*) c FROM {src} WHERE {p1} GROUP BY k, s ORDER BY k NULLS LAST, s NULLS LAST LIMIT 40"
    if kind == "having":
        return R.choice([
            f"SELECT s, COUNT(*) c FROM {src} WHERE {p1} GROUP BY s HAVING s <> '' AND COUNT(*) >= 1 ORDER BY s NULLS LAST LIMIT 40",
            f"SELECT k, COUNT(*) c, MIN(s) ms FROM {src} WHERE {p1} GROUP BY k HAVING MIN(s) <> '' OR MAX(s) LIKE 'a%' ORDER BY k NULLS LAST",
            f"SELECT k, COUNT(s) ns, COUNT(*) c FROM {src} WHERE {p1} GROUP BY k HAVING COUNT(s) > 0 ORDER BY k NULLS LAST",
        ])
    if kind == "agg_filter":
        where = f" WHERE {p1}" if R.random() < 0.65 else ""
        return R.choice([
            f"SELECT k, COUNT(*) c, COUNT(*) FILTER (WHERE s <> '') cf, SUM(id) FILTER (WHERE s LIKE 'a%') sf FROM {src}{where} GROUP BY k ORDER BY k NULLS LAST",
            f"SELECT k, COUNT(s) FILTER (WHERE s = 'a' OR s IS NULL) nf, COUNT(*) FILTER (WHERE s = '') ef FROM {src}{where} GROUP BY k ORDER BY k NULLS LAST",
        ])
    if kind == "spill":
        # Many groups so --memory 1 forces group spilling.
        return R.choice([
            f"SELECT id, COUNT(*) c, SUM(k) sk FROM {src} WHERE {p1} GROUP BY id ORDER BY id LIMIT 40",
            f"SELECT s, COUNT(*) c, MIN(id) lo FROM {src} WHERE {p1} GROUP BY s ORDER BY s NULLS LAST LIMIT 40",
        ])
    if kind == "measured":
        fn = R.choice(["length(s)", "strlen(s)"])
        return f"SELECT k, COUNT(*) c, COUNT(s) ns, SUM({fn}) sl, MIN({fn}) ml, MAX({fn}) xl FROM {src} WHERE {p1} GROUP BY k ORDER BY k NULLS LAST"
    p2 = make_pred(has_blob)
    if kind == "union":
        b2 = R.choice([
            f"SELECT 1 tag, k, COUNT(*) c, SUM(id) v, COALESCE(MIN(s), '') m FROM {src} WHERE {p2} GROUP BY k",
            f"SELECT 1 tag, k, COUNT(*) c, SUM(length(s)) v, '' m FROM {src} WHERE {p2} GROUP BY k",
            f"SELECT 1 tag, k, COUNT(*) c, COUNT(s) v, '' m FROM {src} WHERE {p2} GROUP BY k",
        ])
        b1 = f"SELECT 0 tag, k, COUNT(*) c, SUM(id) v, '' m FROM {src} WHERE {p1} GROUP BY k"
        return f"SELECT * FROM ({b1} UNION ALL {b2}) u ORDER BY tag, k NULLS LAST"
    # Second subquery over the same table.
    rhs = R.choice([
        f"SELECT k, COUNT(*) c2, COALESCE(MAX(s), '') m FROM {src} WHERE {p2} GROUP BY k",
        f"SELECT k, COUNT(*) c2, COALESCE(SUM(length(s))::VARCHAR, '') m FROM {src} WHERE {p2} GROUP BY k",
        f"SELECT k, COUNT(s) c2, '' m FROM {src} WHERE {p2} GROUP BY k",
    ])
    return (
        f"SELECT a.k, a.c1, b.c2, b.m FROM "
        f"(SELECT k, COUNT(*) c1 FROM {src} WHERE {p1} GROUP BY k) a "
        f"LEFT JOIN ({rhs}) b ON a.k = b.k "
        f"ORDER BY a.k NULLS LAST"
    )


def norm(rows):
    return [tuple("NULL" if v is None else str(v) for v in r) for r in rows]


def main():
    work = tempfile.mkdtemp(prefix="iceblood-unread-")
    try:
        db, sources = build_sources(work)
        ok = bad = 0
        for idx in range(N):
            name, ice_src, duck_src, has_blob = sources[idx % len(sources)] if idx < len(sources) else R.choice(sources)
            q_tpl = make_query("{SRC}", has_blob)
            q_ice = q_tpl.replace("{SRC}", ice_src)
            q_duck = q_tpl.replace("{SRC}", duck_src)
            want = norm(db.execute(q_duck).fetchall())
            mem = R.choice([[], [], ["--memory", "1"]])
            opts = [
                "--no-init",
                "--mode", "csv",
                "--workers", str(R.choice([1, 4])),
                "--cache-memory", str(R.choice([0, 200])),
                *mem,
            ]
            p = subprocess.run([BIN, *opts, q_ice], capture_output=True, text=True, timeout=60)
            if p.returncode != 0:
                bad += 1
                print(f"BAD ({name}) rc={p.returncode}: {q_ice}\n  err: {p.stderr[-400:]}", flush=True)
                continue
            got = [tuple(r) for r in list(csv.reader(io.StringIO(p.stdout)))[1:]]
            if got != want:
                bad += 1
                print(f"BAD ({name}) mismatch: {q_ice}\n  got:  {got[:5]}\n  want: {want[:5]}", flush=True)
            else:
                ok += 1
        print(f"seed {SEED}: {ok} ok, {bad} bad")
        return 1 if bad else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
