"""A faulty package must fail the current load or call and leave the host usable."""

import ctypes as c
import fcntl
import os
import shutil
import signal
import subprocess
import sys

from check import cli
from cpp_table import Call, Extension, U64, Vector

WORKER_ERROR = "C++ extension worker"


def checks(binary, bridge, root):
    from check_cpp import build, package

    folder = root / "path with spaces = ok"
    folder.mkdir()
    fixture = folder / "fault.duckdb_extension"
    badinit = folder / "badinit.duckdb_extension"
    dependency = folder / "borrowed.duckdb_extension"
    adapter = folder / "borrowed.so"
    build(fixture, "cpp_fault.cpp")
    package(fixture)
    os.link(fixture, adapter)
    package(dependency, abi="C_STRUCT_UNSTABLE")
    result = cli(binary, f"{bridge}=capi:{adapter}={dependency};{fixture}")(
        "select * from fault_open()", error="invalid C++ extension worker message")
    assert "released before destroy" in result.stderr, result.stderr
    os.link(fixture, badinit)
    throwing = folder / "throws.duckdb_extension"
    os.link(fixture, throwing)
    result = cli(binary, f"{bridge}={throwing}")("select 1", error="package registration failed")
    assert "package exception destroyed" in result.stderr, result.stderr

    for phase, plugin, query in [
        ("init", badinit, "select 1"),
        ("release", fixture, "explain select * from cpp_fault_release(1)"),
        ("callback", fixture, "select cpp_worker_pid(-1::bigint)"),
    ]:
        result = cli(binary, f"{bridge}={plugin}")(query, error=WORKER_ERROR)
        if f"fixture crash in {phase}" not in result.stderr:
            raise AssertionError(f"did not reach {phase}\n{result.stderr}")

    # Run the C ABI with the default SIGPIPE disposition in a dedicated host,
    # so a leaked process or descriptor is observable before the host exits.
    alone = shutil.copyfile(bridge, folder / "lone adapter.so")
    host = subprocess.run([sys.executable, __file__, bridge, fixture, badinit, alone],
                          stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30)
    if host.returncode:
        raise AssertionError(f"fault host exited with {host.returncode}\n{host.stderr}")


def pid(ext, arg=0, expected=None, count=1, argc=1):
    fn = ext.functions[0]
    assert fn.name == b"cpp_worker_pid" and not fn.flags & 8
    value, result = c.c_int64(arg), c.c_int64()
    valid, present = c.c_uint8(1), c.c_uint8()
    src = Vector(2, c.addressof(value), c.pointer(valid))
    out = Vector(2, c.addressof(result), c.pointer(present))
    error = c.create_string_buffer(512)
    call = Call(count, argc, c.pointer(src), c.addressof(out), None, None, fn.user, c.cast(error, c.c_char_p))
    try:
        ok = fn.scalar(c.byref(call))
        if expected:
            assert not ok and expected.encode() in error.value, error.value
        else:
            assert ok and present.value == 1, error.value
            return result.value
    finally:
        if call.release:
            call.release(call.owner)


def entry(bridge):
    load = c.CDLL(bridge).iceblood_extension_init_v1
    load.argtypes = [U64, c.c_char_p, c.c_char_p]
    load.restype = c.POINTER(Extension)
    return load


def exercise(bridge, fixture, badinit, alone):
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    load, missing = entry(bridge), entry(alone)
    error = c.create_string_buffer(512)
    marker = fcntl.fcntl(1, fcntl.F_DUPFD, 64)
    before = set(os.listdir("/proc/self/fd"))

    def clean():
        assert set(os.listdir("/proc/self/fd")) == before, "leaked worker fd"
        try:
            status = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            return
        raise AssertionError(f"unreaped worker {status}")

    def start():
        ptr = load(1, os.fsencode(fixture), error)
        assert ptr, error.value
        return ptr.contents

    try:
        failed = missing(1, os.fsencode(fixture), error)
        assert not failed and b"spawn duckcpp-worker" in error.value, error.value
        clean()
        failed = load(1, os.fsencode(badinit), error)
        assert not failed and b"terminated by signal 11" in error.value, error.value
        clean()

        # With stdin closed, socketpair returns (0, 3). dup2(3, 3) must clear CLOEXEC.
        saved = fcntl.fcntl(0, fcntl.F_DUPFD_CLOEXEC, 4)
        os.close(0)
        try:
            unused = start()
            unused.close(unused.user)
        finally:
            os.dup2(saved, 0)
            os.close(saved)
        clean()

        survivor = start()
        try:
            other = start()
            try:
                first, second = pid(survivor, marker), pid(other, marker)
                assert first != second and first > 1 and second > 1
                # The size check precedes any read from the one-row input.
                pid(survivor, expected="cannot encode", count=1 << 30)
                assert pid(survivor) == first
                # The worker declines a well-framed call with a missing argument.
                pid(survivor, expected="extension argument count mismatch", argc=0)
                assert pid(survivor) == first
                pid(survivor, -2, "fault fixture declined request")
                assert pid(survivor) == first
                # Wait without reaping to guarantee a write to a closed socket.
                if second <= 1 or os.waitid(os.P_PID, second, os.WEXITED | os.WNOHANG | os.WNOWAIT):
                    raise AssertionError(f"not a live worker: {second}")
                os.kill(second, signal.SIGKILL)
                os.waitid(os.P_PID, second, os.WEXITED | os.WNOWAIT)
                pid(other, expected="terminated by signal 9")
                pid(other, expected=WORKER_ERROR)
            finally:
                other.close(other.user)
            assert pid(survivor) == first
        finally:
            survivor.close(survivor.user)
        clean()
    finally:
        os.close(marker)


if __name__ == "__main__":
    exercise(*sys.argv[1:])
