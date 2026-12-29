"""union_order.py ICEBLOOD SEED N: N random UNION ALLs of 1 to 6 branches over Parquet and CSV files, range(), joins and rankings, written by COPY to CSV,
JSON and Parquet, to several files of CSV, and by CREATE TABLE AS. Rows have to be in DuckDB's order, those of a join only by branch."""
import duckdb,subprocess,random,sys,os,shutil,tempfile,json
B,seed,N=sys.argv[1],int(sys.argv[2]),int(sys.argv[3]); R=random.Random(seed); C=R.choice
T=tempfile.mkdtemp(prefix='order-'); d=duckdb.connect(); bad=n=ref=joins=0; kinds={}
def tables():
    for t in 'abc':
        rows=C([0,50,3000,60000,200000]); g=C([200,2048,10000,60000]); 
        d.execute(f"copy (select i, (hash(i,{ord(t)})%97)::int k, 'v'||hash(i,1)%{C([5,100000])} s, repeat('x',(hash(i,2)%{C([1,1,60])})::int) w, (i*0.5)::double f from range({rows}) r(i)) to '{T}/{t}.parquet' (row_group_size {max(g,rows//40 or 1)})")
    for t in 'de':
        rows=C([10,3000,40000]); d.execute(f"copy (select i, (hash(i)%97)::int k, 'c'||i s, '' w, i*2.5 f from range({rows}) r(i)) to '{T}/{t}.csv' (header)")
def branch():
    t=C('aaabbcde'); src=f"read_parquet('{T}/{t}.parquet')" if t in 'abc' else f"read_csv('{T}/{t}.csv')"
    w=C(['','','',f' where k < {R.randrange(1,97)}',f' where k = {R.randrange(97)}',' where i % 1000 = 7',' where i > 2500',' where i < 0'])
    j=R.random()
    if j<.1: return f"select i, k, 'g'::varchar s, '' w, i * 1.0 f from range({C([3,5000,90000])}) r(i), (select {R.randrange(9)} k) z"
    if j<.17: return f"select {R.randrange(99)} i, 1 k, 'one' s, '' w, 0.5 f"
    if j<.27: return f"select t.i, t.k, 'j'||u.n s, t.w, t.f from {src} t join (select x k, 'n'||x n from range({C([3,97])}) q(x)) u on t.k = u.k{w.replace('where k','where t.k').replace('where i','where t.i')}"
    if j<.32: return f"(select i, k, s, w, f::double f from {src}{w} order by k desc, i limit {C([5,2000])})"
    return f"select i, k, {C(['s','upper(s) s'])}, w, f::double f from {src}{w}"
try:
    for q_ in range(N):
        if q_%25==0: tables()
        m=C([1,2,2,3,4,6]); q=' union all '.join(f'select i + {j_}0000000 i, k, s, w, f from ({branch()}) b{j_}' for j_ in range(m))
        if R.random()<.2: q=f"select i, k + 1 k, s, w, f from ({q}) z where k <> {R.randrange(97)}"
        how=C(['csv','csv','json','parquet','table','split'])
        o=C([[],[],['--workers','1'],['--workers','2'],['--workers','8'],['--memory','60'],['--memory','200','--workers','8']])
        x=f'{T}/out'; shutil.rmtree(x,ignore_errors=True); os.path.exists(x) and os.remove(x); shutil.rmtree(T+'/db',ignore_errors=True); os.mkdir(T+'/db')
        read={'csv':f"read_csv('{x}', header=true, all_varchar=true, parallel=false)",'json':f"read_json('{x}')",'parquet':f"read_parquet('{x}')",'table':f"read_parquet('{x}')",'split':None}[how]
        if how=='csv': s=f"copy ({q}) to '{x}' (format csv, header)"
        elif how=='json': s=f"copy ({q}) to '{x}' (format json)"
        elif how=='parquet': s=f"copy ({q}) to '{x}' (format parquet, row_group_size {C([500,20000,122880])})"
        elif how=='split': s=f"copy ({q}) to '{x}' (format csv, header, per_thread_output false, file_size_bytes '{C([20000,300000])}')"
        else: s=f"create table t as {q}; copy (select * from t) to '{x}' (format parquet)"
        want=[(a,b,c_) for a,b,c_ in d.execute(f"select i, k, s from ({q})").fetchall()]
        r=subprocess.run([B,'--no-init','--folder',T+'/db',*o,s],capture_output=True,text=True,timeout=120)
        if r.returncode:
            ref+=1; e=r.stderr.strip()[-160:]; kinds[e[:60]]=kinds.get(e[:60],0)+1
            if 'memory' not in e and kinds[e[:60]]==1: print('REFUSED',how,o,e,s[:900])
            continue
        if how=='split':
            got=[]
            if os.path.isdir(x):
                import re
                for f in sorted(os.listdir(x),key=lambda f:[int(z) for z in re.findall(r'\d+',f)]): got+=d.execute(f"select i::bigint,k::int,s from read_csv('{x}/{f}',header=true,all_varchar=true,parallel=false)").fetchall()
            else: got=d.execute(f"select i::bigint,k::int,s from read_csv('{x}',header=true,all_varchar=true,parallel=false)").fetchall()
        elif how=='json' and not want: got=[]
        else: got=d.execute(f"select i::bigint,k::int,s from {read}").fetchall()
        n+=1
        if ' join (' in s and sorted(map(str,got))==sorted(map(str,want)) and [g[0]//10000000 for g in got]==[g[0]//10000000 for g in want]: joins+=1; continue
        if got!=want:
            bad+=1; same=sorted(map(str,got))==sorted(map(str,want)); i=next((i for i,(a,b) in enumerate(zip(want,got)) if a!=b),None)
            if bad<9: print('BAD',how,o,'same rows, other order' if same else f'{len(want)} and {len(got)} rows', i, len(want), s[:1200])
            kinds[(how,same)]=kinds.get((how,same),0)+1
finally: shutil.rmtree(T)
print('ok' if not bad else 'FAIL',seed,'compared',n,'bad',bad,'refused',ref,'joins in branch order',joins,kinds)
sys.exit(bad>0)
