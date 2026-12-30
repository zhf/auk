"""Catalog and runtime contracts. The expected rows use Python and Decimal."""
import base64
import csv
from decimal import Decimal
import io
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import zlib

AUK, RUNTIME = (Path(x).resolve(strict=True) for x in sys.argv[1:])
checks = 0

def verify(condition, context):
    global checks
    if not condition:
        raise AssertionError(context)
    checks += 1

def run(*args, bad=False, runtime=False, env=None):
    p = subprocess.run([RUNTIME if runtime else AUK, *map(str,args)], capture_output=True,
                       timeout=60, env=env)
    if bad:
        verify(p.returncode > 0 and not p.stdout and p.stderr, (args,p.returncode,p.stdout[:100]))
    else:
        verify(not p.returncode, (args,p.returncode,p.stderr[:300]))
    return p

def query(tables, sql, expected, *extra):
    for mode in ([], ["--no-prune"]):
        p = run("query", *tables, "--sql", sql, *extra, *mode, bad=expected is None)
        if expected is not None:
            rows = list(csv.reader(io.StringIO(p.stdout.decode(), newline="")))
            verify(rows == expected,(sql,rows[:6],expected[:6]))
    return p

def schema(tmp):
    src = tmp/"arbitrary names.csv"
    src.write_text('Id,"order value",region,closed,day\n1,4.25,"a,b",true,2024-02-29\n'
                   '2,-1.50,猫,false,1970-01-01\n3,,猫,,\n4,2.50,"",true,2026-01-01\n')
    t = ["--table",f"orders={src}","--schema","orders=bigint,decimal(8,2),text,boolean,date"]
    query(t, 'SELECT "order value", region FROM orders ORDER BY day DESC NULLS FIRST',
          [["NULL","猫"],["2.50",""],["4.25","a,b"],["-1.50","猫"]])
    query(t, 'SELECT id, "order value"*2+0.50 AS money FROM orders WHERE closed=? ORDER BY money DESC',
          [["1","9.00"],["4","5.50"]],"--bind","boolean:true")
    query(t,'SELECT COUNT(*) FROM orders WHERE closed=?',[["0"]],"--null","boolean")
    query(t,'SELECT id FROM orders WHERE "order value" < ? AND region=?',[["2"]],
          "--bind","decimal(9,2):0.00","--bind","text:猫")
    query(t,'SELECT id FROM orders WHERE day>=? ORDER BY id',[["1"],["4"]],"--bind","date:2024-02-29")
    query(t,'SELECT SUM("order value"), MIN(region),MAX(day),COUNT(*),COUNT(closed) FROM orders',
          [["5.25","","2026-01-01","4","3"]])
    query(t,'SELECT CASE WHEN closed THEN 1.25 ELSE 0.00 END, COALESCE("order value",0.00) FROM orders WHERE id=3',
          [["0.00","0.00"]])
    query(t,'SELECT CAST(9 AS DECIMAL(5,2))/2 FROM orders LIMIT 1',[["4.50"]])
    query(t,'SELECT id FROM orders ORDER BY id%2,id',[["2"],["4"],["1"],["3"]])
    query(t,'SELECT DISTINCT region FROM orders ORDER BY region',[[""],["a,b"],["猫"]])
    query(t,'WITH a AS (SELECT id, region FROM orders WHERE closed), b AS (SELECT region FROM a WHERE id=1) '
          'SELECT region FROM b UNION ALL SELECT region FROM a ORDER BY region DESC LIMIT 2',
          [["a,b"],["a,b"]],"--memory-limit",128,"--spill")
    q='SELECT region, COUNT(*) AS n FROM orders GROUP BY region HAVING COUNT(*)>=? ORDER BY n DESC,region'
    query(t,q,[["猫","2"]],"--bind",2)
    info=run("query",*t,"--sql","EXPLAIN "+q,"--bind",2)
    verify(all(x in info.stdout for x in (b"SCAN orders",b"GROUP BY",b"HAVING",b"SORT")),info.stdout)
    for sql in ('SELECT x FROM orders','SELECT 1 FROM nope','SELECT region, COUNT(*) FROM orders',
                'SELECT SUM(region) FROM orders','SELECT SUM(MAX(id)) FROM orders',
                'SELECT day+1 FROM orders','SELECT 1/0 FROM orders',
                'SELECT id FROM orders UNION ALL SELECT region FROM orders',
                'SELECT CAST(100.00 AS DECIMAL(4,2)) FROM orders',
                'SELECT CAST(1 AS DECIMAL(6,2))/3 FROM orders','SELECT 9223372036854775807+1 FROM orders',
                'SELECT id FROM orders WHERE closed=1','SELECT id FROM orders ORDER BY 99',
                'SELECT id FROM orders WHERE COUNT(*)>0','SELECT DISTINCT id FROM orders ORDER BY region',
                'WITH a AS (SELECT * FROM a) SELECT * FROM a','SELECT id FROM orders; SELECT * FROM orders'):
        query(t,sql,None)
    query(t,'SELECT id FROM orders WHERE day=?',None,"--bind","text:2024-02-29")
    query(t,'SELECT id FROM orders WHERE region=?',None)
    query(t,'SELECT * FROM orders',None,"--memory-limit",32,"--spill")
    run("query",*t,"--table",f"orders={src}","--sql","SELECT * FROM orders",bad=True)
    csv_bad=tmp/"bad.csv"
    for data in [b"col,COL\n1,2\n",b'a,b\n1,"\xc0\x80"\n',b'a,b\n1,"open',b'a,b\n1,a\n2,c,d\n']:
        csv_bad.write_bytes(data)
        query(["--table",f"t={csv_bad}","--schema","t=bigint,text"],"SELECT COUNT(*) FROM t",None)
    # Invalid bytes in any lane of a borrowed word must not bypass the
    # general reader's diagnostics, even in an unselected field.
    table = ["--table",f"t={csv_bad}","--schema","t=bigint,text,decimal(6,2),date"]
    for lane in range(8):
        csv_bad.write_bytes(b"id,label,v,d\n1,abcdefgh" + b"x"*lane +
                            (b"\0" if lane%2 else b"\xc0") + b"abcdefghi,1.0,2000-02-29\n")
        query(table, "SELECT id FROM t", None)
    csv_bad.write_text('id,label,v,d\n-9223372036854775808,"",00000001.2,2000-02-29\n'
                       '9223372036854775807,"東京,西",-9999.99,1900-03-01\n')
    query(table, "SELECT * FROM t", [["-9223372036854775808","","1.20","2000-02-29"],
                                     ["9223372036854775807","東京,西","-9999.99","1900-03-01"]])
    for row in ["1,valid,10000.00,2020-01-01", "1,valid,1.001,2020-01-01",
                "1,valid,1,1900-02-29", "9223372036854775808,valid,1,2020-01-01"]:
        csv_bad.write_text("id,label,v,d\n"+row+"\n2,following row,1,2000-01-01\n")
        query(table, "SELECT id FROM t", None)
    return t,src

def mutated_program(plan):
    # Exercise the instruction validator even with a recomputed checksum.
    image=bytearray(plan.read_bytes())
    data=bytearray()
    i=24
    while i<len(image):
        tag=image[i]
        i+=1
        n=1+(tag&127)
        if tag&128:
            data.extend(bytes(n))
        else:
            data.extend(image[i:i+n])
            i+=n
    struct.pack_into("<I",data,12,0xffffffff)
    out=image[:24]
    struct.pack_into("<I",out,16,zlib.crc32(data))
    for i in range(0,len(data),128):
        part=data[i:i+128]
        out.append(len(part)-1)
        out.extend(part)
    return out

def persistence(tmp,t,src):
    plan=tmp/"q.plan"
    packed=tmp/"data.aukpack"
    sql='SELECT region, SUM("order value") AS cost FROM orders WHERE day>=? GROUP BY region ORDER BY cost'
    run("compile",*t,"--sql",sql,"--param","date","--output",plan)
    run("compile",*t,"--sql",sql,"--param","date","--output",plan,bad=True)
    verify(plan.stat().st_size<10000 and sql.encode() not in plan.read_bytes(),"plan contains SQL or unused capacity")
    run("pack",*t,"--output",packed)
    run("pack",*t,"--output",packed,bad=True)
    table=["--table",f"orders={packed}"]
    for bound in ["1970-01-01","2024-02-29","9999-01-01"]:
        params=["--bind","date:"+bound]
        ref=run("query",*t,"--sql",sql,*params).stdout
        for flags in [[],["--spill","--memory-limit","256"]]:
            for rt in (False,True):
                actual=run("run",*table,"--plan",plan,*params,*flags,runtime=rt)
                verify(actual.stdout==ref,(bound,actual.stdout,ref))
    run("query",*table,"--sql",sql,"--bind","date:2000-01-01",runtime=True,bad=True)
    run("run",*t,"--plan",plan,"--bind","text:2024-02-29",bad=True)
    original=src.read_text()
    with src.open("a") as f:
        print("9,1.00,extra,true,2030-01-01",file=f)
    out=run("run",*t,"--plan",plan,"--bind","date:2028-01-01",runtime=True)
    verify(out.stdout==b"extra,1.00\n",out.stdout)
    src.write_text(original.replace("region","district"))
    run("run",*t,"--plan",plan,"--bind","date:2028-01-01",bad=True)
    src.write_text(original)
    for path in [plan,packed]:
        old=path.read_bytes()
        cases=[old[:-1],old+b"!",old[:7],old[:25]+bytes([old[25]^1])+old[26:],
               old[:-1]+bytes([old[-1]^1])]
        if path==plan:
            cases.append(mutated_program(plan))
        for data in cases:
            path.write_bytes(data)
            run("run",*table,"--plan",plan,"--bind","date:1970-01-01",bad=True,runtime=True)
        path.write_bytes(old)

def external(tmp):
    left,right=tmp/"l.csv",tmp/"r.csv"
    rng=random.Random(710204)
    vals=[[i,rng.choice(["abc","猫","xyz","東京","",None]),rng.randint(-500,500)] for i in range(2103)]
    with left.open("w") as f:
        w=csv.writer(f)
        w.writerow(["id","tag","fee"])
        for i,tag,fee in vals:
            # csv.writer emits an unquoted empty cell for both values.
            w.writerow([i,tag,format(Decimal(fee)/100,".2f")])
    right.write_text('code,label\nabc,London\n猫,上海\n東京,"A,B"\nabc,"a""b"\n,unused\n')
    t=["--table",f"a={left}","--schema","a=bigint,text,decimal(9,2)",
       "--table",f"b={right}","--schema","b=text,text"]
    lookup={"abc":["London",'a"b'],"猫":["上海"],"東京":["A,B"]}
    pairs=[(i,label,fee)for i,tag,fee in vals for label in lookup.get(tag,["?"])]
    base=" FROM a LEFT JOIN b ON b.code=a.tag"
    expected=[[str(i),name,f"{Decimal(fee)/100:.2f}"] for i,name,fee in sorted(pairs,key=lambda row:(-row[2],row[1],row[0]))]
    sql="SELECT a.id,COALESCE(b.label,'?') AS name,a.fee"+base+" ORDER BY fee DESC,name,id"
    query(t,sql,expected)
    query(t,sql,None,"--memory-limit",1024)
    flags=["--memory-limit",1024,"--spill","--stats"]
    p=query(t,sql,expected,*flags)
    counters=dict(pair.split("=") for pair in p.stderr.decode().split())
    verify(0<int(counters["peak_bytes"])<=1024 and int(counters["spill_runs"])>50 and
           int(counters["join_bytes"])>0,counters)
    sums={}
    for _,label,fee in pairs:
        sums[label]=sums.get(label,0)+fee
    query(t,"SELECT COALESCE(label,'?') AS name,SUM(fee)"+base+" GROUP BY label ORDER BY name",
          [[k,format(Decimal(v)/100,".2f")] for k,v in sorted(sums.items())],*flags)
    query(t,"SELECT DISTINCT fee FROM a ORDER BY fee",[[format(Decimal(fee)/100,".2f")] for fee in sorted({x[2] for x in vals})],*flags)
    run("query",*t,"--sql",sql,*flags,bad=True,env=dict(os.environ,TMPDIR=str(tmp/"absent")))
    native=tmp/"native.auk"
    run("create",native,"--input","examples/events.csv")
    query(["--table",f"s={native}"],"SELECT SUM(amount) FROM s WHERE event_id>=? AND event_id<?",
          [["117"]],"--bind",3,"--bind",7)
    for n in (3,9):
        bounds=tmp/"bounds.csv"
        bounds.write_text("k,a\n1,9223372036854775807\n2,1\n3,-1\n")
        query(["--table",f"t={bounds}"],"SELECT SUM(a) FROM t WHERE k<=?",[[str(2**63-1)]],"--bind",n)

def native_segments(tmp):
    # A partial first block forces the next physical segment to cross logical
    # block boundaries. A later failure must never publish a partial result.
    src=tmp/"words.csv"
    db=tmp/"words.auk"
    src.write_text('event_id,amount\n0,first\n1,猫\n2,\n')
    run("create",db,"--input",src,"--amount-type","text")
    with src.open("w") as f:
        f.write("event_id,amount\n")
        for i in range(33001):
            print(i+3, "London" if i%2 else "東京",sep=",",file=f)
    run("append",db,"--input",src)
    tables=["--table",f"words={db}"]
    sql="SELECT COUNT(*),COUNT(amount),MIN(amount),MAX(amount) FROM words"
    query(tables,sql,[["33004","33003","London","猫"]],"--memory-limit",256)
    part=run("query",*tables,"--sql","SELECT COUNT(*) FROM words WHERE event_id>=3 AND event_id<7","--stats")
    verify(part.stdout==b"4\n" and b"skipped=3" in part.stderr,part.stderr)
    pack=tmp/"converted.aukpack"
    run("pack",*tables,"--output",pack)
    query(["--table",f"words={pack}"],sql,[["33004","33003","London","猫"]])
    original=db.read_bytes()
    broken=bytearray(original)
    manifest=struct.unpack_from("<Q",original,4096+24)[0]
    offset=struct.unpack_from("<Q",original,manifest+48+40)[0]
    broken[offset]^=1
    db.write_bytes(broken)
    res=run("query",*tables,"--sql",sql)
    verify(res.stdout=="3,2,first,猫\n".encode() and b"recovered=1" in res.stderr,res)
    shared=struct.unpack_from("<Q",original,manifest+48)[0]
    broken[shared]^=1
    db.write_bytes(broken)
    query(tables,sql,None)
    # A record larger than a merge read window exercises partial headers and payloads.
    long="x"*12000
    src.write_text("k,v\n"+''.join(f"{i},{long}{i}\n" for i in range(11)))
    query(["--table",f"t={src}","--schema","t=bigint,text"],
          "SELECT k,v FROM t ORDER BY k DESC",[[str(i),long+str(i)] for i in reversed(range(11))],
          "--spill","--memory-limit",13000)


# Frozen format-1 program and AUK_PK01 file with independent cross-platform
# payloads. The signatures and checksums are fixed before the test runs.
def compatibility(root):
    data=root/"fixture.aukpack"
    plan=root/"fixture.plan"
    data.write_bytes(zlib.decompress(base64.b64decode(
        b"eJxzDPWOD/A2MGRjgABWIM4vSkktis9MYSAfFJfkF6VSoB8ICnISk1MpcAML0IiizGRKXMHGw1Sal1lSTIERo2AUjIJR"
        b"MApGwSiAAKnpds8SgPS2IxVXYGKMaGrQ+c/8UfneLKh8JjT1IPMFODvtGHHIo/NfoJl/hxW/e0DmJzT3acPMYUaTR1ev"
        b"GIDKD0LTgOYdsPlXXpyyYcYhj26fEpr5c9EUYAufC4uaymDmonkXQ70ymvnIAORXdizmn10scAxmLhuaPHr43EILfwU0"
        b"96P7FwDPxibC"
    )))
    plan.write_bytes(zlib.decompress(base64.b64decode(
        b"eJxzDPWOD/Bx9GNkYGCYUMXIkM5gdkQCyGZgbIIi9i6W4sSc1OJdDKxN7PlFKalF8Zkpu1iKS/KLUveyFuQkJqem7GRg"
        b"aWQpKMpMTt3FzsbDVJqXWVL8fxSgglcMLPfAYdrAwNHAwP6/h4HlfwNQgC05P6c0N89wBxObENNAO3IogR8MzF0MjG1M"
        b"wBTXwMACZE5jYG8ABS9TEygoexgkGxiYW0BMoBBIJQNLHwMzmORvYGBtYGBrYhhiAX4LAAH+GeQ="
    )))
    args=["--table",f"sales={data}","--plan",plan,"--bind","date:2026-01-01"]
    for rt in (False,True):
        verify(run("run",*args,runtime=rt).stdout==b"89.48\n","frozen preview file")

with tempfile.TemporaryDirectory() as d:
    root=Path(d)
    compatibility(root)
    native_segments(root)
    args,path=schema(root)
    persistence(root,args,path)
    external(root)
print(f"Passed {checks} catalog, runtime and external sort checks.")
