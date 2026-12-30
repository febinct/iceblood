# /// script
# requires-python = ">=3.13"
# dependencies = ["msgpack", "pyarrow", "vgi-python[duckdb]==0.55.3"]
# ///
"""Exercise signed Airport and VGI planning with a local Flight service and a child worker."""

import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path
import shlex
import sys
from tempfile import TemporaryDirectory

import msgpack
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.flight as flight

from check import cli


ORDERS = pa.table({"id": [1, 2, 3, 4], "city": ["York", "Paris", "York", "Rome"], "qty": [5, 7, None, 11]})


def record(batch):
    # Observe what each service sends, independently of the final SQL result.
    if "QUERY_FARM_ROWS" in os.environ:
        with Path(os.environ["QUERY_FARM_ROWS"]).open("a") as log:
            print(json.dumps(batch.column("id").to_pylist()), file=log)


def flight_orders(raw):
    if not raw:
        return ORDERS
    request = json.loads(raw)
    rows = ORDERS
    ops = {"COMPARE_EQUAL": pc.equal, "COMPARE_NOTEQUAL": pc.not_equal,
           "COMPARE_LESSTHAN": pc.less, "COMPARE_GREATERTHAN": pc.greater,
           "COMPARE_LESSTHANOREQUALTO": pc.less_equal, "COMPARE_GREATERTHANOREQUALTO": pc.greater_equal}
    for expr in request["filters"]:
        op = expr["type"]
        ref = expr["left"] if op in ops else expr["children"][0]
        name = request["column_binding_names_by_index"][ref["binding"]["column_index"]]
        assert ref["alias"] == name
        if op in ops:
            value = expr["right"]["value"]
            assert value["type"] == ref["return_type"]
            assert value["type"]["id"] == ("VARCHAR" if name == "city" else "BIGINT")
            mask = ops[op](rows[name], value["value"])
        else:
            assert op in ("OPERATOR_IS_NULL", "OPERATOR_IS_NOT_NULL")
            mask = pc.is_null(rows[name]) if op == "OPERATOR_IS_NULL" else pc.is_valid(rows[name])
        rows = rows.filter(mask)
    return rows


class Airport(flight.FlightServerBase):
    apply_filters = True

    def get_flight_info(self, context, descriptor):
        return flight.FlightInfo(ORDERS.schema, descriptor, [], len(ORDERS), -1)

    def do_action(self, context, action):
        assert action.type == "endpoints"
        request = msgpack.unpackb(action.body.to_pybytes(), raw=True)
        assert request[b"parameters"][b"column_ids"]
        ticket = b"orders:" + request[b"parameters"][b"json_filters"]
        endpoint = flight.FlightEndpoint(ticket, [f"grpc://127.0.0.1:{self.port}"])
        yield flight.Result(msgpack.packb([endpoint.serialize()], use_bin_type=False))

    def do_get(self, context, ticket):
        assert ticket.ticket.startswith(b"orders:")
        rows = flight_orders(ticket.ticket[len(b"orders:"):]) if self.apply_filters else ORDERS
        record(rows)
        return flight.RecordBatchStream(rows)


def worker(enabled):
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
            filter_pushdown = enabled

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
                batch = ORDERS.to_batches()[0]
                filters = params.current_pushdown_filters
                if filters is not None:
                    # Only the remote VGI SDK evaluator uses its DuckDB extra.
                    assert enabled
                    batch = filters.apply(batch)
                record(batch)
                if batch.num_rows:
                    out.emit(batch)
                else:
                    out.finish()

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


def check_filters(run, source, log, prefix=""):
    def query(sql, ids, batches):
        log.write_text("")
        run(prefix + sql, [(i,) for i in ids])
        sent = [json.loads(line) for line in log.read_text().splitlines()]
        assert sorted(sent) == sorted(batches), (sql, sent, batches)

    for predicate, ids, sent in [
        ("2 <= id and id < 4", [2, 3], [2, 3]),
        ("city = 'York'", [1, 3], [1, 3]),
        ("city <> 'Paris' and qty <= 7", [1], [1]),
        ("qty is null", [3], [3]),
        ("id >= 2 and qty is not null", [2, 4], [2, 4]),
        ("id >= 2 and length(city) > 4", [2], [2, 3, 4]),
        ("id = 1 or qty is null", [1, 3], [1, 2, 3, 4]),
        ("id < 0", [], []),
    ]:
        query(f"select id from {source} where {predicate} order by id", ids, [sent])
    query(f"select id from {source} where id = 1 union all select id from {source} where id > 2 order by id",
          [1, 3, 4], [[1], [3, 4]])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    for name in ("bridge", "httpfs", "airport", "vgi"):
        parser.add_argument(name, type=lambda path: Path(path).resolve(strict=True))
    args = parser.parse_args()
    os.environ["ICEBLOOD_TRACE_PLANNING"] = "1"
    with TemporaryDirectory() as directory, Airport(("127.0.0.1", 0)) as server:
        log = Path(directory) / "rows"
        os.environ["QUERY_FARM_ROWS"] = str(log)
        run = cli(args.iceblood, f"{args.bridge}={args.httpfs};{args.airport}")
        source = f"airport_take_flight('grpc://127.0.0.1:{server.port}', ['orders'])"
        check(run, "airport", ("post_bind", "optimize"), source)
        check_filters(run, source, log)
        server.apply_filters = False
        run(f"select id from {source} where id = 2", [(2,)])

        run = cli(args.iceblood, f"{args.bridge}={args.vgi}")

        def attach(mode):
            command = shlex.join([sys.executable, "-B", str(Path(__file__).resolve()), mode]).replace("'", "''")
            return f"attach 'sample' (type vgi, location '{command}'); "

        prefix = attach("--worker")
        check(run, "vgi", ("pre_optimize", "optimize"), "sample.main.orders", prefix)
        check_filters(run, "sample.main.orders", log, prefix)
        run(attach("--unfiltered") + "select id from sample.main.orders where id = 2", [(2,)])
        run(prefix + "drop table sample.main.orders", error="can only be read")
    print("ok Airport and VGI planner callbacks and remote predicates over live scans")


if __name__ == "__main__":
    if sys.argv[1:] in (["--worker"], ["--unfiltered"]):
        worker(sys.argv[1] == "--worker")
    else:
        main()
