"""Exercise a local shellfs package in an offline worker. No package downloads."""

import os
from pathlib import Path
import shlex
import sys
import tempfile
from unittest.mock import patch

from check import cli


def literal(value):
    return "'" + value.replace("'", "''") + "'"


def checks(binary, bridge, package, tmp):
    run = cli(binary, f"{bridge}={package}")
    marker, output, local = (tmp / f for f in ("opened", "out.csv", "local.csv"))
    local.write_text("v\n23\n")
    source = f"printf x >> {shlex.quote(str(marker))}; printf 'v\\n19\\n' |"
    target = f"| cat > {shlex.quote(str(output))}"
    raw = "printf '\\000\\377a' |"
    json = """printf '{"v":42}' |"""
    read = f"select v from read_csv({literal(source)}, header=true)"
    write = f"copy (select 42 as v) to {literal(target)} (format csv, header true)"
    key = "ICEBLOOD_EXTENSION_FILESYSTEM_PATHS"
    with patch.dict(os.environ):
        os.environ.pop(key, None)
        run(read, error=key)
        run(write, error=key)
        os.environ[key] = source + "extra"
        run(read, error=key)
        os.environ[key] = "\n".join([source, target, raw, json])
        for statement in (read, write):
            run("set enable_external_access=false; " + statement, error="external access")
            run("set disabled_filesystems='ShellFileSystem'; " + statement, error="disabled")
        run("select * from read_text([" + literal(source) + ", 'printf unexpected |'])", error=key)
        assert not marker.exists() and not output.exists()
        run(read, [(19,)])
        assert marker.read_text() == "x"
        run(f"select sum(v) from read_csv([{literal(str(local))},{literal(source)}], header=true)", [(42,)])
        assert marker.read_text() == "xx"
        run(f"select filename,content from read_text({literal(source)})", [(source, "v\n19\n")])
        assert marker.read_text() == "xxx"
        run(f"select hex(content),size,epoch(last_modified) from read_blob({literal(raw)})", [("00FF61", 0, 0)])
        run(f"select v from read_json({literal(json)})", [(42,)])
        run(write, [(1,)])
        assert output.read_text() == "v\n42\n"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        checks(*sys.argv[1:], Path(directory))
