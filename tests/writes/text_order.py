"""text_order.py ICEBLOOD SEED N [first]: writes from CSV, JSON and Avro files, one or many, large or small, compressed or not, wide or not, with UNION ALL and Parquet between them,
into tables, Parquet, CSV and JSON, with 1 to 16 workers and little memory. Every row has to arrive, in the order of the files and rows, as DuckDB finds. Peak memory is shown.
With `first` the first file, or the first branch of a UNION ALL, has most of the rows and is the slowest to read, so that everything after it has to wait, always with little memory."""
import sys,os,random,subprocess,tempfile,duckdb,json,time,resource,glob,collections,fastavro
sys.path.append(os.path.join(os.path.dirname(os.path.abspath(__file__)),'../../apps/fuzz'));import seeds
B,seed,N=os.path.abspath(sys.argv[1]),int(sys.argv[2]),int(sys.argv[3]);R=random.Random(seed);C=R.choice
T=tempfile.TemporaryDirectory(prefix='text-order-');W=T.name;c=duckdb.connect();c.execute("set threads=2;set memory_limit='1GB'");n=collections.Counter();FIRST='first' in sys.argv[4:];worst=0
os.mkdir(f'{W}/t');LAST=0
def table_of(d,counts):
    """An Iceberg table at `d`/t of the Avro files in `d`, which are read only as such."""
    os.makedirs(f'{d}/t/metadata');fields=[('id','long'),('h','int'),('w','string'),('few','string'),('pad','string'),('d','double')]
    es=[seeds.entry(p,'AVRO',k,os.path.getsize(p)) for p,k in zip(sorted(glob.glob(f'{d}/*.avro')),counts)]
    out={'m0.avro':seeds.manifest(es),'version-hint.text':b'1'};out['snap.avro']=seeds.listed([(f'{d}/t/metadata/m0.avro',len(out['m0.avro']),0)])
    out['v1.metadata.json']=seeds.metadata(2,**{'location':f'{d}/t','last-column-id':9,'partition-specs':[{'spec-id':0,'fields':[]}],'schemas':[{'type':'struct','schema-id':0,'fields':[dict(id=i+1,name=a,type=b,required=False) for i,(a,b) in enumerate(fields)]}],
        'snapshots':[{'sequence-number':2,'snapshot-id':1,'timestamp-ms':1700000000000,'summary':{'operation':'append'},'manifest-list':f'{d}/t/metadata/snap.avro','schema-id':0}],
        'properties':{'schema.name-mapping.default':json.dumps([{'field-id':i+1,'names':[a]} for i,(a,_) in enumerate(fields)])}})
    for k,x in out.items(): open(f'{d}/t/metadata/{k}','wb').write(x)
def source(k,late=False):
    """A source whose ids follow those of the one before, in the order of its files: (scan in iceblood, rows)."""
    global LAST
    kind=C(['csv','csv','json','json','avro','avro','parquet']);files=C([1,1,2,7,40,150]);rows=C([200,20000,150000,400000]);wide=C([0,0,40,400])
    if wide==400: rows=min(rows,60000)
    if kind=='avro': rows=min(rows,60000)
    if FIRST: kind=C(['csv','json','csv','json','parquet','avro']);files=C([2,7,40,150]);rows=C([60000,150000] if kind!='avro' else [40000]) if not late else C([20000,60000]);wide=C([40,100,400])
    gz=C(['','','gz','zst']) if kind in('csv','json') else '';d=f'{W}/s{k}';os.mkdir(d);first=LAST+1
    cuts=sorted(R.randrange(rows+1) for _ in range(files-1)) if C([0,1]) else [rows*i//files for i in range(1,files)]
    # Nine tenths in the first file, compressed as one stream.
    if FIRST and not late: a=rows*9//10;cuts=[a+(rows-a)*i//files for i in range(files-1)];gz=C(['gz','zst','']) if kind in('csv','json') else ''
    for f,(a,b) in enumerate(zip([0,*cuts],[*cuts,rows])):
        q=f"""select {first}::bigint+i id, (hash(i)%1000)::int h, case when i%7>0 then 'only '||hash(i) end w, 'x'||(i%50) few, repeat('é"'||chr((65+i%26)::int)||case when i%11=0 then chr(10) else ',' end, {wide}) pad, (i%997)/8.0 d from range({a},{b}) r(i)"""
        p=f"{d}/f{f:04}.{kind}{'.'+gz if gz else ''}"
        if kind=='avro':
            rs=[dict(zip(('id','h','w','few','pad','d'),x)) for x in c.execute(q).fetchall()]
            with open(p,'wb') as o: fastavro.writer(o,dict(type='record',name='r',fields=[dict(name='id',type='long'),dict(name='h',type='int'),dict(name='w',type=['null','string']),dict(name='few',type='string'),dict(name='pad',type='string'),dict(name='d',type='double')]),rs,codec=C(['null','deflate']),sync_interval=C([2000,16000,200000]))
        else: c.execute(f"copy ({q}) to '{p}' (format {kind}{', header' if kind=='csv' else ''}{', compression '+({'gz':'gzip','zst':'zstd'}[gz]) if gz else ''}{', row_group_size 20000' if kind=='parquet' else ''})")
    if kind=='avro': table_of(d,[b-a for a,b in zip([0,*cuts],[*cuts,rows])])
    LAST+=rows
    types="{id:'BIGINT',h:'INTEGER',w:'VARCHAR',few:'VARCHAR',pad:'VARCHAR',d:'DOUBLE'}"
    g=f"'{d}/*'"
    return {'csv':f"read_csv({g},header=true,quote='\"',escape='\"',columns={types})",'json':f"read_json({g},columns={types})",'avro':f"'{d}/t'",'parquet':f"read_parquet({g})"}[kind],first,rows,wide,f'{kind}{gz}x{files}:{rows}w{wide}'
def ice(sql,*o):
    global worst
    p=subprocess.Popen([B,'--no-init','--folder',f'{W}/t',*o,sql],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    err=p.communicate(timeout=170)[1];return p.returncode,err
COLS='id,h,w,few,pad,d'
for i in range(N):
    LAST=0;ss=[source(f'{i}_{k}',k>0) for k in range(C([1,1,1,2,3]))]
    f=C(['','','h<500','h<60','h=7','id%5000<300','id<0'] if not FIRST else ['','','h<800'])
    parts=[f"select {COLS} from {s[0]}"+(f' where {f}' if f else '') for s in ss];q=' union all '.join(parts)
    # What the files hold, from the rule that made them.
    want=' union all '.join(f"""select * from (select {s[1]}::bigint+i id,(hash(i)%1000)::int h,case when i%7>0 then 'only '||hash(i) end w,'x'||(i%50) few,repeat('é"'||chr((65+i%26)::int)||case when i%11=0 then chr(10) else ',' end,{s[3]}) pad,(i%997)/8.0 d from range({s[2]}) r(i))"""+(f' where {f}' if f else '') for s in ss)
    o=['--workers',str(C([1,2,4,4,8,16]))]+C([[],[],['--memory','300'],['--memory','120']]);sink=C(['ctas','ctas','insert','parquet','csv','json','split','merge']);out=f'{W}/o{i}.parquet';t=f't{i}'
    if FIRST: o=['--workers',str(C([4,8,16])),'--memory',C(['60','160','300','500'])];sink=C(['ctas','insert','parquet','csv','csv','json','split'])
    what=f"{i} {sink} {o} {[s[4] for s in ss]} {f}"
    if sink in('parquet','csv','json'):
        x=f'{W}/o{i}.{sink}';st=f"copy ({q}) to '{x}' (format {sink}{', header' if sink=='csv' else ''})"
    elif sink=='split': st=f"copy ({q}) to '{W}/d{i}' (format csv, header, file_size_bytes 2000000)"
    elif sink=='ctas': st=f"create table {t} as {q}"
    elif sink=='merge': st=f"create table {t} as select {COLS} from {ss[0][0]} limit 0; merge into {t} using ({q}) s on {t}.id=s.id when not matched then insert values ({','.join('s.'+x for x in COLS.split(','))})"
    else: st=f"create table {t} as select {COLS} from {ss[0][0]} limit 0; insert into {t} {q}"
    try: code,err=ice(st,*o)
    except subprocess.TimeoutExpired: n['bad']+=1;print('HANGS',what,flush=True);break
    if code:
        if 'memory' in err: n['out of memory']+=1;print('MEMORY',what,err[-160:].strip(),flush=True)
        else: n['bad']+=1;print('FAILS',what,err[-300:],flush=True)
    else:
        if sink in('ctas','insert','merge'): ice(f"copy (select * from {t}) to '{out}'",'--workers','4');files=[out];r='read_parquet({},file_row_number=true)'
        elif sink=='parquet': files=[f'{W}/o{i}.parquet'];r='read_parquet({},file_row_number=true)'
        elif sink=='split': files=sorted(glob.glob(f'{W}/d{i}/*'),key=lambda p:int(''.join(z for z in os.path.basename(p) if z.isdigit()) or 0));r="(select *,row_number() over () file_row_number from read_csv({},header=true,quote='\"',escape='\"',columns={{id:'BIGINT',h:'INTEGER',w:'VARCHAR',few:'VARCHAR',pad:'VARCHAR',d:'DOUBLE'}},parallel=false))"
        elif sink=='csv': files=[x];r="(select *,row_number() over () file_row_number from read_csv({},header=true,quote='\"',escape='\"',columns={{id:'BIGINT',h:'INTEGER',w:'VARCHAR',few:'VARCHAR',pad:'VARCHAR',d:'DOUBLE'}},parallel=false))"
        else: files=[x];r="(select *,row_number() over () file_row_number from read_json({},columns={{id:'BIGINT',h:'INTEGER',w:'VARCHAR',few:'VARCHAR',pad:'VARCHAR',d:'DOUBLE'}}))"
        c.execute('set threads=1');c.execute('create or replace table back(n bigint,id bigint,h int,w varchar,few varchar,pad varchar,d double)');total=0
        for p in files: c.execute(f"insert into back select {total}+file_row_number,{COLS} from {r.format(repr(p))}");total=c.execute('select coalesce(max(n),0)+1 from back').fetchone()[0]
        H=f"count(*),sum(hash(id,h,coalesce(w,'<>'),few,coalesce(pad,''),d::double))"
        a=c.execute(f'select {H} from back').fetchone();b=c.execute(f'select {H} from ({want})').fetchone()
        late=c.execute('select count(*) from (select id,lag(id) over (order by n) b from back) where id<=b').fetchone()[0];c.execute('set threads=2')
        if a!=b: n['bad']+=1;print('ROWS',what,a,b,flush=True)
        elif late and sink!='merge': n['bad']+=1;print('ORDER',what,late,flush=True)
        else: n['same']+=1;n['with rows']+=a[0]>0
    subprocess.run(['rm','-rf',*glob.glob(f'{W}/s{i}_*'),*glob.glob(f'{W}/o{i}.*'),f'{W}/d{i}',f'{W}/t/{t}'])
print(seed,dict(n),'peak MB',resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss//1024);sys.exit(n['bad']>0)
