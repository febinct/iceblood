# /// script
# requires-python = ">=3.13"
# dependencies = ["msgpack", "pyarrow", "vgi-python==0.55.3"]
# ///
"""Exercise signed Airport and VGI planning with a local Flight service and a child worker."""

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import shlex
import sys

import msgpack
import pyarrow as pa
import pyarrow.flight as flight

from check import cli


ORDERS = pa.table({"id": [1, 2, 3, 4], "city": ["York", "Paris", "York", "Rome"], "qty": [5, 7, None, 11]})


class Airport(flight.FlightServerBase):
    def get_flight_info(self, context, descriptor):
        return flight.FlightInfo(ORDERS.schema, descriptor, [], len(ORDERS), -1)

    def do_action(self, context, action):
        assert action.type == "endpoints"
        request = msgpack.unpackb(action.body.to_pybytes(), raw=True)
        assert request[b"parameters"][b"column_ids"]
        endpoint = flight.FlightEndpoint(b"orders", [f"grpc://127.0.0.1:{self.port}"])
        yield flight.Result(msgpack.packb([endpoint.serialize()], use_bin_type=False))

    def do_get(self, context, ticket):
        # Keep the advertised Arrow schema. Projection and filtering run locally.
        assert ticket.ticket == b"orders"
        return flight.RecordBatchStream(ORDERS)


def worker():
    from vgi import Worker
    from vgi.catalog import Catalog, Schema, Table
    from vgi.invocation import BindResponse
    from vgi.table_function import TableFunctionGenerator, init_single_worker
    from vgi_rpc import ArrowSerializableDataclass

    @dataclass
    class Args:
        pass

    @dataclass
    class State(ArrowSerializableDataclass):
        sent: bool = False

    @init_single_worker
    class Orders(TableFunctionGenerator[Args, State]):
        class Meta:
            name = "orders_scan"
            description = "Test orders"

        @classmethod
        def on_bind(cls, params):
            return BindResponse(output_schema=ORDERS.schema)

        @classmethod
        def initial_state(cls, params):
            return State()

        @classmethod
        def process(cls, params, state, out):
            if state.sent:
                out.finish()
            else:
                state.sent = True
                out.emit(ORDERS.to_batches()[0])

    class Local(Worker):
        catalog = Catalog(name="sample", schemas=[Schema(path=["main"], tables=[Table(name="orders", function=Orders)])])

    Local().run()


def cases(source):
    return [
        (f"select city, sum(qty) from {source} where id >= 2 group by city order by city",
         [("Paris", 7), ("Rome", 11), ("York", None)]),
        (f"select string_agg(distinct city, ':' order by city), list(id order by id desc)[2] from {source}",
         [("Paris:Rome:York", 3)]),
    ]


def check(run, package, phases, source, prefix=""):
    for query, expected in cases(source):
        result = run(prefix + query, expected)
        assert "DuckDB partial:" not in result.stderr, result.stderr
        for phase in phases:
            assert f"DuckDB planning: {package} {phase} callback " in result.stderr, result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    for name in ("bridge", "httpfs", "airport", "vgi"):
        parser.add_argument(name, type=lambda path: Path(path).resolve(strict=True))
    args = parser.parse_args()
    os.environ["ICEBLOOD_TRACE_PLANNING"] = "1"
    with Airport(("127.0.0.1", 0)) as server:
        run = cli(args.iceblood, f"{args.bridge}={args.httpfs};{args.airport}")
        check(run, "airport", ("post_bind", "optimize"),
              f"airport_take_flight('grpc://127.0.0.1:{server.port}', ['orders'])")
    command = shlex.join([sys.executable, "-B", str(Path(__file__).resolve()), "--worker"]).replace("'", "''")
    attach = f"attach 'sample' (type vgi, location '{command}'); "
    run = cli(args.iceblood, f"{args.bridge}={args.vgi}")
    check(run, "vgi", ("pre_optimize", "optimize"), "sample.main.orders", attach)
    run(attach + "drop table sample.main.orders", error="can only be read")
    print("ok Airport and VGI planner callbacks over live scans")


if __name__ == "__main__":
    if sys.argv[1:] == ["--worker"]:
        worker()
    else:
        main()
