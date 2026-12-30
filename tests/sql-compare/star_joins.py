# star_joins.py BIN SEED N: `*` and `t.*` with EXCLUDE, REPLACE and RENAME of columns named with their table, over chains of two to four
# tables joined with USING, NATURAL or CROSS, inner, outer, semi and anti. Column names and rows are compared with DuckDB. Queries
# that only one of them refuses are counted, not errors: DuckDB ignores a RENAME of a column that isn't there. Needs duckdb.
import duckdb,subprocess,sys,random,tempfile,csv,io
B,seed,N=sys.argv[1],int(sys.argv[2]),int(sys.argv[3]);R=random.Random(seed)
D=tempfile.mkdtemp();T={"t":"abc","u":"abd","v":"bcd"}
S="".join(f"create table {n}({', '.join(c+' int' for c in cs)});insert into {n} values "+",".join("("+",".join(str(R.randint(0,3)) for _ in cs)+")" for _ in range(4))+";" for n,cs in T.items())
c=duckdb.connect();c.execute(S)
p=subprocess.run([B,"--no-init","--folder",D,S],capture_output=True,text=True);assert p.returncode==0,p.stderr
bad=both=one=0
for i in range(N):
    n=R.randint(2,4);al=["x","y","z","w"][:n];tb=[R.choice("tuv") for _ in al]
    f=f"{tb[0]} x"
    for k in range(1,n):
        j=R.choice(["join","left join","right join","full join","semi join","anti join"])
        common=[q for q in T[tb[k]] if any(q in T[t] for t in tb[:k])]
        if R.random()<.15:f+=f" cross join {tb[k]} {al[k]}"
        elif R.random()<.15:f+=f" natural {j} {tb[k]} {al[k]}"
        else:f+=f" {j} {tb[k]} {al[k]} using ({', '.join(R.sample(common,R.randint(1,len(common))))})"
    name=lambda:R.choice(al)+"."+R.choice("abcd") if R.random()<.8 else R.choice("abcd")
    star="*" if R.random()<.65 else R.choice(al)+".*"
    if R.random()<.7: star+=f" exclude ({', '.join({name() for _ in range(R.randint(1,2))})})"
    if R.random()<.2: star+=f" replace (7 as {R.choice('abcd')})"
    if R.random()<.35: star+=f" rename ({name()} as r)"
    q=f"select {star} from {f}"
    try:
        r=c.execute(q);want=([x[0] for x in r.description],sorted([ "NULL" if v is None else str(v) for v in l] for l in r.fetchall()))
    except duckdb.Error as e:want=str(e).split("\n")[0]
    p=subprocess.run([B,"--no-init","--folder",D,q],capture_output=True,text=True)
    if p.returncode==0:
        l=list(csv.reader(io.StringIO(p.stdout)));got=(l[0],sorted(l[1:]))
    else:got=p.stderr.strip().split("\n")[0]
    if isinstance(want,str) and isinstance(got,str):both+=1;continue
    if want!=got:
        kind="BAD" if isinstance(want,tuple) and isinstance(got,tuple) else "ONE"
        bad+=kind=="BAD";one+=kind=="ONE"
        if kind=="BAD": print(kind,q,"\n   duck",want if isinstance(want,str) else (want[0],len(want[1])),"\n   ours",got if isinstance(got,str) else (got[0],len(got[1])))
print(f"{N} queries, {both} refused by both, {bad} wrong, {one} refused by one")
sys.exit(1 if bad else 0)
