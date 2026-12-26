"""Exercise cppfixture, duck_callbacks and duck_copy in one C++ worker."""

from check import cli


def checks(binary, bridge, parent, adapter, fixtures):
    def package(name):
        path = fixtures / (name + ".duckdb_extension")
        return f"{bridge}=capi:{adapter}={path};{parent}"

    run = cli(binary, package("duck_callbacks"), lifecycle=("callbacks", "cpp"))
    # The parent registers nested shapes. Both C resolvers must see the
    # correct prefix, even when no ANY argument supplies a concrete type.
    run("select typeof(callback_missing()) as t, callback_missing() is null as missing, "
        "callback_identity([cpp_shift(i), null])[1] as x from range(3) t(i) order by i",
        [("BIGINT[]", True, n) for n in (2, 3, 4)])
    run("select callback_total(cpp_shift(i)) as n from range(3) t(i)", [(27,)])

    # A COPY-only dependency cannot be represented by the SQL worker's
    # scalar, aggregate or table operations. Fail before opening the parent.
    result = cli(binary, package("duck_copy"), lifecycle=("checkcopy",))(
        "select 1", error="C dependency registered no supported functions")
    assert "COPY unavailable via C++ dependencies" in result.stderr, result.stderr
    assert "cpp close:" not in result.stderr, result.stderr


def mixed_checks(binary, bridge, adapter, fixtures):
    from check_cpp import build, package

    parent = fixtures / "cppfixture.duckdb_extension"
    build(parent)
    package(parent)
    checks(binary, bridge, parent, adapter, fixtures)
