"""Exercise C++ package loading, shared registrations and hook lifetimes."""

import os
import shutil

from check import cli
from host_query import script


def fixtures(folder, patch):
    from check_cpp import build, package

    folder.mkdir()
    hooks = folder / "cpphooks.duckdb_extension"
    build(hooks, "cpp_dependencies.cpp", [f"-DIB_DUCKDB_PATCH={patch}"])
    package(hooks, version=f"v2.0.{patch}")
    # A hard link to the dependency would reuse its dlopen handle.
    consumer = folder / "cppconsumer.duckdb_extension"
    shutil.copyfile(hooks, consumer)
    for name in ("cpppartial", "cpprejected", "cppguard", "cppabsent", "cppschemas"):
        os.link(consumer, folder / f"{name}.duckdb_extension")
    os.link(hooks, folder / "CppHooks.duckdb_extension")


def lifecycle(result, parent, retained=False, recovery=False):
    events = [line[6:] for line in result.stderr.splitlines() if line.startswith("graph ")]
    active = set()
    held = None
    startup = []
    guarded = []
    for event in events:
        kind, _, detail = event.partition(" ")
        if kind == "open":
            assert detail not in active, events
            active.add(detail)
        elif kind == "close":
            assert detail in active, events
            active.remove(detail)
        elif kind == "retained":
            assert retained and held is None and detail in active, events
            held = detail
        elif kind == "unload" and retained:
            assert active == ({held} if detail == parent else set()), events
        elif kind == "client":
            assert detail in active, events
            startup.append(kind)
        elif kind in ("guarded", "recovered"):
            assert detail in active, events
            guarded.append(kind)
        elif kind in ("begin", "loaded", "failed", "original"):
            assert not active, events
            startup.append(event)
    assert not active, events
    # A loaded callback sees the committed flag, but an observer veto must
    # clear it before invoking the failure callback.
    outcome = [] if parent in ("cpppartial", "cppguard") else [f"loaded {parent} 1"]
    if parent != "cppconsumer":
        outcome.extend([f"failed {parent} 0", "original error"])
    assert startup == ["loaded cpphooks 1", f"begin {parent} 0", "client", *outcome], events
    expected = ["guarded", "recovered"] if recovery else ["guarded"] if parent == "cppguard" else []
    assert guarded == expected, events
    assert events.count("mapped") == 2, events
    if retained:
        # The dependency's last connection still owns the database and the
        # consumer's registrations when the consumer's static objects die.
        unloads = [event for event in events if event.startswith("unload ")]
        assert unloads == [f"unload {parent}", "unload cpphooks"], events
        assert events.index(f"unload {parent}") < events.index(f"release {parent}"), events
    else:
        assert events[-2:] == [f"unload {parent}", "unload cpphooks"], events
    for marker in ("release cpphooks", f"release {parent}", "hook destroyed"):
        assert events.count(marker) == 1, events
    assert events.count("exception destroyed") == int(parent == "cpppartial"), events


def checks(binary, bridge, root):
    def run(*paths):
        return cli(binary, f"{bridge}={';'.join(map(str, paths))}")

    for patch in (0, 1):
        folder = root / str(patch)
        hooks = folder / "cpphooks.duckdb_extension"
        consumer = folder / "cppconsumer.duckdb_extension"
        other = root / str(1 - patch) / consumer.name
        schemas = run(folder / "cppschemas.duckdb_extension")
        result = schemas("select cpp_shadow(i) as a, CppSchemas.cpp_shadow(i) as b, "
                         "cpp_visible(i) as c, cppschemas.cpp_visible(i) as d, "
                         "private_functions.cpp_hidden(i) as e, cpp_direct(i) as f "
                         "from range(2) t(i) order by i",
                         [(1, 2, 3, 3, 4, 5), (2, 3, 4, 4, 5, 6)])
        assert "DuckDB partial:" not in result.stderr, result.stderr
        assert result.stderr.count("released direct function") == 1, result.stderr
        schemas("select cpp_hidden(1::bigint)", error="there is no function cpp_hidden")
        schemas("select cpp_create_late(1::bigint)", error="read-only outside system registration")
        for paths, reason in [
            ((hooks, other), "DuckDB C++ dependency version mismatch"),
            ((hooks, folder / "CppHooks.duckdb_extension"), "duplicate DuckDB C++ extension"),
            ((hooks, folder / "absent.duckdb_extension"), "cannot open C++ extension"),
        ]:
            result = run(*paths)("select 1", error=reason)
            assert "graph mapped" not in result.stderr, result.stderr

        # Having the dependency next to the parent does not authorize loading it.
        missing = run(consumer)("select 1", error="missing explicit dependency")
        assert missing.stderr.count("graph mapped") == 1, missing.stderr
        # An otherwise compatible package can be missing its entry point.
        # The earlier package must receive both events and tear down cleanly.
        absent = run(hooks, folder / "cppabsent.duckdb_extension")(
            "select 1", error="missing C++ extension entry point cppabsent_duckdb_cpp_init")
        events = [line[6:] for line in absent.stderr.splitlines() if line.startswith("graph ")]
        assert [e for e in events if e.startswith(("begin ", "loaded ", "failed "))] == [
            "loaded cpphooks 1", "begin cppabsent 0", "failed cppabsent 0"], events
        assert events.count("release cpphooks") == events.count("hook destroyed") == 1, events
        assert events[-1] == "unload cpphooks", events

        for parent, reason in [("cpppartial", "consumer registration failed"),
                               ("cppguard", "private DuckDB query execution is unsupported"),
                               ("cpprejected", "loaded callback rejected consumer")]:
            failed = run(hooks, folder / f"{parent}.duckdb_extension")("select 1", error=reason)
            lifecycle(failed, parent)
        loaded = run(hooks, consumer)(
            "select cpp_producer(i) as a, cpp_consumer(i) as b from range(3) t(i) order by i",
            [(7, 21), (8, 24), (9, 27)])
        lifecycle(loaded, "cppconsumer")
        assert "DuckDB partial: cpphooks (dependency of cppconsumer): cpp_missing_window:" in loaded.stderr, loaded.stderr
        grouped = run(hooks, consumer)
        grouped("select abs(-8) as builtin, cpphooks.abs(-8) as supplied, cpp_producer() as added",
                [(8, -1, 42)])
        grouped("select function_name, extension_name, len(parameters) as n from duckdb_functions() "
                "where extension_name in ('cppconsumer', 'cpphooks') and "
                "function_name in ('abs', 'cpp_consumer', 'cpp_producer') order by function_name, n",
                [("abs", "cpphooks", 1), ("cpp_consumer", "cppconsumer", 1),
                 ("cpp_producer", "cppconsumer", 0), ("cpp_producer", "cpphooks", 1)])
        # The package ignores the private query failure and returns a value.
        # The worker must reject that result, then serve the next statement.
        recovered = script(binary, f"{bridge}={hooks};{consumer}", [
            "select cpp_consumer(i - 43) as id from range(1) t(i)",
            "select cpp_consumer(i) as id from range(1) t(i)",
        ], [(21,)], error="private DuckDB query execution is unsupported")
        lifecycle(recovered, "cppconsumer", recovery=True)
        direct = script(binary, f"{bridge}={hooks};{consumer}", [
            "create temp table private_items as select 7::bigint as n",
            "select cpp_consumer(i - 44) as id from range(1) t(i)",
            "update private_items set n = 9",
            "select cpp_consumer(i - 44) as id from range(1) t(i)",
            "attach ':memory:' as private_aux",
            "select cpp_consumer(i - 45) as id from range(1) t(i)",
            "select current_database() as id",
        ], [(42,), (48,), (3,), ("private_aux",)])
        assert "private DuckDB query execution" not in direct.stderr, direct.stderr
        lifecycle(direct, "cppconsumer")
        retained = run(hooks, consumer)("select cpp_producer(-42::bigint)", [(-35,)])
        lifecycle(retained, "cppconsumer", retained=True)
