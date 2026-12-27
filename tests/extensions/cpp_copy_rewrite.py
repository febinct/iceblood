"""Exercise COPY rewrites against explicitly supplied community packages."""

from pathlib import Path
import sys
import tempfile

from check import cli


def yaml(run):
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp, "rows.yaml")
        path = str(target).replace("'", "''")

        def write(n, options="", error=None):
            sql = f"copy (select i as id from range({n}) t(i) order by i) to '{path}' (format yaml{options})"
            run(sql, [(n,)], error=error)

        write(4099)
        expected = "---\n".join(f"id: {i}\n" for i in range(4099))
        assert target.read_text() == expected
        write(2, ", explicit_start true")
        assert target.read_text() == "---\nid: 0\n---\nid: 1\n"
        write(2, ", style 'flow'")
        assert target.read_text() == "{id: 0}\n{id: 1}\n"
        previous = target.read_bytes()
        for options, error in [
            (", document_separator false", "incompatible COPY document separator"),
            (", layout 'sequence', explicit_start true", "requires document separators"),
            (", style 'other'", "invalid COPY style"),
            (", indent 0", "invalid COPY indent"),
            (", unknown true", "unsupported COPY TO document option"),
        ]:
            write(2, options, error)
            assert target.read_bytes() == previous and list(Path(tmp).iterdir()) == [target]
        write(0)
        assert target.read_bytes() == b""


def ion(run):
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp, "rows.ion")
        path = str(target).replace("'", "''")

        def write(n, options="", error=None):
            run(f"copy (select i as id, 'a' as label from range({n}) t(i) order by i) "
                f"to '{path}' (format ion{options})", [(n,)], error=error)

        rows = ['{id: %d, label: "a"}' % i for i in range(2049)]
        write(2049)
        assert target.read_text() == "\n".join(rows) + "\n"
        write(2049, ", array true")
        assert target.read_text() == "[\n" + ",\n".join(rows) + "\n]\n"
        write(0, ", array true")
        assert target.read_bytes() == b"[\n\n]\n"
        write(2, ", binary true")
        assert target.read_bytes() == bytes.fromhex("e00100eaee8e8183db87b9826964856c6162656cd58a208b8161d68a21018b8161")
        previous = target.read_bytes()
        write(2, ", unknown true", "unsupported COPY TO Ion option")
        assert target.read_bytes() == previous and list(Path(tmp).iterdir()) == [target]


def gorz(run):
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp, "rows.gord")
        path = str(target).replace("'", "''")

        def write(query, options="", count=3, error=None):
            run(f"copy ({query}) to '{path}' (format gord{options})", [(count,)], error=error)

        write("select 'A' as k, i as v from range(2) t(i)", ", split 0", error="requires SPLIT")
        write("select 'A' as k, null::integer as v", error="invalid COPY TO GORD partition key")
        assert not list(Path(tmp).iterdir())
        query = "select * from (values ('B', 3), ('A', 14), ('A', 1)) t(k, v)"
        write(query, ", split 10")
        header = "## SERIAL = 0\n## LINE_FILTER = false\n## COLUMNS = k,v\n#File\tSource\tChrStart\tPosStart\tChrStop\tPosStop\tTags\n"
        data = "A_0_299999999.gorz\t1\tA\t1\tA\t14\t\nB_0_299999999.gorz\t2\tB\t3\tB\t3\t\n"
        assert (target / "thedict.gord").read_text() == header + data
        assert "## LINE_COUNT = 2\n" in (target / "A_0_299999999.gorz.meta").read_text()
        assert "## LINE_COUNT = 1\n" in (target / "B_0_299999999.gorz.meta").read_text()
        assert list(Path(tmp).iterdir()) == [target]


def miint(run):
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp, "rows.fasta")
        path = str(target).replace("'", "''")
        run(f"copy (select 'test' as read_id, 'X' as sequence1) to '{path}' (format fasta)", [(1,)])
        assert target.read_bytes() == b">test\nX\n"


def dataset(run, fmt):
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp, "rows." + fmt.split("_")[-1])
        path = str(target).replace("'", "''")
        query = f"copy (select 1 as id) to '{path}' (format {fmt})"
        run(query, [(1,)])
        if fmt.endswith("parquet"):
            run(f"select id from read_parquet('{path}/*.parquet')", [(1,)])
        else:
            assert list((target / "_versions").glob("*.manifest"))
            assert list((target / "data").glob("*.lance"))
        before = {f: f.read_bytes() for f in target.rglob("*") if f.is_file()}
        run(query, error="requires a regular file")
        assert before == {f: f.read_bytes() for f in target.rglob("*") if f.is_file()}
        assert list(Path(tmp).iterdir()) == [target]


def checks(binary, adapter, *packages):
    for package in packages:
        run = cli(binary, f"{Path(adapter).resolve()}={Path(package).resolve()}")
        name = Path(package).stem
        if name == "duckport":
            dataset(run, "duckport_parquet")
            dataset(run, "duckport_lance")
        elif name == "lance_conversion":
            dataset(run, "lance")
        else:
            {"yaml": yaml, "ion": ion, "gorz": gorz, "miint": miint}[name](run)


if __name__ == "__main__":
    checks(*sys.argv[1:])
