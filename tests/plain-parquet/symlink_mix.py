# Tables over symlink manifests read several times in one statement, each time with other partition conditions, against DuckDB: joins, WITH,
# subqueries, windows, set operations, views, CTAS, DELETE, UPDATE, MERGE from them, and prepared statements with the partition as a parameter.
# Usage: symlink_mix.py BIN SEED N
import csv, io, os, random, shutil, subprocess, sys, tempfile, duckdb
B, seed, N = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]); r = random.Random(seed); C = r.choice; bad = ref = 0
def told(x): return 'NULL' if x is None else str(x)
with tempfile.TemporaryDirectory(prefix='symix-') as d:
    c = duckdb.connect()
    for n in range(N):
        if n % 10 == 0:
            setup = "attach ':memory:' as lab; use lab;"
            for t in 'ab':
                shutil.rmtree(f'{d}/{t}', True); two = r.random() < .5; fmt = C(['parquet', 'csv'])
                c.execute(f'drop table if exists {t}'); c.execute(f'create table {t}(id bigint, v bigint, s varchar, p varchar, q bigint)')
                files = []
                os.makedirs(f'{d}/{t}/raw')
                for f in range(6):
                    q = f"select i id, i*37%{C([5, 100])} v, 's'||(i%7) s from range({f*50},{f*50+C([1, 30, 50])}) t(i)"
                    c.execute(f"copy ({q}) to '{d}/{t}/raw/{f}.{fmt}' ({'format csv, header false' if fmt == 'csv' else 'format parquet'})"); files.append(q)
                for k in range(r.randint(1, 7)):
                    p, qv = C(['x', 'y', 'z', None]), C([1, 2, 3, None]); H = '__HIVE_DEFAULT_PARTITION__'
                    dr = f'{d}/{t}/m/p={p or H}' + (f'/q={qv or H}' if two else ''); os.makedirs(dr, exist_ok=True)
                    use = [r.randrange(6) for _ in range(r.randint(0, 4))]
                    open(f'{dr}/m{k}.txt', 'w').write(''.join(f'{d}/{t}/raw/{f}.{fmt}\n' for f in use))
                    for f in use: c.execute(f"insert into {t} select id, v, s, {repr(p) if p else 'null'}, {(qv or 'null') if two else 'null'} from ({files[f]})")
                part = 'p, q' if two else 'p'; 
                setup += f"create table {t} (id bigint, v bigint, s varchar, p varchar{', q bigint' if two else ''}) partitioned by ({part}) with (format='{fmt}', location='{d}/{t}/m', input_format='symlink');"
                if not two: c.execute(f'alter table {t} drop q')
                globals()['two_' + t] = two
        def cond(t, a=''):
            o = [f"{a}p='x'", f"{a}p<>'y'", f"{a}p is null", f"{a}p in ('y','z')", f"{a}p>'x' or {a}v>50", f"{a}v%3=0", f"{a}id<120", f"not ({a}p='z')", f"coalesce({a}p,'x')='x'", f"{a}p like '%y'", f"{a}p is not distinct from null", 'true', 'false', f"{a}p||'1'='x1'", f"upper({a}p)='Z'"]
            if globals()['two_' + t]: o += [f"{a}q=2", f"{a}q is null", f"{a}q<3 and {a}p='x'", f"{a}q+1=3", f"{a}q between 2 and 3", f"{a}q=length({a}p)", f"{a}q::varchar='1'"] * 2
            return C(o)
        t, u = C('ab'), C('ab'); A = 'count(*), sum(v), min(id), max(s), count(p)'
        q = C([
            lambda: f"select {A} from {t} where {cond(t)}",
            lambda: f"select p, {A} from {t} where {cond(t)} group by p",
            lambda: f"select {A} from {t} where {cond(t)} union all select {A} from {t} where {cond(t)}",
            lambda: f"select count(*), sum(x.v), sum(y.id) from {t} x join {u} y on x.{C(['id=y.id', 'p=y.p', 'v=y.v and x.p=y.p'])} where {cond(t,'x.')} and {cond(u,'y.')}",
            lambda: f"select count(*), sum(x.v), sum(y.id) from {t} x {C(['left', 'right', 'full'])} join {u} y on x.id=y.id and {cond(t,'x.')} and {cond(u,'y.')} where {C(['true', cond(t,'x.'), cond(u,'y.')])}",
            lambda: f"with w as (from {t}) select (select count(*) from w where {cond(t)}), (select sum(v) from w where {cond(t)}), (select max(id) from {t} where {cond(t)})",
            lambda: f"with w as materialized (from {t} where {cond(t)}) select count(*), sum(x.v) from w x join w y using (id) where {cond(t,'x.')}",
            lambda: f"select {A} from {t} where p {C(['in', 'not in'])} (select p from {u} where {cond(u)} and p is not null) and {cond(t)}",
            lambda: f"select {A} from {t} o where {C(['', 'not '])}exists (from {u} i where i.p=o.p and i.id=o.id and {cond(u,'i.')}) and {cond(t,'o.')}",
            lambda: f"select {A} from {t} where p = (select min(p) from {u} where {cond(u)})",
            lambda: f"select id, p, sum(v) over (partition by p order by id, v, s) from {t} where {cond(t)}",
            lambda: f"select count(*) filter ({cond(t)}), sum(v) filter ({cond(t)}) from {t}".replace('filter (', 'filter (where '),
            lambda: f"select {A} from (select * from {t} where {cond(t)} except all select * from {t} where {cond(t)})" ,
            lambda: f"select distinct p from {t} where {cond(t)}",
            lambda: f"select x.p, (select count(*) from {u} y where y.p = x.p and {cond(u,'y.')}) from (select distinct p from {t} where {cond(t)}) x",
        ])()
        K = r.random(); pre = ''; post = q
        if K < .12: pre = f"create view w1 as {q};"; q = post = 'from w1'
        elif K < .24: pre = f"create table w1 as select * from {t} where {cond(t)};"; q = post = f"select count(*), sum(v), min(p) from w1"
        elif K < .36: pre = f"create table w1 as from {t}; delete from w1 where id in (select id from {u} where {cond(u)});"; q = post = "select count(*), sum(v), min(p) from w1"
        elif K < .46: pre = f"create table w1 as select distinct id, 0::bigint v from {t}; update w1 set v = x.n from (select id, count(*) n from {u} where {cond(u)} group by id) x where x.id = w1.id;"; q = post = "select count(*), sum(v), max(v) from w1"
        elif K < .56: pre = f"create table w1 as select distinct id, 0::bigint v from {t}; merge into w1 using (select id, count(*) n from {u} where {cond(u)} group by id) x on x.id = w1.id when matched and x.n > 1 then delete when matched then update set v = n when not matched then insert values (x.id, -n);"; q = post = "select count(*), sum(v), max(v) from w1"
        elif K < .72:
            a1, a2 = r.sample(['x', 'y', 'z', 'w'], 2); w = C(["p = $1", "p <> $1", "p is not distinct from $1", "p >= $1 and v > 3", "coalesce(p, 'x') = $1"])
            pre = f"prepare w2 as select {A} from {t} where {w}; execute w2('{a1}');"; post = f"execute w2('{a2}')"; q = post
        try:
            c.execute('drop view if exists w1') if 'create view' in pre else c.execute('drop table if exists w1') if pre else None
        except duckdb.Error: c.execute('drop table if exists w1') if 'create view' in pre else c.execute('drop view if exists w1')
        try:
            for x in pre.split(';'):
                if x.strip(): c.execute(x)
            want = sorted([told(x) for x in w] for w in c.execute(q).fetchall())
        except duckdb.Error as e: skip = globals().get('skip', 0) + 1; globals()['skip'] = skip; continue
        view = r.random() < .15
        p = subprocess.run([B, '--no-init', '--workers', C('148'), setup + pre + "select '#####' as mark;" + q], capture_output=True, text=True)
        if p.returncode: ref += 1; print('REFUSED', pre, q, p.stderr[:300]); continue
        got = sorted(list(csv.reader(io.StringIO(p.stdout.split('#####\n')[1])))[1:])
        got = [x for x in got if x]
        full = globals().get("full", 0) + (len(want) > 0 and want[0][0] != "0"); globals()["full"] = full
        if got != want: bad += 1; print('BAD', n, pre, q, got[:3], want[:3])
print(f'{seed}: {N} queries, {bad} bad, {ref} refused, {globals().get("full")} not empty, {globals().get("skip", 0)} refused by DuckDB')
