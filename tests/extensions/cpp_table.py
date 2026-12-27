"""Drive the dynamic C table ABI at capacities smaller than the extension's batches."""

import ctypes as c
import os
from pathlib import Path
import tempfile
from unittest.mock import patch

U64 = c.c_uint64
Ptr = c.c_void_p
Release = c.CFUNCTYPE(None, Ptr)


class Vector(c.Structure):
    _fields_ = [("type", U64), ("data", Ptr), ("valid", c.POINTER(c.c_uint8))]


class Call(c.Structure):
    _fields_ = [("count", U64), ("argc", U64), ("args", c.POINTER(Vector)), ("out", Ptr),
                ("state", Ptr), ("other", Ptr), ("user", Ptr), ("error", c.c_char_p),
                ("release", Release), ("owner", Ptr)]


Callback = c.CFUNCTYPE(c.c_int32, c.POINTER(Call))


class Function(c.Structure):
    _fields_ = [("name", c.c_char_p), ("kind", U64), ("argc", U64), ("args", Ptr),
                ("result", U64), ("flags", U64), ("user", Ptr), ("scalar", Callback),
                ("state_size", U64), ("init", Callback), ("update", Callback),
                ("combine", Ptr), ("finalize", Ptr), ("destroy", Callback)]


class Extension(c.Structure):
    _fields_ = [("abi", U64), ("size", U64), ("name", c.c_char_p), ("version", c.c_char_p),
                ("count", U64), ("functions", c.POINTER(Function)), ("user", Ptr), ("close", Release)]


class Dynamic(c.Structure):
    _fields_ = [("positional", U64), ("names", Ptr), ("user", Ptr), ("optional", U64)]


class Field(c.Structure):
    _fields_ = [("name", c.c_char_p), ("type", U64)]


class Schema(c.Structure):
    _fields_ = [("count", U64), ("fields", c.POINTER(Field)), ("type_count", U64), ("types", Ptr)]


def check_table(adapter_path, fixture_path):
    with tempfile.TemporaryDirectory(dir=fixture_path.parent) as tmp:
        trace = Path(tmp) / "table.log"
        with patch.dict(os.environ, CPP_FIXTURE_TRACE=str(trace)):
            exercise(adapter_path, fixture_path, trace)


def exercise(adapter_path, fixture_path, trace):
    adapter = c.CDLL(str(adapter_path))
    catalog = c.CFUNCTYPE(c.c_int32, Ptr, Ptr, U64)
    unavailable = False

    @catalog
    def names(user, out, capacity):
        return -1 if unavailable else 0

    class Host(c.Structure):
        _fields_ = [("size", U64), ("user", Ptr), ("query", Ptr), ("catalog", catalog)]

    host = Host(c.sizeof(Host), None, None, names)
    load = adapter.iceblood_extension_init_host_v1
    load.argtypes = [U64, c.c_char_p, c.c_char_p, c.POINTER(Host)]
    load.restype = c.POINTER(Extension)
    error = c.create_string_buffer(512)
    ptr = load(1, os.fsencode(fixture_path), error, c.byref(host))
    assert ptr, error.value
    ext = ptr.contents
    try:
        fn = next(f for f in ext.functions[:ext.count] if f.name == b"cpp_rows")
        assert (fn.kind, fn.flags, fn.argc, fn.result) == (3, 16 | (1 << 20), 1, 0)
        user = Dynamic.from_address(fn.user).user
        count, mask, valid = c.c_int64(-2), U64(1), c.c_uint8(1)
        arg = Vector(2, c.addressof(count), c.pointer(valid))
        state = c.create_string_buffer(fn.state_size)
        schema = Schema()

        def counters():
            line = trace.read_text().splitlines()[-1]
            live, scans = line.split()
            return int(live.removeprefix("live=")), int(scans.removeprefix("scans="))

        def invoke(callback, capacity=1, out=schema, expected=None, with_state=True):
            error.value = b""
            binding = out is schema
            if binding:
                c.memset(c.addressof(schema), 0, c.sizeof(schema))
                c.memset(c.addressof(state), 0, fn.state_size)
            call = Call(capacity, int(binding), c.pointer(arg) if binding else None,
                        c.addressof(out) if out is not None else None, c.addressof(state) if with_state else None,
                        c.addressof(mask) if binding else None, user, c.cast(error, c.c_char_p))
            ok = callback(c.byref(call))
            if expected:
                assert not ok and expected in error.value, error.value
            else:
                assert ok, error.value
            return call

        def release(call):
            if call.release:
                call.release(call.owner)

        def columns():
            assert [(f.name, f.type) for f in schema.fields[:schema.count]] == [(b"i", 2), (b"remaining", 2)]

        # Reject malformed column names before entering the transport. The
        # same worker must remain usable for the next bind.
        release(invoke(fn.scalar, expected=b"invalid C++ table column name", with_state=False))
        count.value = 57
        described = invoke(fn.scalar, with_state=False)
        columns()
        release(described)
        # The release must complete before the worker acknowledges describe.
        assert trace.read_text().splitlines()[:2] == ["live=1 scans=0", "live=0 scans=0"]
        assert counters() == (0, 0)

        count.value = 124
        release(invoke(fn.init, expected=b"local init rejected 124"))
        assert counters() == (0, 0)
        for early in (True, False):
            count.value = 57
            before = counters()[1]
            opened = invoke(fn.init)
            columns()
            release(opened)
            try:
                assert counters()[0] == 3
                seen = 0
                # The fixture emits 17 rows at a time. An early close with
                # buffered rows must neither read ahead nor leak local state.
                capacities = [3, 7] if early else [3, 7, 2, 15, 20, 16, 7, 10, 8]
                for capacity in capacities:
                    buffers = [(U64 * (capacity + 1))() for _ in range(2)]
                    output = (Vector * 2)(*(Vector(2, c.addressof(b), (c.c_uint8 * capacity)()) for b in buffers))
                    for b in buffers:
                        b[capacity] = 999
                    batch = invoke(fn.update, capacity, output)
                    try:
                        n = batch.count
                        assert n == min(capacity, 17 - seen % 17, count.value - seen)
                        assert all(b[capacity] == 999 for b in buffers)
                        assert all(v.valid[:n] == [1] * n for v in output)
                        assert buffers[0][:n] == list(range(seen, seen + n))
                        assert buffers[1][:n] == [56 - i for i in range(seen, seen + n)]
                        seen += n
                    finally:
                        release(batch)
                assert (seen, counters()[1] - before) == ((10, 1) if early else (57, 5))
            finally:
                # Closing cannot depend on another successful catalog read.
                unavailable = True
                release(invoke(fn.destroy, 0, None))
                unavailable = False
            assert counters()[0] == 0
    finally:
        ext.close(ext.user)
    assert counters()[0] == 0
