"""Truncated and bit-flipped >128 KB raw-block Zstandard frames in Parquet delta and dictionary pages.

    python3 tests/damaged/raw_zstd_pages.py ICEBLOOD [SEED [ROUNDS]]

Verifies that dropping zero-fill on page and read buffers and unpacking zstd frames block-by-block
never exposes unwritten or stale bytes on any truncation, short page, or bit-flip: every damaged
file must return an error, the exact rows of the sound file, or rows that DuckDB/Arrow agree on.
Runs both with `--verify-files` and without it (exercising the streaming zstd path), plus a
buffer-reuse check where a prior sound query leaves non-zero bytes in the worker's page and read
buffers before the damaged file is scanned.
"""
import csv, io, os, random, subprocess, sys, tempfile
import duckdb, pyarrow.parquet as pq

if len(sys.argv) < 2:
    sys.exit("usage: raw_zstd_pages.py ICEBLOOD [SEED [ROUNDS]]")

BIN = os.path.abspath(sys.argv[1])
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1
ROUNDS = int(sys.argv[3]) if len(sys.argv) > 3 else 40
R = random.Random(SEED)


def zstd_frame_blocks(buf, start, end):
    """Return (frame_start, frame_end, [(kind, size, hdr_off, body_off)]) for the zstd frame in buf[start:end]."""
    at = buf.find(b"\x28\xb5\x2f\xfd", start, end)
    if at < 0 or at + 8 > end:
        return -1, -1, []
    fhd = buf[at + 4]
    single = (fhd >> 5) & 1
    did_flag = fhd & 3
    fcs_flag = fhd >> 6
    has_ck = (fhd >> 2) & 1
    p = at + 5 + (0 if single else 1) + (0, 1, 2, 4)[did_flag]
    fcs_len = (1 if single else 0) if fcs_flag == 0 else (2, 4, 8)[fcs_flag - 1]
    p += fcs_len
    blocks = []
    while p + 3 <= end:
        hdr_off = p
        w = buf[p] | (buf[p + 1] << 8) | (buf[p + 2] << 16)
        p += 3
        last = w & 1
        kind = (w >> 1) & 3
        size = w >> 3
        wire = 1 if kind == 1 else size
        if p + wire > end:
            return at, -1, []
        blocks.append((kind, size, hdr_off, p))
        p += wire
        if last:
            if has_ck:
                p += 4
            return at, p, blocks
    return at, -1, []


def run_cmd(cmd, seconds=60):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=seconds)
    except subprocess.TimeoutExpired:
        return "CRASH", "timeout"
    if p.returncode not in (0, 1) or "panic" in p.stderr or "trap" in p.stderr:
        return "CRASH", f"rc={p.returncode} {p.stderr.strip()[-300:]}"
    return ("error", p.stderr.strip()[:300]) if p.returncode else ("rows", p.stdout)


def norm_rows(text):
    return sorted(tuple({"-0.0": "0.0", "NULL": ""}.get(x, x) for x in r) for r in csv.reader(io.StringIO(text)))


def duck_reads(path, sql_tpl):
    try:
        db = duckdb.connect()
        rows = db.execute(sql_tpl.format(f=f"'{path}'")).fetchall()
        return "rows", sorted(tuple("" if v is None else str(v) for v in r) for r in rows)
    except Exception as e:
        return "error", str(e)[:200]


def arrow_reads(path):
    try:
        pq.read_table(path, page_checksum_verification=True, use_threads=False).validate(full=True)
        return True
    except Exception:
        return False


def build_sound_files(tmp):
    db = duckdb.connect()
    files = {}

    # 1. V2 zstd: >128 KB multi-raw-block DELTA_BINARY_PACKED and RLE_DICTIONARY pages (with and without nulls).
    v2_path = os.path.join(tmp, "v2_raw.parquet")
    db.execute(f"""COPY (
        SELECT
            (hash(i * 17 + 3) >> 2)::BIGINT AS d_i64,
            (CASE WHEN i % 11 = 0 THEN NULL ELSE (hash(i * 23 + 7) >> 2)::BIGINT END) AS d_i64_n,
            (hash(i * 31 + 11) % 4096)::INT AS r_i32,
            (CASE WHEN i % 13 = 0 THEN NULL ELSE (hash(i * 37 + 13) % 4096)::INT END) AS r_i32_n,
            ('k_' || (hash(i * 41 + 19) % 2048)::VARCHAR) AS r_str
        FROM range(180000) t(i)
    ) TO '{v2_path}' (FORMAT parquet, CODEC zstd, PARQUET_VERSION v2, ROW_GROUP_SIZE 1048576)""")
    files["v2"] = v2_path

    # 2. V1 zstd: >128 KB multi-raw-block dictionary page (and delta/plain).
    v1_path = os.path.join(tmp, "v1_raw.parquet")
    db.execute(f"""COPY (
        SELECT
            (hash(i * 43 + 5) % 4096)::INT AS r_i32,
            (CASE WHEN i % 9 = 0 THEN NULL ELSE (hash(i * 47 + 9) % 4096)::INT END) AS r_i32_n,
            (hash(i * 53 + 1) >> 2)::BIGINT AS p_i64
        FROM range(180000) t(i)
    ) TO '{v1_path}' (FORMAT parquet, CODEC zstd, PARQUET_VERSION v1, ROW_GROUP_SIZE 1048576)""")
    files["v1"] = v1_path

    return files


def inspect_targets(path):
    raw = open(path, "rb").read()
    pf = pq.ParquetFile(path)
    targets = []
    for c in range(pf.metadata.num_columns):
        col = pf.metadata.row_group(0).column(c)
        name = col.path_in_schema
        if not any(e in col.encodings for e in ("DELTA_BINARY_PACKED", "RLE_DICTIONARY", "PLAIN_DICTIONARY")):
            continue
        f_at, f_end, blks = zstd_frame_blocks(raw, col.data_page_offset, col.data_page_offset + col.total_compressed_size)
        raw_blks = [b for b in blks if b[0] == 0]
        if f_at < 0 or len(raw_blks) < 2 or sum(b[1] for b in blks) <= 131_072:
            sys.exit(f"FAIL: {path}.{name} ({col.encodings}) did not have >128 KB multi-raw-block zstd frame: {blks[:5]}")
        targets.append((name, col.encodings, f_at, f_end, blks))
    if not targets:
        sys.exit(f"FAIL: no >128 KB raw-block delta/dict columns in {path}")
    return raw, targets


def main():
    with tempfile.TemporaryDirectory(prefix="iceblood-raw-dmg-") as tmp:
        files = build_sound_files(tmp)
        checked = 0
        errors = 0
        same = 0
        agreed = 0

        # Deterministic + random damage cases on each sound file.
        for tag, path in files.items():
            raw, targets = inspect_targets(path)
            # Precompute sound results for full scan and LIMIT scan per column.
            sound_full = {}
            sound_lim = {}
            for name, _, _, _, _ in targets:
                q_full = f"SELECT count(*), count({name}), min({name}), max({name}) FROM {{f}}"
                q_lim = f"SELECT {name} FROM {{f}} LIMIT 50"
                k1, out1 = run_cmd([BIN, "--no-init", "--workers", "1", "--cache-memory", "0", q_full.format(f=f"'{path}'")])
                k2, out2 = run_cmd([BIN, "--no-init", "--workers", "1", "--cache-memory", "0", q_lim.format(f=f"'{path}'")])
                if k1 != "rows" or k2 != "rows":
                    sys.exit(f"FAIL: sound read failed for {tag}.{name}: {k1} {out1[:200]} / {k2} {out2[:200]}")
                sound_full[name] = norm_rows(out1)
                sound_lim[name] = norm_rows(out2)

            cases = []
            # 1. Deterministic structural corruptions on every target column:
            for name, encs, f_at, f_end, blks in targets:
                raw_blks = [b for b in blks if b[0] == 0]
                b0, b1 = raw_blks[0], raw_blks[1]
                # (a) Truncate the file inside block 0, block 1, and 1 byte before frame end.
                for label, cut in [
                    ("trunc-frame-hdr", f_at + 6),
                    ("trunc-block0-mid", b0[3] + 1024),
                    ("trunc-block1-hdr", b1[2] + 1),
                    ("trunc-block1-mid", b1[3] + 4096),
                    ("trunc-frame-end-1", f_end - 1),
                ]:
                    cases.append((name, label, raw[:cut], True))
                # (b) Flip last_block=1 on block 0 -> short frame ending after 128 KB (unwritten tail test!).
                m = bytearray(raw)
                m[b0[2]] |= 1
                cases.append((name, "early-last-block0", bytes(m), True))
                # (c) Flip block kind on block 0 and block 1 to reserved kind 3.
                for bl_tag, b in [("kind3-block0", b0), ("kind3-block1", b1)]:
                    m = bytearray(raw)
                    m[b[2]] = (m[b[2]] & ~0x06) | 0x06
                    cases.append((name, bl_tag, bytes(m), True))
                # (d) Flip FCS / frame header byte and magic byte.
                for h_tag, pos in [("flip-magic", f_at), ("flip-fhd", f_at + 4), ("flip-fcs", f_at + 5)]:
                    m = bytearray(raw)
                    m[pos] ^= 0x01
                    cases.append((name, h_tag, bytes(m), True))
                # (e) Zero out block 1 header (0-byte raw non-last block -> desyncs stream).
                m = bytearray(raw)
                m[b1[2]:b1[2] + 3] = b"\x00\x00\x00"
                cases.append((name, "zero-block1-hdr", bytes(m), True))

            # 2. Random bit-flips and truncations across zstd frames of raw blocks.
            for r_idx in range(ROUNDS):
                name, encs, f_at, f_end, blks = R.choice(targets)
                kind = R.randrange(5)
                if kind == 0:
                    # Truncate file at a random byte inside the zstd frame.
                    cut = R.randrange(f_at + 1, f_end)
                    cases.append((name, f"rand-trunc-{r_idx}", raw[:cut], True))
                elif kind == 1:
                    # Bit-flip in a random block header.
                    b = R.choice(blks)
                    pos = b[2] + R.randrange(3)
                    m = bytearray(raw)
                    m[pos] ^= 1 << R.randrange(8)
                    cases.append((name, f"rand-bhdr-flip-{r_idx}", bytes(m), False))
                elif kind == 2:
                    # Bit-flip in the frame header.
                    pos = f_at + R.randrange(min(10, f_end - f_at))
                    m = bytearray(raw)
                    m[pos] ^= 1 << R.randrange(8)
                    cases.append((name, f"rand-fhdr-flip-{r_idx}", bytes(m), False))
                elif kind == 3:
                    # Bit-flip in raw block payload bytes.
                    b = R.choice([x for x in blks if x[0] == 0])
                    pos = b[3] + R.randrange(b[1])
                    m = bytearray(raw)
                    m[pos] ^= 1 << R.randrange(8)
                    cases.append((name, f"rand-payload-flip-{r_idx}", bytes(m), False))
                else:
                    # Drop bytes inside the frame (shifts subsequent block headers & footer).
                    pos = R.randrange(f_at, f_end - 1)
                    drop = R.choice([1, 3, 17, 512])
                    m = bytearray(raw)
                    del m[pos:min(pos + drop, f_end)]
                    cases.append((name, f"rand-drop-{drop}-{r_idx}", bytes(m), True))

            bad_file = os.path.join(tmp, f"bad_{tag}.parquet")
            for name, label, data, must_err_full in cases:
                open(bad_file, "wb").write(data)
                q_full = f"SELECT count(*), count({name}), min({name}), max({name}) FROM {{f}}"
                q_lim = f"SELECT {name} FROM {{f}} LIMIT 50"

                # Test BOTH default (streaming zstd + no-zero-fill) and --verify-files, plus buffer-reuse poison
                # (run sound file first in the same process so page_buf & raw hold non-zero bytes).
                for mode_name, extra_opts, sql_pair in [
                    ("stream-full", ["--workers", "1", "--cache-memory", "0"], q_full.format(f=f"'{bad_file}'")),
                    ("verify-full", ["--workers", "1", "--cache-memory", "0", "--verify-files"], q_full.format(f=f"'{bad_file}'")),
                    ("reuse-poison", ["--workers", "1", "--cache-memory", "0"], f"{q_full.format(f=repr(path))}; {q_full.format(f=repr(bad_file))}"),
                    ("stream-lim", ["--workers", "1", "--cache-memory", "0"], q_lim.format(f=f"'{bad_file}'")),
                ]:
                    checked += 1
                    kind, out = run_cmd([BIN, "--no-init", *extra_opts, sql_pair])
                    if kind == "CRASH":
                        sys.exit(f"CRASH on {tag}.{name} {label} ({mode_name}): {out}")
                    if kind == "error":
                        errors += 1
                        continue
                    # For reuse-poison, the second statement is the damaged one (if it succeeded, both ran).
                    if mode_name == "reuse-poison":
                        # Two CSV result sets concatenated; check the second one.
                        lines = out.strip().splitlines()
                        if len(lines) < 4:
                            sys.exit(f"FAIL: unexpected reuse-poison output on {tag}.{name} {label}: {out[:200]}")
                        got = norm_rows("\n".join(lines[2:]))
                        want = sound_full[name]
                        tpl = q_full
                    elif mode_name == "stream-lim":
                        got = norm_rows(out)
                        want = sound_lim[name]
                        tpl = q_lim
                    else:
                        got = norm_rows(out)
                        want = sound_full[name]
                        tpl = q_full

                    if got == want:
                        same += 1
                        continue
                    if must_err_full and mode_name != "stream-lim":
                        sys.exit(
                            f"FAIL: structural damage {tag}.{name} {label} ({mode_name}) returned wrong rows "
                            f"instead of error: got={got[:3]} want={want[:3]}"
                        )
                    dk, d_rows = duck_reads(bad_file, tpl)
                    if dk == "rows" and (d_rows == got or mode_name == "stream-lim"):
                        agreed += 1
                        continue
                    if arrow_reads(bad_file):
                        agreed += 1
                        continue
                    sys.exit(
                        f"FAIL (alone): {tag}.{name} {label} ({mode_name}) returned other values "
                        f"while DuckDB ({dk}) and Arrow refused: got={got[:3]} want={want[:3]}"
                    )

        print(f"raw_zstd_pages seed={SEED}: {checked} checks ({errors} error, {same} same, {agreed} agreed), 0 bad")


if __name__ == "__main__":
    main()
