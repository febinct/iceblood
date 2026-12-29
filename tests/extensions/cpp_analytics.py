"""Check signed DuckPGQ table analytics on persisted property graphs."""

import argparse
import tempfile
from pathlib import Path

from host_query import script

ENABLE = "set active_grammar_extensions=['duckpgq']"
RANK = "pagerank(social, student, know)"
WCC = "weakly_connected_component('Social', 'Student', 'Know')"
LCC = "local_clustering_coefficient(SOCIAL, STUDENT, KNOW)"


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    with tempfile.TemporaryDirectory() as folder:
        def run(statements, expected, error=None):
            return script(binary, plugin, statements, expected, options=("--folder", folder), error=error)

        run([
            ENABLE, "create table people(k integer, other varchar)",
            "insert into people(k) values (50),(70),(40),(20),(30)",
            "create table links(src integer, dst integer)",
            "insert into links values (50,70),(70,40),(40,50),(40,20),(50,70),(70,50),(null,null)",
            "create property graph Social vertex tables (people properties(other) label Student) "
            "edge tables (links source key(src) references people(k) destination key(dst) references people(k) "
            "no properties label Know)",
        ], [])
        # No grammar setting or session graph in the next process. These
        # scores come from DuckPGQ 7e300af593 on the same directed multigraph.
        combined = (f"select p.k as id, round(p.pagerank,9) as score, c.componentId, "
                    f"round(l.local_clustering_coefficient::double,6) as coefficient "
                    f"from {RANK} p join {WCC} c on c.k=p.k join {LCC} l on l.k=p.k order by p.k")
        expected = [(20, 0.132812961, 3, 0.0), (30, 0.059076805, 4, 0.0),
                    (40, 0.173497670, 3, 0.333333), (50, 0.247233826, 3, 1.0),
                    (70, 0.269225128, 3, 1.0)]
        run([
            "select create_csr_vertex(0,2,0,1) as id",
            "select create_csr_edge(0,2,1,1,0,1,9) as id",
            combined, "select csre as id from get_csr_e(0)", "select delete_csr(0) as id",
            f"select typeof(pagerank.k) as id, typeof(pagerank.pagerank) as score from {RANK} limit 1",
            f"select typeof(wcc.componentId) as id from {WCC} limit 1",
            f"select typeof(lcc.local_clustering_coefficient) as id from {LCC} limit 1",
        ], [(1,), (1,), *expected, (1,), (True,), ("INTEGER", "DOUBLE"), ("BIGINT",), ("FLOAT",)])

        # A self-loop contributes to both the local and adjacent counts.
        run(["begin", "insert into links values (20,20)",
             f"select k as id, local_clustering_coefficient from {LCC} where k in (20,40) order by k",
             "rollback", combined], [(20, 1.5), (40, 0.5), *expected])
        run(["insert into links values (30,20)", f"select count(distinct componentId) as id from {WCC}"], [(1,)])
        # The self-loop was rolled back. Reinserting it changes the score.
        rank20 = f"select round(pagerank,9) as id from {RANK} where k=20"
        run([rank20, "begin", "insert into links values (20,20)", rank20, "rollback", rank20],
            [(0.174277202,), (0.584553626,), (0.174277202,)])
        run(["begin", "insert into people(k) values (50)", f"from {WCC}", "rollback"],
            [], "Non-existent/non-unique vertices")
        run(["begin", "insert into links values (30,999)", f"from {RANK}", "rollback"],
            [], "Non-existent/non-unique vertices")
        for call, error in [
            ("pagerank(missing, student, know)", "does not exist"),
            ("pagerank(social, people, know)", "no matching graph table"),
            ("weakly_connected_component(social, student, links)", "no matching graph table"),
            ("local_clustering_coefficient(social, student, student)", "no matching graph table"),
            ("pagerank(social, student)", "3 positional arguments"),
            ("pagerank(social, student, '')", "empty edge label"),
        ]:
            run([f"from {call}"], [], error)
        for call in (WCC, LCC, RANK):
            run(["begin", "delete from links", f"from {call}", "rollback"], [], "CSR")
        run(["delete from links", "delete from people",
             *[f"select count(*) as id from {call}" for call in (WCC, LCC, RANK)]], [(0,), (0,), (0,)])
        more_graphs(run)
        bipartite(run)
    print("ok DuckPGQ PageRank, components and local clustering over persisted graphs", flush=True)


def more_graphs(run):
    # Both tenant-local ids and arbitrary text keys must be joined through
    # their declared columns, without treating any of them as array indexes.
    run([
        ENABLE, 'create table users("user key" varchar, tenant integer, flags integer)',
        "insert into users values ('A',1,1),('B',1,1),('A',2,2),('B',2,2)",
        "create table follows(s varchar,d varchar,t integer, flags integer)",
        "insert into follows values ('A','B',1,1),('A','B',2,2)",
        "create property graph tenants vertex tables (users label account in flags (first_group,second_group)) "
        'edge tables (follows source key(s,t) references users("user key",tenant) '
        'destination key(d,t) references users("user key",tenant) label follows in flags (direct,indirect))',
        'select "user key" as id, componentId from weakly_connected_component(tenants,account,follows) '
        'order by componentId, id',
        'select "user key" as id, componentId from weakly_connected_component(tenants,second_group,indirect) '
        'order by id',
    ], [("A", 1), ("B", 1), ("A", 3), ("B", 3), ("A", 1), ("B", 1)])
    run([
        "insert into people(k) select i from range(2051) t(i)",
        "insert into links select i, i+1 from range(2049) t(i)",
        f"select count(*) as id, count(distinct componentId) as groups_found from {WCC}",
    ], [(2051, 2)])
    run([
        ENABLE, "create table stale(__pgq_id integer, dest integer)",
        "insert into stale values (1,0)",
        "create property graph oldkeys vertex tables (people) edge tables "
        "(stale source key(__pgq_id) references people(k) destination key(dest) references people(k))",
        "alter table stale rename column __pgq_id to previous",
        "from pagerank(oldkeys, people, stale)",
    ], [], "property graph column __pgq_id does not exist")
    run([
        ENABLE, "create table bigkeys(k varchar)",
        "insert into bigkeys select repeat('x',12000) || i::varchar from range(100) t(i)",
        "create table biglinks(s varchar,d varchar)",
        "insert into biglinks select k,k from bigkeys",
        "create property graph strings vertex tables(bigkeys) edge tables "
        "(biglinks source key(s) references bigkeys(k) destination key(d) references bigkeys(k))",
        "set memory_limit='2MB'", "from pagerank(strings,bigkeys,biglinks)",
    ], [], "DuckPGQ graph analytics memory limit exceeded")


def bipartite(run):
    # Both endpoints start at rowid 0, with separate key names and types.
    # The unrelated table is deliberately listed first in the graph.
    run([
        ENABLE,
        "create table places(k integer)",
        "create table borrowers(person_no integer, tenant integer, flags integer)",
        "insert into borrowers values (0,1,1),(1,2,1),(2,2,2),(3,3,2)",
        'create table books("book key" varchar, branch integer, flags integer)',
        "create table loans(borrower integer, tenant integer, book varchar, branch integer, flags integer)",
        "create property graph library vertex tables(places, books label title in flags (local_title,remote_title), "
        "borrowers label patron in flags (adult,junior)) edge tables("
        "loans source key(borrower,tenant) references borrowers(person_no,tenant) "
        'destination key(book,branch) references books("book key",branch) label loan in flags (onsite,online))',
    ], [])
    wc = "weakly_connected_component(library, patron, loan)"
    wb = "weakly_connected_component(library, title, loan)"
    run([f"select count(distinct componentId) as id from {wc}", f"select count(*) as id from {wb}",
         "select count(*) as id from pagerank(library,title,loan)"], [(4,), (0,), (0,)])
    run(["insert into books values ('0',1,1),('1',2,1),('2',2,2),('3',3,2)",
         "insert into loans values (0,1,'0',1,1),(0,1,'0',1,1),(0,1,'1',2,1),"
         "(1,2,'1',2,1),(2,2,'2',2,2),(null,null,'0',1,1),(0,1,null,null,1)"], [])

    # Sources all have the same base rank, 1/(10 + 0.85*3), including
    # the two CSR padding slots. The three active sources send mass to
    # the destinations in proportions 2/3, 4/3, 1 and 0 respectively.
    run([
        "select person_no as id, typeof(person_no) as kind, round(pagerank,5) as score "
        "from pagerank(library, patron, loan) order by id",
        'select "book key" as id, typeof("book key") as kind, round(pagerank,5) as score '
        "from pagerank('library','title','loan') order by id",
        "select count(*) as id, max(local_clustering_coefficient) as largest "
        "from local_clustering_coefficient(library,patron,loan)",
        "select count(*) as id, max(local_clustering_coefficient) as largest "
        "from local_clustering_coefficient(library,title,loan)",
    ], [(i, "INTEGER", 0.07968) for i in range(4)] + [
        ("0", "VARCHAR", 0.12483), ("1", "VARCHAR", 0.16999),
        ("2", "VARCHAR", 0.14741), ("3", "VARCHAR", 0.07968), (4, 0), (4, 0)])

    # The source and destination lookups must use the same component
    # numbers. Two equal rowids on opposite sides may still be isolated.
    connected = (f'select a.person_no as id, b."book key" as book from {wc} a '
                 f'join {wb} b on a.componentId=b.componentId order by 1,2')
    pairs = [(0, "0"), (0, "1"), (1, "0"), (1, "1"), (2, "2")]
    run([connected, "begin", "insert into loans values (3,3,'3',3,1)", connected,
         "rollback", connected], [*pairs, *pairs, (3, "3"), *pairs])
    run([
        "select count(*) as id, count(distinct componentId) as groups_found "
        "from weakly_connected_component(library,adult,onsite)",
        "select count(*) as id, count(distinct componentId) as groups_found "
        "from weakly_connected_component(library,adult,online)",
        'select "book key" as id from pagerank(library,remote_title,online) order by id',
        "begin", "insert into books values ('0',2,1)",
        f"select count(*) as id, count(distinct componentId) as groups_found from {wb}", "rollback",
    ], [(2, 1), (2, 2), ("2",), ("3",), (5, 4)])
    for mutation, label in [
        ("insert into books values ('3',3,1)", "patron"),
        ("insert into borrowers values (3,3,1)", "title"),
        ("insert into loans values (0,1,'1',1,1)", "patron"),
        ("insert into loans values (0,2,'1',2,1)", "title"),
    ]:
        run(["begin", mutation, f"from pagerank(library,{label},loan)", "rollback"],
            [], "Non-existent/non-unique vertices")
    run(["begin", "insert into loans values (0,1,'absent',1,1)",
         "from local_clustering_coefficient(library,title,loan)", "rollback"],
        [], "Non-existent/non-unique vertices")
    run(["from pagerank(library,places,loan)"], [], "not an endpoint")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("package", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    checks(args.iceblood, args.bridge, args.package)
