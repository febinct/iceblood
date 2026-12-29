# csv_filters.py BINARY SEED N: conditions on columns of random CSV files, in iceblood and DuckDB. Rows that fail them are passed over while the file is
# read, so files have quotes, delimiters and line ends in quotes, short and long rows, nulls, and rows that are faulty in columns behind the tested ones.
# Each table is also written with the casts of the lakehouse benchmark, from several files, and read back.
import random,sys,os,tempfile,shutil,collections
from concurrent.futures import ThreadPoolExecutor
from two_readers import Ours,con,settled,fetched
B,SEED,N=sys.argv[1],int(sys.argv[2]),int(sys.argv[3]); R=random.Random(SEED); w=tempfile.mkdtemp(prefix='iceblood-csv-filters-')
pick=lambda *xs: R.choice(xs)
def text(s): return "'"+s.replace("'","''")+"'"
WORDS=['D','I','C','DUNIT','PRICE','3','30','','a,b','say "x"','line\nend','é','longer than sixteen bytes','longer than sixteen bytes, too','NULL',' D','d']
NUMBERS=['0','0.0','0.','.0','-0','-0.0','00','+0','1.5','-2.25','1e3','12345.678','0.000','7','','1E-7','9007199254740993','123456789012345678']
TIMES=['2026/11/15 04:05:00','2026/01/01 00:00:00','2026-11-15 04:05:00','2026/11/15','2026/2/3 1:02:03','','2024/02/29 23:59:59']
def value(k): return pick(*(WORDS[:6] if k=='key' else WORDS if k=='word' else NUMBERS if k=='number' else TIMES))
def cell(v,delim,odd):
    if any(c in v for c in (delim,'"','\n','\r')) or R.random()<odd: return '"'+v.replace('"','""')+'"'
    return v
ODD=set() # files with a stray quote or delimiter
def write(name,kinds,delim,nl,faults,odd):
    rows=[]
    for _ in range(pick(0,1,5,200,200,2000)):
        vs=[cell(value(k),delim,odd) for k in kinds]
        if R.random()<faults:
            n=pick(0,1,len(vs)-1,len(vs)+1,len(vs)+3); vs=(vs+['more']*3)[:n]
        rows.append(delim.join(vs))
    s=nl.join(['first line']+rows)+(nl if rows and R.random()<.8 else '')
    if R.random()<.05 and len(s)>12: i=R.randrange(12,len(s)); i-=s[i-1]=='\r'; ODD.add(name); s=s[:i]+pick('"','""',delim)+s[i:]
    open(f'{w}/{name}','w',newline='').write(s)
def condition(kinds):
    out=[]
    for _ in range(pick(1,1,2,3)):
        i=R.randrange(len(kinds)); v=lambda:text(value(kinds[i])); c=f'c{i}'
        out.append(pick(f'{c} = {v()}',f'{c} = {v()}',f'{c} IN ({v()}, {v()}, {v()})',f'{c} >= {v()}',f'{c} BETWEEN {v()} AND {v()}',f'{c} LIKE {text(pick("D","long","1","2026"))[:-1]}%\'',f'{c} IS NOT NULL',f'{c} IS NULL',f'{c} <> {v()}',f'({c} = {v()} OR {c} IS NULL)'))
    return pick(' AND ',' AND ',' AND ',' OR ').join(out)
def job(i):
    kinds=[pick('key','key','word','number','time') for _ in range(pick(1,2,4,9,40))]; delim=pick(',',',',';','|'); nl=pick('\n','\n','\r\n'); faults=pick(0,0,0,.02,.3); odd=pick(0,0,0,.02,1)
    files=[f'd{i}_{k}.csv' for k in range(pick(1,1,2,7))]
    for f in files: write(f,kinds,delim,nl,faults,odd)
    o=[f"delim='{delim}'",'skip=1','header=false','quote=\'"\'','columns={'+', '.join(f"'c{k}': 'VARCHAR'" for k in range(len(kinds)))+'}','auto_detect=false']
    if faults: o+=R.sample(['ignore_errors=true','null_padding=true'],pick(0,1,2,2))
    if R.random()<.3: o.append("nullstr='NULL'")
    if R.random()<.5: o.append('parallel=false')
    if R.random()<.3: o.append('filename=true')
    f='read_csv(['+', '.join(text(x) for x in files)+'], '+', '.join(o)+')'
    seen=['c%d'%k for k in range(len(kinds)) if R.random()<.7] or ['c0']
    made=[f"try_cast({c} AS DOUBLE)" if kinds[int(c[1:])]=='number' else f"try_cast({c} AS TIMESTAMP)" if kinds[int(c[1:])]=='time' else c for c in seen]
    where=condition(kinds)
    q=[f'SELECT {", ".join(seen)} FROM {f} WHERE {where}',f'SELECT count(*) FROM {f} WHERE {where}']
    t=f't{i}'; q.append((f'CREATE TEMP TABLE {t} AS SELECT {", ".join(m+" AS x"+str(j) for j,m in enumerate(made))} FROM {f} WHERE {where};',f'SELECT {", ".join(f"x{j}" for j in range(len(made)))} FROM {t}'))
    return q
def ours(q):
    made,ask=q if isinstance(q,tuple) else ('',q)
    a=Ours(B,w).run(made+f'SELECT to_json(x)::VARCHAR AS j FROM ({ask}) x')
    if isinstance(a,str): return a
    # The answer to CREATE TABLE comes first: a count, and then the next header.
    return settled(r for r in a[1] if r[0][:1]=='{') if made else a[1]
# iceblood has no zero below 0, see docs/functions.md.
def duck(q):
    made,ask=q if isinstance(q,tuple) else ('',q)
    try:
        if made: con.execute(made)
        return settled(fetched(con.execute(f'''SELECT replace(to_json(x)::VARCHAR, '":-0.0', '":0.0') AS j FROM ({ask}) x''')))
    except Exception as x: return 'ERR '+str(x)[:300].replace('\n',' ')
con.execute("set preserve_insertion_order=true"); qs=[q for i in range(N) for q in job(i)]; os.chdir(w); n=collections.Counter()
with ThreadPoolExecutor(4) as ex:
    for q,o in zip(qs,ex.map(ours,qs)):
        d=duck(q)
        if isinstance(o,str) and isinstance(d,str): n['fail in both']+=1; continue
        if o==d: n['same']+=1; n['rows']+=0 if isinstance(o,str) else len(o); continue
        # DuckDB refuses line ends in quotes there, with several threads.
        if isinstance(d,str) and 'null_padding in conjunction with quoted new lines' in d: n['refused by DuckDB']+=1; continue
        # It reads nothing where conditions contradict each other, so no faulty row either.
        if isinstance(o,str) and d in ([],[['{"count_star()":0}']]): n['not read by DuckDB']+=1; continue
        # After a stray quote the two don't agree on where the next good row starts.
        if ('ignore_errors' in str(q) or isinstance(o,str) or isinstance(d,str)) and any(f in str(q) for f in ODD): n['stray quote']+=1; continue
        n['bad']+=1; print('BAD',str(q)[:1500],'\n   ours',str(o)[:400],'\n   duck',str(d)[:400],flush=True)
print('seed',SEED,dict(n),'files in '+w if n['bad'] else '')
if not n['bad']: shutil.rmtree(w)
sys.exit(1 if n['bad'] else 0)
