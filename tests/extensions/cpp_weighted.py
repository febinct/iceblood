"""Choose minimum-cost walks over reopened DuckPGQ property graphs."""

import argparse
import json
import tempfile
from pathlib import Path

from host_query import script


# The two routes of cost five tie. A zero-cost cycle can extend either
# route, and the direct edge is the most expensive way to reach vertex 3.
EDGES = [(0, 3, 12), (0, 1, 2), (1, 3, 3), (0, 2, 1), (2, 3, 4), (0, 1, 2),
         (3, 4, 0), (1, 2, 0), (4, 3, 0), (0, 4, None), (2, 5, 8), (3, 5, 1), (5, 5, 0)]


def signed_costs(binary, plugin):
    # Use the signed scalar in a separate session with the same non-NULL
    # edges. GRAPH_TABLE must never take ownership of a caller's CSR.
    edges = [(s, d, i, w) for i, (s, d, w) in enumerate(EDGES) if w is not None]
    degrees = [(i, sum(s == i for s, *_ in edges)) for i in range(7)]
    n = len(edges)
    result = script(binary, plugin, [
        "select sum(create_csr_vertex(0,7,i,n)) from (values " + ",".join(map(str, degrees)) + ") t(i,n)",
        f"select sum(create_csr_edge(0,7,{n},{n},s,d,e,w::bigint)) from (values "
        + ",".join(map(str, edges)) + ") t(s,d,e,w)",
        "select i as id, cheapest_path_length(0,7,0,i) as cost from range(7)t(i) order by i",
    ], [(0, 0), (1, 2), (2, 1), (3, 5), (4, 5), (5, 6), (6, None)])
    return [(r["id"], r["cost"]) for r in map(json.loads, result.stdout.splitlines())
            if "id" in r and r["cost"] is not None]


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    oracle = signed_costs(binary, plugin)
    with tempfile.TemporaryDirectory() as folder:
        def run(statements, expected, error=None):
            return script(binary, plugin, ["set active_grammar_extensions=['duckpgq']", *statements],
                          expected, options=("--folder", folder), error=error)

        values = ",".join(f"({s},{d},{w if w is not None else 'null'},{i != 2})"
                          for i, (s, d, w) in enumerate(EDGES))
        run([
            "create table node(k int)", "insert into node select i from range(7)t(i)",
            "create table road(s int, d int, toll bigint, allowed boolean)",
            f"insert into road values {values},(null,6,1,true),(0,null,1,true)",
            "create property graph g vertex tables(node) edge tables("
            "road source key(s) references node(k) destination key(d) references node(k) "
            "properties(toll as weight, allowed))",
        ], [])

        def path(q="+", where="a.k=0", cols="path_cost(p) as cost", edge="e:road", cost="e.weight"):
            return (f"from graph_table(g match p = any cheapest (a:node)-[{edge}]->{q}(b:node) "
                    f"cost {cost} where {where} columns(b.k as id, {cols})) order by id")

        run([path("*")], oracle)
        trace = "path_cost(p) as cost, path_length(p) as hops, edges(p) as route"
        run([
            path(cols=trace),
            path("{1,2}", "a.k=0 and b.k=5", trace),
            path("{4}", "a.k=0 and b.k=4", trace),
            path("{4,}", "a.k=0 and b.k=4", trace),
            path("{0}", "a.k=6", trace),
            path("+", "a.k=6", trace),
            path("+", "a.k=3 and b.k=3", trace),
        ], [
            (1, 2, 1, "[1]"), (2, 1, 1, "[3]"), (3, 5, 2, "[1, 2]"),
            (4, 5, 3, "[1, 2, 6]"), (5, 6, 3, "[1, 2, 11]"),
            (5, 9, 2, "[3, 10]"), (4, 6, 4, "[1, 7, 4, 6]"),
            (4, 5, 5, "[1, 2, 6, 8, 6]"), (6, 0, 0, "[]"), (3, 0, 2, "[6, 8]"),
        ])
        run([
            path("", "a.k=0 and b.k=1", "e.weight, e.rowid, path_cost(p) as cost"),
            "from graph_table(g match p = any cheapest (a:node)-[e:road]->(b:node where e.rowid=5) "
            "cost e.weight columns(e.rowid as id, path_cost(p) as cost))",
            "from graph_table(g match p = any cheapest (a:node)-[e:road]->+(m:node)-[f:road]->+(b:node) "
            "cost weight where a.k=0 and b.k=4 columns(m.k as id, path_cost(p) as cost, edges(p) as route))",
            path("+", "a.k=0 and b.k=3", "vertices(p) as v, element_id(p) as route",
                 "e:road where e.allowed"),
            "prepare price as " + path("+", "a.k=? and path_cost(p)<=?", "typeof(path_cost(p)), path_cost(p)"),
            "execute price(0,2)",
            "from graph_table(g match p = any shortest (a:node)-[e:road where e.weight is not null "
            "and e.weight>1]->+(b:node) where a.k=0 and b.k=3 columns(path_length(p) as id))",
        ], [(1, 2, 1, 2), (5, 2), (1, 5, "[1, 2, 6]"), (3, "[0, 2, 3]", "[0, 3, 2, 4, 3]"),
            (1, "BIGINT", 2), (2, "BIGINT", 1), (1,)])
        for sql, error in [
            (path(cost="e.toll"), "unknown COST property"),
            (path(cost="e.allowed"), "must be numeric"),
            (path(cost="other.weight"), "COST must name"),
            (path().replace("cost e.weight ", ""), "expected cost"),
            (path().replace("any cheapest", "any shortest").replace("cost e.weight ", ""), "requires ANY CHEAPEST"),
            (path("?"), "optional edges"),
        ]:
            run([sql], [], error=error)
        run(["insert into road values (0,3,5,true)", path("+", "a.k=0 and b.k=3", trace)],
            [(3, 5, 1, "[15]")])
        heterogeneous(run)
        weights(run)
    print("ok DuckPGQ weighted paths, signed CSR comparison, bounds, costs and guards", flush=True)


def heterogeneous(run):
    # Each table has its own row zero. The cheapest first leg leads to
    # the expensive second leg. Rank full routes by the two outer vertices.
    run([
        "create table town(k int)", "insert into town values(1)",
        "create table hub(k int)", "insert into hub values(1),(2)",
        "create table port(k int)", "insert into port values(1)",
        "create table rail(s int,d int,weight int)", "insert into rail values(1,1,1),(1,2,4)",
        "create table boat(s int,d int,fare double)", "insert into boat values(1,1,10),(2,1,1.25)",
        "create table depot(k int)", "create table unrelated(s int,d int)",
        "create property graph routes vertex tables(town,hub,port,depot) edge tables("
        "rail source key(s) references town(k) destination key(d) references hub(k), "
        "boat source key(s) references hub(k) destination key(d) references port(k) properties(fare as weight), "
        "unrelated source key(s) references depot(k) destination key(d) references depot(k))",
    ], [])

    def route(pattern, extra="", before=""):
        return (f"from graph_table(routes match {before}p = any cheapest {pattern} cost weight "
                f"columns(path_cost(p) as id, path_length(p) as hops, element_id(p) as route{extra}))")

    best = (5.25, 2, "[0, 1, 1, 1, 0]")
    run([
        route("(a:town)-[]->*(b:port)"),
        route("(a:port)<-[]-+(b:town)"),
        route("(a:town)-[]-{2}(b:port)", ", typeof(path_cost(p)) as kind"),
        route("(a:town)-[e:rail]->(h:hub)-[f:boat]->(b:port)", ", h.k, e.weight, f.weight as other"),
        route("(a:town)-[e:rail]->+(h:hub where h.k=1)-[f:boat]->+(b:port)", ", h.k"),
        route("(a:port)-[]->+(b:town)"),
        route("(a:town)-[]->{0}(b:town)", ", typeof(path_cost(p)) as kind"),
        route("(a)-[e:rail]->(h:hub)-[f:boat]->(b:port)", before="(a:town), "),
    ], [best, best, (*best, "DOUBLE"), (*best, 2, 4, 1.25), (11.0, 2, "[0, 0, 0, 0, 0]", 1),
        (0, 0, "[0]", "BIGINT"), best])


def weights(run):
    run([
        "create table fees(s int,d int,price bigint,rate double)",
        "insert into fees values(0,1,9007199254740993,1.5),(0,2,9007199254740992,1.25),(2,1,0,0.125)",
        "create property graph fares vertex tables(node) edge tables("
        "fees source key(s) references node(k) destination key(d) references node(k))",
    ], [])

    def cost(name, edge="e:fees"):
        return (f"from graph_table(fares match p = any cheapest (a:node)-[{edge}]->+(b:node) "
                f"cost e.{name} where a.k=0 and b.k=1 columns(path_cost(p) as id, path_length(p) as hops))")

    run([cost("price"), cost("rate")], [(9007199254740992, 2), (1.375, 2)])
    run(["insert into fees values(0,1,-1,-1)", cost("price", "e:fees where e.price>=0")],
        [(9007199254740992, 2)])
    run([cost("price")], [], error="invalid DuckPGQ edge weight")
    for bad in ("-1", "'NaN'", "'Infinity'"):
        run([f"update fees set rate={bad}::double where price=-1", cost("rate")], [],
            error="invalid DuckPGQ edge weight")
    run(["delete from fees", "insert into fees values(0,2,9223372036854775807,1e308),(2,1,1,1e308)",
         cost("price")], [], error="path cost overflow")
    run([cost("rate")], [], error="path cost overflow")
    run([
        "create table last_fee(s int,d int,price double)", "insert into last_fee values (1,3,0.5)",
        "create property graph mixed vertex tables(node) edge tables("
        "fees source key(s) references node(k) destination key(d) references node(k), "
        "last_fee source key(s) references node(k) destination key(d) references node(k))",
        "from graph_table(mixed match p = any cheapest (a:node)-[e:fees]->(m:node)-[f:fees]->(n:node)"
        "-[h:last_fee]->(b:node) cost price columns(path_cost(p) as id, typeof(path_cost(p)) as kind))",
    ], [(float(2**63), "DOUBLE")])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("package", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    checks(args.iceblood, args.bridge, args.package)
