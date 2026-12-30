"""Exercise the signed erpl_odata listing over a persistent Iceblood database."""

import argparse
from pathlib import Path
import tempfile

from check import cli
from host_query import script


LIST = "odp_odata_list_subscriptions()"
COUNT = f"select count(*) as id from {LIST}"
STATE = "erpl_web.odp_subscriptions"
COLUMNS = (
    "subscription_id varchar, service_url varchar, entity_set_name varchar, secret_name varchar, "
    "delta_token varchar, created_at timestamp, last_updated timestamp, subscription_status varchar, "
    "preference_applied boolean, schema_version integer"
)


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    memory = ["attach ':memory:' as scratch", "use scratch"]
    script(binary, plugin, [*memory, COUNT], [], error="requires a persistent")
    script(binary, plugin, [COUNT], [], options=("--folder", "s3://odp-test/state"),
           error="requires a persistent")
    with tempfile.TemporaryDirectory() as folder:
        options = ("--folder", folder)
        script(binary, plugin, [
            f"prepare subscriptions as {COUNT}",
            "execute subscriptions",
            "create schema erpl_web",
            f"create table {STATE} ({COLUMNS})",
            f"insert into {STATE} values "
            "('first', 'service', 'orders', 'red', '', timestamp '2025-01-01 01:02:03.123456', "
            "null, 'active', false, 2), "
            "('second', 'service', 'orders', 'blue', 'token', timestamp '2025-01-01 01:02:03.234567', "
            "timestamp '2026-02-03 04:05:06.789', 'paused', true, 2)",
            "execute subscriptions",
            *memory,
            f"select s.subscription_id as id from {LIST} s where s.preference_applied",
        ], [(0,), (2,), ("second",)], options=options)

        # Reopen to check persistence, raw timestamp ordering and the public nine-column shape.
        run = cli(binary, plugin, options=options)
        run(f"call {LIST}", [
            ("second", "service", "orders", "blue", "token", "2025-01-01 01:02:03",
             "2026-02-03 04:05:06", "paused", True),
            ("first", "service", "orders", "red", None, "2025-01-01 01:02:03",
             "1970-01-01 00:00:00", "active", False),
        ])
        script(binary, plugin, ["begin read only", COUNT, "rollback"], [],
               options=options, error="read-only")
        script(binary, plugin, [f"update {STATE} set schema_version=77", COUNT], [],
               options=options, error="unsupported ODP subscription schema version")
        script(binary, plugin, [f"drop table {STATE}", f"create table {STATE} (subscription_id varchar)", COUNT],
               [], options=options, error="schema_version")
    print("ok erpl_odata subscription snapshots, persistence, catalog choice and schema checks")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    checks(args.iceblood, args.bridge.resolve(), args.package.resolve())
