"""Use an unchanged local compression_fs package in an offline worker."""

import bz2
import gzip
import lzma
from pathlib import Path
import sys
import tempfile
import zlib

from check import cli


def checks(binary, bridge, package, tmp):
    run = cli(binary, f"{bridge}={package}")
    # Independent decoders for the formats supported by Python, frame signatures
    # for the others. Each file crosses both the COPY and automatic scan paths.
    for scheme, suffix, decoder, magic in [
        ("xz", "xz", lzma.decompress, b"\xfd7zXZ"),
        ("bzip2", "bz2", bz2.decompress, b"BZh"),
        ("deflate", "deflate", zlib.decompress, b""),
        ("lzma", "lzma", lzma.decompress, b""),
        ("brotli", "br", None, b""),
        ("lz4", "lz4", None, b"\x04\x22\x4d\x18"),
        ("lzo", "lzo", None, b"\x89LZO"),
        ("snappy", "snappy", None, b"\xff\x06\0\0sNaPpY"),
    ]:
        path = tmp / f"out.csv.{suffix}"
        p = run(f"copy (select 42 as v) to '{path}' (format csv, header true, compression {scheme})", [(1,)])
        assert "DuckDB partial:" not in p.stderr, p.stderr
        packed = path.read_bytes()
        assert packed and packed != b"v\n42\n" and packed.startswith(magic), scheme
        if decoder:
            assert decoder(packed) == b"v\n42\n", scheme
        run(f"select v from read_csv('{path}', header=true)", [(42,)])

    # A glob expands before the codec is chosen. Keep filename and raw
    # read_blob semantics and avoid applying the codec twice during inference.
    template = tmp / "out.csv.*"
    run(f"select sum(v), count(distinct filename) from read_csv('{template}', header=true, filename=true)", [(336, 8)])
    source = tmp / "input.bin"
    data = b'{"v":13}\n' * 12000
    source.write_bytes(bz2.compress(data))
    run(f"select count(*), sum(v) from read_ndjson('{source}', compression='BZIP2')", [(12000, 156000)])
    run(f"select hex(content) from read_blob('{source}')", [(source.read_bytes().hex().upper(),)])
    path = tmp / "auto.json.XZ"
    run(f"copy (select 23 as v) to '{path}' (format json)", [(1,)])
    assert lzma.decompress(path.read_bytes()).strip() == b'{"v":23}'
    run(f"select v from read_json('{path}')", [(23,)])
    path.write_bytes(path.read_bytes()[:8])
    run(f"select * from read_json('{path}')", error="truncated")
    plain = tmp / "plain.csv.bz2"
    run(f"copy (select 5 as v) to '{plain}' (format csv, compression none)", [(1,)])
    assert plain.read_bytes() == b"v\n5\n"
    run(f"select v from read_csv('{plain}', compression='none', header=true)", [(5,)])
    native = tmp / "plain.csv.gz"
    native.write_bytes(gzip.compress(plain.read_bytes()))
    run(f"select v from read_csv('{native}', header=true)", [(5,)])

    parts = tmp / "parts"
    run(f"copy (select i as v, i % 4 as k from range(16) t(i)) to '{parts}' "
        "(format csv, partition_by (k), compression bzip2, header true)", [(16,)])
    outputs = list(parts.glob("k=*/*.csv"))
    assert len(outputs) == 4
    assert sum(len(bz2.decompress(p.read_bytes()).splitlines()) - 1 for p in outputs) == 16

    # Reject before changing the destination, including on denied auto-detect.
    statement = f"copy (select 6 as v) to '{plain}' (format csv)"
    for disabled in ("compression_fs", "bzip2", "LocalFileSystem"):
        run(f"set disabled_filesystems='{disabled}'; {statement}", error="disabled")
    run("set enable_external_access=false; " + statement, error="external access")
    run(f"copy (select 7 as v) to '{plain}' (format csv, compression absent)", error="unavailable file compression")
    assert plain.read_bytes() == b"v\n5\n"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        checks(*sys.argv[1:], Path(directory))
