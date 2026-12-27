"""recursion.py BIN SEED N: random recursive queries whose steps make 1 to 10,000 rows, grow and shrink across 4,096 rows,
build growing texts, nulls, decimals and hugeints, raise late errors, stop at LIMIT/WHERE, nest inside subqueries or outer
recursions, join small tables, run up to 3,000 turns, and run a third with a small --memory limit that forces spilling,
compared against DuckDB."""
import random,subprocess,sys,csv,io,duckdb,tempfile
from concurrent.futures import ThreadPoolExecutor
B,seed,N=sys.argv[1],int(sys.argv[2]),int(sys.argv[3]); R=random.Random(seed); c=duckdb.connect(); D=tempfile.TemporaryDirectory(); F=f'{D.name}/g.parquet'
c.execute(f"select setseed({seed%100/100})"); c.execute(f"copy (select i id, if(random()<.1,null,(random()*i)::int) up, if(random()<.2,null,'n'||(random()*20)::int) s, (random()*100)::decimal(9,2) d from range(400) t(i)) to '{F}'")
# An expression for the next value of each column: a number, a text, a decimal, a double.
X=['x+1','x*3%101','if(i%3=0,null,x)','coalesce(x,i)','case when x>50 then x-50 else x+i end','nullif(x,7)','-x','x+length(t)','i']
T=["t","left(t||i,8)","t||'x'","if(i%4=1,null,t)","coalesce(t,'none')","upper(t)","case when i%2=0 then 'even' else t end","'c'||x","replace(t,'1','2')","reverse(t)"]
M=['m','m+1.25','round(m,1)','if(x>3,m,null)','coalesce(m,0.5)','abs(m-i)']
Y=['y*1.5','y+x','sqrt(abs(y))','if(i%5=0,null,y)','coalesce(y,1)','y/2']
def num(e): return f'({e})::bigint'
def gen_spill():
    kind=R.randrange(5)
    if kind==0:
        # Multi-row integer recursion exceeding 1-2 MB across turns.
        rows=R.choice([500,1000,2000,3500]); turns=R.choice([120,200,350])
        return (f"with recursive r(i,n,k) as (select 0::bigint, i::bigint, (i*3%97)::bigint from range({rows}) q(i) "
                f"union all select i+1, n+1, (k+i)%997 from r where i<{turns}) "
                f"select count(*), sum(n), sum(k), min(n), max(n) from r")
    if kind==1:
        # Single-row growing text recursion whose shared dictionary crosses 1-2 MB.
        turns=R.choice([1500,2000,2500]); step=R.choice(["s||'x'","s||chr((97+(i%26))::int)","case when i%50=0 then null else coalesce(s,'a')||'ab' end"])
        return (f"with recursive r(i,s) as (select 0::bigint, 'a'::varchar union all select i+1, {step} from r where i<{turns}) "
                f"select count(*), sum(length(s)), max(length(s)) from r")
    if kind==2:
        # Multi-row text + hugeint recursion with nulls crossing 1-2 MB.
        rows=R.choice([200,500,1200]); turns=R.choice([80,140,220])
        return (f"with recursive r(i,h,s) as (select 0::bigint, (5000000000000000000+i)::hugeint, 't'||(i%19) from range({rows}) q(i) "
                f"union all select i+1, case when i%7=0 then null else coalesce(h,1::hugeint)+1000000000000000000::hugeint end, "
                f"case when i%11=0 then null else left(coalesce(s,'')||'z', 40) end from r where i<{turns}) "
                f"select count(*), count(h), max(h), sum(length(s)) from r")
    if kind==3:
        # Grow past BATCH (4096) and shrink back while spilling under small --memory.
        start=R.choice([5000,6000]); turns=R.choice([60,100])
        return (f"with recursive r(i,x,s) as (select 0::bigint, i::bigint, 'p'||(i%31) from range({start}) q(i) "
                f"union all select i+1, x+1, case when i<20 then s||'a' else left(s,16) end from r where (i=0 and x<5000) or (i=1 and x<1500) or (i>1 and i<{turns})) "
                f"select count(*), sum(x), sum(length(s)) from r")
    # Inner join with settled table crossing 1-2 MB.
    seed_n=R.choice([400,800,1500]); turns=R.choice([80,140])
    return (f"with recursive r(i,x,t,m) as (select 0::bigint, (i*5%400)::bigint, 'r'||i, 1.0::decimal(18,2) from range({seed_n}) q(i) "
            f"union all select r.i+1, g.id::bigint, coalesce(g.s,r.t), (r.m+coalesce(g.d,0))::decimal(18,2) "
            f"from r join '{F}' g on g.id=(r.x*7+r.i)%400 where r.i<{turns}) "
            f"select count(*), sum(x), min(t), max(t), sum(m) from r")
def gen():
    mode=R.randrange(12)
    if mode==5:
        # Grow and shrink across BATCH (4096 rows), up to 10,000 rows per step.
        start=R.choice([1,500,5000,9000]); mid=R.choice([5,200,4096,6000]); lim=R.choice([3,5,7])
        tx=R.choice(["'v'||(x%17)","if(x%5=0,null,'v'||(x%11))","t||'a'"])
        return (f"with recursive r(i,x,t) as (select 0, i::bigint, 's'||(i%7) from range({start}) q(i) "
                f"union all select i+1, x, {tx} from r where (i=0 and x<{mid}) or (i=1 and x<{min(start,mid,50)}) or (i>1 and i<{lim})) "
                f"select i, count(*), sum(x), min(t), max(t) from r group by 1")
    if mode==6:
        # Growing texts, nulls, wide decimals and hugeints crossing 64 bits.
        n=R.choice([5,30,200,800]); step_h=R.choice(['h+4000000000000000000::hugeint','case when i%3=0 then null else coalesce(h,1::hugeint)+5000000000000000000::hugeint end'])
        step_d=R.choice(['d+100000000000000000.25::decimal(28,2)','case when i%4=0 then null else coalesce(d,0::decimal(28,2))+999999999999999999.75::decimal(28,2) end'])
        step_s=R.choice(["s||'x'","case when i%5=0 then null else coalesce(s,'')||'/'||i end"])
        return (f"with recursive r(i,s,d,h) as (select 0, 'a'::varchar, 1.50::decimal(28,2), 5000000000000000000::hugeint "
                f"union all select i+1, {step_s}, ({step_d})::decimal(28,2), ({step_h})::hugeint from r where i<{n}) "
                f"select count(*), max(length(s)), sum(d), max(h) from r")
    if mode==7:
        # Late step error, either guarded by CASE or triggered on a late turn.
        n=R.choice([10,80,300]); fail_at=R.choice([n-1,n,n+1]); expr=R.choice(['1/0',"cast('bad' as bigint)",'9223372036854775807::bigint+1'])
        return (f"with recursive r(i,x) as (select 0, 1::bigint "
                f"union all select i+1, case when i<{fail_at} then x+1 else {expr} end from r where i<{n}) "
                f"select count(*), sum(x) from r")
    if mode==8:
        # LIMIT above (including endless recursion and filtered Cycle.reader).
        lim=R.choice([0,1,10,50,200]); endless=R.choice([True,False]); filt=R.choice(['',f' where i%{R.choice([2,3,7])}=0',f' where i>{R.choice([5,40])}'])
        stop='' if endless else f' where i<{lim*4+100}'
        return f"with recursive r(i,s) as (select 0, 'k'::varchar union all select i+1, left(s||'a',12) from r{stop}) select i, s from r{filt} limit {lim}"
    if mode==9:
        # Nested recursion: inside a correlated subquery or inside an outer recursive step.
        if R.randrange(2):
            return ("select k, (with recursive r(n,s) as (select k::bigint, 'p'::varchar "
                    "union all select n+1, s||'x' from r where n<k+15) select sum(n)+max(length(s)) from r) "
                    "from (values (1),(7),(25),(100)) t(k)")
        outer_n=R.choice([4,10,20])
        return (f"with recursive a(i,k) as (select 0, 1::bigint "
                f"union all select i+1, k+(with recursive b(m) as (select 1 union all select m+1 from b where m<a.i+2) select count(*) from b) "
                f"from a where i<{outer_n}) select i, k from a")
    if mode==10:
        # Deep single-row recursion up to 3,000 turns.
        n=R.choice([500,1500,3000])
        if R.randrange(2):
            return f"with recursive r(i,a,b) as (select 0, 0::bigint, 1::bigint union all select i+1, b, (a+b)%1000000007 from r where i<{n}) select count(*), max(b) from r"
        return f"with recursive r(i,x,s) as (select 0, 1::bigint, ''::varchar union all select i+1, (x*3+i)%997, case when i<200 then s||'x' else s end from r where i<{n}) select count(*), sum(x), max(length(s)) from r"
    if mode==11:
        # Inner join with settled table fanning out and shrinking across turns.
        n=R.choice([5,25,60]); seed_n=R.choice([1,10,80])
        return (f"with recursive r(i,x,t,m) as (select 0, (i*5%400)::bigint, 'r'||i, 1.0::decimal(18,2) from range({seed_n}) q(i) "
                f"union all select r.i+1, g.id::bigint, coalesce(g.s,r.t), (r.m+coalesce(g.d,0))::decimal(18,2) "
                f"from r join '{F}' g on g.id=(r.x*7+r.i)%400 where r.i<{n}) "
                f"select count(*), sum(x), min(t), max(t), sum(m) from r")
    n=R.choice([3,20,60,150]); z=mode; w=R.choice(['','',f' and coalesce(x,0)<>{R.randrange(60)}',' and (t is null or length(t)<30)'])
    step=f"select i+1, {num(R.choice(X))}, {R.choice(T)}, ({R.choice(M)})::decimal(18,2), ({R.choice(Y)})::double"
    base="select 0, 5::bigint, 'a'::varchar, 1.5::decimal(18,2), 2.0::double"
    if z==1: base+=" union all select 0, null, null, null, null"
    if z==2: step=f"select i+1, {num(R.choice(['g.id','g.up','x+g.id']))}, {R.choice(['g.s','t','coalesce(g.s,t)'])}, ({R.choice(['m','g.d','m+g.d'])})::decimal(18,2), y"; src=f"r {R.choice(['','left '])}join '{F}' g on g.id=(x*7+i)%400"
    elif z==3: src=f"r join '{F}' g on g.up=x"; step="select i+1, g.id, coalesce(g.s,t), g.d::decimal(18,2), y"; n=min(n,20); w+=' and i<4'
    else: src='r'
    if z==4: step="select max(i)+1, sum(x)::bigint, min(t), max(m)::decimal(18,2), avg(y)"; w+=''; return f"with recursive r(i,x,t,m,y) as ({base} union all select * from ({step} from r where i<{n}{w}) q(a,b,c,d,e) where a is not null) select * from r"
    return f"with recursive r(i,x,t,m,y) as ({base} union {R.choice(['all','all',''])} {step} from {src} where i<{n}{w}) select {R.choice(['*','*','count(*),sum(x),min(t),max(t),sum(m)'])} from r"
def norm(v):
    if v is None or v in ('NULL',''): return 'NULL'
    try: x='%.7g'%float(v); return '0' if x=='-0' else x
    except (ValueError,TypeError): return str(v)
def run(item):
    q,mem=item
    cmd=[B,'--no-init','--workers',str(1+len(q)%3)]
    if mem is not None: cmd+=['--memory',str(mem)]
    cmd.append(q)
    return subprocess.run(cmd,capture_output=True,text=True,timeout=60)
Q=[]; both=0
for idx in range(N):
    if idx%3==0:
        q=gen_spill(); mem=R.choice([1,2])
    else:
        q=gen(); mem=None
    try: Q.append((q,mem,sorted([norm(v) for v in x] for x in c.execute(q).fetchall())))
    except duckdb.Error as e: Q.append((q,mem,None))
bad=0
with ThreadPoolExecutor(3) as pool: ran=list(pool.map(lambda x: run((x[0],x[1])),Q))
for (q,mem,want),r in zip(Q,ran):
    got=None if r.returncode else sorted([norm(v) for v in x or ['']] for x in list(csv.reader(io.StringIO(r.stdout)))[1:] if not (x and x[0].startswith('time_us')))
    both+=got is None and want is None
    if got!=want: bad+=1; print('BAD',f'mem={mem}',q,r.stderr[-200:],[x for x in got or [] if x not in (want or [])][:2],[x for x in want or [] if x not in (got or [])][:2],flush=True)
print(f'{N} queries, {bad} bad, {both} refused by both'); sys.exit(bad>0)
