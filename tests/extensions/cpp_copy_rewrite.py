"""Verify the document projection and writer against an explicit community YAML package."""

from pathlib import Path
import sys
import tempfile

from check import cli


def checks(binary, adapter, package):
    run = cli(binary, f"{Path(adapter).resolve()}={Path(package).resolve()}")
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


if __name__ == "__main__":
    checks(*sys.argv[1:])
