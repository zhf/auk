"""M18 catalog SQL with deterministic Python references for all execution modes."""
import base64
import zlib
import csv
import io
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile

CLI, RUNTIME = [Path(x).resolve(strict=True) for x in sys.argv[1:]]
checks = 0
spill = ["--spill", "--memory-limit", "1024", "--stats"]


def check(ok, detail):
    global checks
    if not ok:
        raise AssertionError(detail)
    checks += 1


def run(*args, error=None, exe=CLI, **kwargs):
    p = subprocess.run([exe, *map(str, args)], capture_output=True, text=True, timeout=45, **kwargs)
    if error:
        check(p.returncode > 0 and not p.stdout and error in p.stderr, (args, p.returncode, p.stdout[:80], p.stderr))
    else:
        check(not p.returncode, (args, p.returncode, p.stderr))
    return p


def render(value):
    if isinstance(value, bool):
        return str(value).lower()
    return "NULL" if value is None else str(value)


def result(p, expected, sql):
    rows = list(csv.reader(io.StringIO(p.stdout, newline="")))
    wanted = [[render(v) for v in row] for row in expected]
    check(rows == wanted, (sql, len(rows), len(wanted), next(
        ((i, a, b) for i, (a, b) in enumerate(zip(rows, wanted)) if a != b), None)))


def query(sql, expected, *args, spilled=False):
    for opts in ([], ["--no-prune"], spill):
        p = run("query", "--sql", sql, *args, *opts)
        result(p, expected, sql)
    if spilled:
        stats = dict(x.split("=") for x in p.stderr.split())
        check(int(stats["spill_runs"]) > 1 and int(stats["peak_bytes"]) <= 1024, p.stderr)


def nested(tmp):
    t = " FROM (VALUES (1,10),(2,20),(3,NULL),(4,10)) AS orders(id,price)"
    query("SELECT x.id, x.v" +
          " FROM (SELECT id,price+1 AS n" + t + ") x(id,v) ORDER BY x.id",
          [(1,11),(2,21),(3,None),(4,11)])
    query("WITH q(z) AS (SELECT 7) SELECT (WITH q AS (SELECT 9 AS n) SELECT n FROM q), z FROM q", [(9,7)])
    query("SELECT id, (SELECT price + 1), EXISTS (SELECT 1 WHERE price IS NULL)" + t + " ORDER BY id",
          [(1,11,False),(2,21,False),(3,None,True),(4,11,False)])
    query("SELECT id,price IN (SELECT 10 UNION ALL SELECT NULL),"
          " price NOT IN (SELECT 11 WHERE FALSE)" + t + " ORDER BY id",
          [(1,True,True),(2,None,True),(3,None,True),(4,True,True)])
    query("SELECT NULL IN (SELECT 1 WHERE FALSE), NULL NOT IN (SELECT 1),"
          " EXISTS (SELECT 2 WHERE FALSE), (SELECT 'abc' WHERE FALSE)",
          [(False,None,False,None)])
    query("SELECT (SELECT 'cat'), (SELECT 'dog'), (SELECT 'cat') = 'cat'", [("cat","dog",True)])
    query("SELECT id" + t + " WHERE price >= (SELECT AVG(p) FROM (VALUES (5),(25)) t(p))", [(2,)])
    query("SELECT id" + t + " ORDER BY id LIMIT (SELECT ?) OFFSET (SELECT ?)", [(2,),(3,)],
          "--bind","2","--bind","1")
    query("SELECT id"+t+" ORDER BY id LIMIT (SELECT NULL) OFFSET 2", [(3,),(4,)])
    query("SELECT id"+t+" ORDER BY id OFFSET 1", [(2,),(3,),(4,)])
    query("SELECT DISTINCT price"+t+" ORDER BY 1 LIMIT 1 OFFSET 1", [(20,)])
    query("SELECT a.k,b.total FROM (SELECT 1,2) a(k,v) LEFT JOIN "
          "(SELECT 1 AS k, SUM(x) AS total FROM (VALUES (5),(6)) v(x)) b ON a.k=b.k", [(1,11)])
    query("SELECT (SELECT ?+?) + (SELECT ?) AS v FROM (SELECT ?) t(x) WHERE x=?",
          [(12,)], "--bind","3","--bind","4","--bind","5","--bind","2","--bind","2")
    query("SELECT CASE WHEN TRUE THEN 4 ELSE (SELECT 1/0) END, "
          "COALESCE(5,(SELECT id FROM (VALUES (1),(2)) q(id)))", [(4,5)])
    query("SELECT (SELECT 'abc') AS k,COUNT(*) FROM (VALUES (1),(2)) t(x) GROUP BY k,k",
          [("abc",2)])
    query("SELECT (SELECT t.x) AS k,COUNT(*) FROM (VALUES ('a'),('b'),('a')) t(x) "
          "GROUP BY 1,1 ORDER BY k",[("a",2),("b",1)])
    many=",".join(f"({i}, {i%4})" for i in range(64))
    query(f"SELECT COUNT(*),SUM(i),COUNT(DISTINCT k) FROM (VALUES {many}) t(i,k)",
          [(64,sum(range(64)),4)],spilled=True)
    query("SELECT x FROM (VALUES (NULL),(NULL),('cat')) t(x) ORDER BY x", [("cat",),(None,),(None,)])
    table = tmp/"groups.csv"
    table.write_text("k,v,s\n1,4,one\n1,4,two\n1,6,three\n2,8,四\n2,,\n3,,\n,50,end\n")
    tables = ["--table",f"a={table}","--schema","a=bigint,bigint,text"]
    query("SELECT x.s,(SELECT MAX(s) FROM a y WHERE y.k=x.k) FROM a x WHERE x.s IS NOT NULL ORDER BY x.s",
          [("end",None),("one","two"),("three","two"),("two","two"),("四","四")],*tables)
    query("SELECT k, SUM(v) FROM a x GROUP BY k HAVING SUM(v) = "
          "(SELECT SUM(v) FROM a y WHERE x.k=y.k) ORDER BY k",[(1,14),(2,8)],*tables)
    query("SELECT x.k FROM a x WHERE NOT EXISTS (SELECT 1 FROM a y WHERE x.k=y.k AND y.v>5) ORDER BY 1",
          [(3,),(None,)],*tables)
    query("SELECT x.s FROM a x WHERE x.v IN (SELECT y.v FROM a y WHERE x.k=y.k AND y.v<6) ORDER BY 1",
          [("one",),("two",)],*tables)
    query("SELECT s FROM a WHERE k=(SELECT MAX(k) FROM a) AND s IS NOT NULL",[],*tables)
    query("SELECT COUNT(DISTINCT k),SUM(DISTINCT v),AVG(DISTINCT v),COUNT(DISTINCT s),MIN(DISTINCT s),MAX(DISTINCT v) FROM a",
          [(3,68,17,5,"end",50)],*tables)
    query("SELECT COUNT(DISTINCT s),SUM(DISTINCT k),AVG(DISTINCT v) FROM a WHERE FALSE",[(0,None,None)],*tables)
    query("SELECT k%2 AS bucket, COUNT(DISTINCT v) AS n FROM a GROUP BY bucket HAVING n>0 ORDER BY bucket",
          [(0,1),(1,2),(None,1)],*tables)
    query("SELECT k%2 AS mod_key,COUNT(*) FROM a GROUP BY 1 ORDER BY mod_key",
          [(0,2),(1,4),(None,1)],*tables)
    query("SELECT (k%2)+1,COUNT(*) FROM a GROUP BY k%2 ORDER BY 1",[(1,2),(2,4),(None,1)],*tables)
    query("SELECT COALESCE(s,'?'),COUNT(*) FROM a GROUP BY COALESCE(s,'?') ORDER BY 1",
          [("?",2),("end",1),("one",1),("three",1),("two",1),("四",1)],*tables)
    for sql, reason in [
        ("SELECT (SELECT k,v FROM a)", "Binder Error"),
        ("SELECT (SELECT k FROM a)", "More than one row"),
        ("SELECT k FROM a LIMIT (SELECT -2)", "out of range"),
        ("SELECT k FROM a OFFSET (SELECT 'bad')", "Could not convert"),
        ("SELECT k FROM a WHERE k IN (SELECT k,v FROM a)", "Binder Error"),
        ("SELECT k FROM a WHERE k IN (SELECT s FROM a)", "Binder Error"),
        ("SELECT k FROM a GROUP BY k%2", "Binder Error"),
        ("SELECT v, COUNT(*) FROM a GROUP BY k%2", "Binder Error"),
        ("SELECT k+1 FROM a GROUP BY k+2", "Binder Error"),
        ("SELECT k, (SELECT x.v) FROM a x GROUP BY k", "Binder Error"),
        ("SELECT COUNT(DISTINCT *) FROM a","Binder Error"),
        ("SELECT SUM(DISTINCT COUNT(*)) FROM a","Binder Error"),
        ("SELECT COUNT(*) FROM (SELECT k FROM a) q(k,v)", "Binder Error"),
        ("SELECT k FROM a GROUP BY 0", "Binder Error"),
        ("SELECT k FROM a GROUP BY SUM(k)", "Binder Error"),
        ("SELECT COUNT(*) FROM a GROUP BY 1", "Binder Error"),
        ("SELECT row_number() FROM a", "requires OVER"),
        ("SELECT SUM(v) OVER (ORDER BY k ROWS -2 PRECEDING) FROM a","Parser Error"),
        ("SELECT SUM(DISTINCT v) OVER () FROM a","Binder Error"),
        ("SELECT k FROM a WHERE RANK() OVER ()=1","Binder Error"),
        ("SELECT ROW_NUMBER() OVER (ORDER BY v) FROM a GROUP BY k", "Binder Error"),
        ("SELECT k FROM a QUALIFY k=1","Binder Error"),
        ("SELECT COUNT(*) OVER (ORDER BY COUNT(*) OVER ()) FROM a","Binder Error"),
    ]:
        for mode in ([],spill):
            run("query",*tables,"--sql",sql,*mode,error=reason)


def analytic(tmp):
    rng=random.Random(18023)
    raw=[(i,None if i%13==0 else i%7, rng.choice([None,-7,0,0,3,6,11]), rng.choice(["猫","red","a,b","xyz"]))
         for i in range(411)]
    path=tmp/"events.csv"
    with path.open("w") as f:
        w=csv.writer(f)
        w.writerow(["id","k","v","tag"])
        w.writerows(raw)
    tables=["--table",f"sales={path}","--schema","sales=bigint,bigint,bigint,text"]
    per={}
    for item in raw:
        per.setdefault(item[1],[]).append(item)
    expected=[]
    sums=[]
    for k,group in per.items():
        ordered=sorted(group,key=lambda r:(r[2] is None,r[2]))
        dense=0
        total=0
        for i,(idx,_,v,tag) in enumerate(ordered):
            if i==0 or v!=ordered[i-1][2]:
                rank=i+1
                dense+=1
            total+=v or 0
            peers=sum(row[2] or 0 for row in ordered if v is None or row[2] is not None and row[2]<=v)
            rolling=[x[2] for x in ordered[max(0,i-2):i+2] if x[2] is not None]
            lag=ordered[i-2][3] if i>=2 else None
            lead=ordered[i+1][3] if i+1<len(ordered) else None
            expected.append((idx,i+1,rank,dense,lag,lead,total,peers,sum(rolling) if rolling else None,
                             len(group),min(row[3] for row in group)))
        unique=set(x[2] for x in group if x[2] is not None)
        sums.append((k,len(unique),sum(unique),len(set(x[3] for x in group))))
    expected.sort()
    spec="PARTITION BY k ORDER BY v NULLS LAST"
    sql=(f"SELECT id,ROW_NUMBER() OVER ({spec}),RANK() OVER ({spec}),DENSE_RANK() OVER ({spec}),"
         f"LAG(tag,2) OVER ({spec}),LEAD(tag) OVER ({spec}),"
         f"SUM(v) OVER ({spec} ROWS UNBOUNDED PRECEDING),SUM(v) OVER ({spec}),"
         f"SUM(v) OVER ({spec} ROWS BETWEEN 2 PRECEDING AND 1 FOLLOWING),"
         "COUNT(*) OVER (PARTITION BY k),MIN(tag) OVER (PARTITION BY k) FROM sales")
    query(sql,expected,*tables,spilled=True)
    query("SELECT k,COUNT(DISTINCT v),SUM(DISTINCT v),COUNT(DISTINCT tag) FROM sales GROUP BY k ORDER BY k",
          sorted(sums,key=lambda row:(row[0] is None,row[0])),*tables,spilled=True)
    query("SELECT id, ROW_NUMBER() OVER (PARTITION BY k ORDER BY id DESC) AS rn "
          "FROM sales QUALIFY rn<=2 ORDER BY id",
          sorted((row[0],n+1) for group in per.values() for n,row in enumerate(group[::-1][:2])),*tables)
    query("SELECT id, COUNT(*) OVER (PARTITION BY k%2), SUM(v) OVER () FROM sales WHERE FALSE",[],*tables)
    query("SELECT id, ROW_NUMBER() OVER(ORDER BY id DESC),ROW_NUMBER() OVER(ORDER BY id),"
          "LAG(tag,0) OVER(ORDER BY id) FROM sales ORDER BY id LIMIT 8 OFFSET 2",
          [(i,len(raw)-i,i+1,raw[i][3]) for i in range(2,10)],*tables,spilled=True)
    plan=tmp/"window.plan"
    run("compile",*tables,"--sql",sql,"--output",plan)
    for exe in (CLI,RUNTIME):
        result(run("run",*tables,"--plan",plan,*spill,exe=exe),expected,sql)
    run("query",*tables,"--sql",sql,"--memory-limit",512,error="resource limit")
    run("query",*tables,"--sql",sql,*spill,error="temporary",env=dict(os.environ,TMPDIR=str(tmp/"missing")))


with tempfile.TemporaryDirectory() as d:
    root=Path(d)
    # Format-2 fixture with the Auk signature and a frozen DuckDB-profile payload including
    # a BIGINT parameter, UNION ALL, MIN and a widening integer SUM.
    frozen=root/"v2.plan"
    frozen.write_bytes(zlib.decompress(base64.b64decode(
        b"eJxzDPWOD/Bx9GNiYGCYUcXI0ObHWSUBZDczsDQxMDYxsP0fBZhgHQNjAwPT/z4Gxv8NoFAqQ1fwiIGpgYEZqIAJrIAt"
        b"OT+nNDfPcAcDO7rKeQwKDQyKQMVA1AE0738bVgPvMSg1gdSwA81kaWBg+8fAhGQqRyOUbUQrHw9m0MnA3MXA2MXA1MbA"
        b"DoySaQySwLBsYeAAs6UaGFgH2oGkgR8MjG0AfUQTFw=="
    )))
    for exe in (CLI,RUNTIME):
        p=run("run","--plan",frozen,"--bind",2**63-1,exe=exe)
        check(p.stdout=="9223372036854775808,1\n",p.stdout)
    nested(root)
    analytic(root)
print(f"Passed {checks} subquery, grouping, distinct and window checks.")
