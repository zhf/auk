"""SQL scalar, integer width, ordering and saved-program tests without a reference DB."""
import csv
import io
from pathlib import Path
import random
import subprocess
import sys
import tempfile

CLI, RUNTIME = [Path(a).resolve(strict=True) for a in sys.argv[1:]]
DUCK = ("--dialect", "duckdb")
checks = 0


def check(ok, detail):
    global checks
    if not ok:
        raise AssertionError(detail)
    checks += 1


def run(*args, exe=CLI, error=None):
    p = subprocess.run([exe, *map(str, args)], capture_output=True, text=True, timeout=20)
    if error:
        check(p.returncode > 0 and not p.stdout and error in p.stderr,
              (args, p.returncode, p.stdout[:90], p.stderr))
    else:
        check(not p.returncode, (args, p.returncode, p.stderr))
    return p


def query(sql, expected, *opts):
    for flags in ([], ["--no-prune"], ["--spill", "--memory-limit", "512"]):
        p = run("query", "--sql", sql, *opts, *flags)
        check(p.stdout == expected, (sql, expected[:160], p.stdout[:160], p.stderr))


def scalar():
    query("SELECT i, i = NULL, i < 1, EXISTS (SELECT 1 FROM range(2) t(j) WHERE j=i AND j<>1) "
          "FROM range(3) s(i) ORDER BY i", "0,NULL,true,true\n1,NULL,false,false\n2,NULL,false,false\n", *DUCK)
    query("SELECT i::DECIMAL(9,2)=i::DECIMAL(18,2), i::DECIMAL(18,1)=i::DECIMAL(18,3), "
          "i::DECIMAL(35,2)>0 FROM range(2) t(i) ORDER BY i", "true,true,false\ntrue,true,true\n", *DUCK)
    query("SELECT (i%2) AS k, k IN (SELECT j+k FROM range(2) t(j)) "
          "FROM range(10) a(i) GROUP BY k ORDER BY k", "0,true\n1,true\n", *DUCK)
    run("query", *DUCK, "--sql",
        "SELECT i%2 IN (SELECT j+i%3 FROM range(2) t(j)) FROM range(10) a(i) GROUP BY i%2",
        error="Binder Error")
    query("SELECT TIMESTAMP '-8-01-01 00:00:01.5'::VARCHAR, "
          "TIMESTAMP '100000-01-01 00:00:01.5'::VARCHAR",
          "0009-01-01 (BC) 00:00:01.5,100000-01-01 00:00:01.5\n", *DUCK)
    query("SELECT '99999999999999999999999999999999999999'::DECIMAL(38,0),"
          "'-0.00000000000000000000000000000000000001'::DECIMAL(38,38) < 0,"
          "999999999999999999::DECIMAL(18,0)+1",
          "99999999999999999999999999999999999999,true,1000000000000000000\n", *DUCK)
    query("SELECT f(i+1) FROM range(3) t(i) ORDER BY 1", "1\n4\n9\n", *DUCK,
          "--macro", "CREATE MACRO f(x) AS x*x")
    run("query", "--sql", "SELECT f(2)", "--macro", "CREATE MACRO f(x) AS f(x)", error="recursive")
    query("SELECT i+1 AS k FROM range(3) t(i) UNION SELECT i+2 AS l FROM range(3) t(i) "
          "ORDER BY 1-k LIMIT 2.5", "4\n3\n2\n", *DUCK)
    query("SELECT 42", "42\n")
    query("SELECT 1.00/8.00", "0.125\n", *DUCK)
    query("SELECT -170141183460469231731687303715884105728::VARCHAR",
          "-170141183460469231731687303715884105728\n",*DUCK)
    query("SELECT 1 UNION SELECT 1 UNION ALL SELECT 2 ORDER BY 1","1\n2\n")
    query("SELECT 1 UNION ALL SELECT 'a' ORDER BY 1", "1\na\n", *DUCK)
    query("SELECT NULL IS TRUE, NULL IS NOT FALSE, TRUE IS TRUE", "false,true,true\n")
    run("query","--sql","SELECT '"+("a"*16383)+"',''",error="resource limit")
    query("SELECT 42 AS a, a*2 AS b, b-a, 'hi' AS greeting", "a,b,column3,greeting\n42,84,42,hi\n",
          *DUCK, "--header")
    query("SELECT 3 WHERE FALSE", "")
    query("SELECT 3 WHERE NULL", "")
    query("SELECT COUNT(*), COUNT(NULL), MIN(3), MAX(3), SUM(2) WHERE FALSE",
          "0,0,NULL,NULL,NULL\n")
    query("SELECT COUNT(*), COUNT(NULL), SUM(2), AVG(4)", "1,0,2,4\n", *DUCK)
    query("SELECT 2 LIMIT 0", "")
    query("SELECT ?*? WHERE ? LIMIT ?", "21\n", "--bind", "integer:3", "--bind", "7",
          "--bind", "boolean:true", "--bind", "integer:1")
    query("SELECT CASE WHEN FALSE THEN 1/0 ELSE 2 END, COALESCE(NULL, 'é')", "2,é\n")
    query("SELECT 'FROM', 'a''b', 'NULL', '', NULL", "FROM,a'b,\"NULL\",\"\",NULL\n")
    query("SELECT 1 IS DISTINCT FROM NULL, NULL IS NOT DISTINCT FROM NULL, NULL = 2",
          "true,true,NULL\n")
    query("SELECT CAST(1 AS VARCHAR), CAST('2000-02-29' AS DATE), YEAR(TIMESTAMP '1969-12-31T23:59:59Z')",
          "1,2000-02-29,1969\n")
    query("SELECT TIMESTAMP ' 1970-01-01  02:20+04:00 '::DATE, '1.255'::DECIMAL(5,2), "
          "CAST(-1.255 AS DECIMAL(5,2))", "1969-12-31,1.26,-1.26\n", *DUCK)
    query("SELECT -9%2, 2/1, 0 OR 1, 10 == '10'", "-1,2,true,true\n", *DUCK)
    query("SELECT 1/0, 1%0, NULL/0", "NULL,NULL,NULL\n", "--null-on-division-by-zero")
    query("WITH a AS (SELECT 4 AS i UNION ALL SELECT 2) SELECT SUM(i) FROM a", "6\n", *DUCK)
    query("SELECT 9::INTEGER UNION ALL SELECT -10::BIGINT UNION ALL SELECT 12::HUGEINT "
          "ORDER BY 1", "-10\n9\n12\n", *DUCK)
    query("SELECT 1 UNION ALL SELECT NULL ORDER BY 1 DESC", "NULL\n1\n", "--null-order", "first")
    query("SELECT 1 UNION ALL SELECT NULL ORDER BY 1 DESC NULLS LAST", "1\nNULL\n",
          "--null-order", "first")
    query("SELECT 1 ORDER BY 'constant'", "1\n", *DUCK, "--allow-constant-order")
    query("EXPLAIN SELECT 42", "1 SCAN single row\n")
    check(run("--dialect", "duckdb", "query", "--sql", "SELECT 17").stdout == "17\n", "dialect prefix")
    for sql, reason in [
        ("SELECT *", "requires a table"), ("SELECT", "selection list"),
        ("SELECT 1 FROM missing", "Catalog Error"), ("SELECT x", "Binder Error"),
        ("SELECT COUNT(DISTINCT)", "DISTINCT requires"),
        ("SELECT SUM(AVG(1))", "cannot be nested"),
        ("SELECT 1 = 1 = 2", "Chained comparisons"),
        ("SELECT 1 WHERE COUNT(*)=1", "cannot contain aggregates"),
        ("SELECT 1 ORDER BY 'constant'", "non-integer literal"),
        ("SELECT 1/0", "Division by zero"),
        ("SELECT 2147483647 + 1", "Out of Range"),
        ("SELECT 2147483648::INTEGER", "Conversion Error"),
        ("SELECT 'broken'::DATE", "invalid date"),
        ("SELECT 'broken'::TIMESTAMP", "invalid timestamp"),
        ("SELECT 'x'::INTEGER", "Conversion Error"),
        ("SELECT 1; SELECT 2", "Parser Error"),
        ("SELECT 1 AS a UNION ALL SELECT 1,2", "Binder Error"),
        ("WITH a AS (SELECT * FROM a) SELECT * FROM a", "Circular reference"),
    ]:
        run("query", "--sql", sql, *DUCK, error=reason)
    query("SELECT 2147483647 + 1", "2147483648\n")
    run("query", "--sql", "SELECT 1", "--null-order", "foo", error="invalid argument")


def numeric(tmp):
    lo, hi = -(1 << 127), (1 << 127)-1
    query(f"SELECT {lo}, {hi}, {lo}%(-1), {hi}-{hi}", f"{lo},{hi},0,0\n", *DUCK)
    for expression in [f"{hi}+1", f"({lo})-1", f"-({lo})", f"({lo})*(-1)", f"{hi}*2",
                       "2147483647*2", "9223372036854775807+1"]:
        run("query", *DUCK, "--sql", "SELECT "+expression, error="Out of Range")
    for expression in [str(lo-1), str(hi+1), f"({lo})::BIGINT", f"{hi}::INTEGER"]:
        run("query", *DUCK, "--sql", "SELECT "+expression, error="Conversion Error")
    rng = random.Random(177)
    # Compare signed arithmetic and ordering over the entire 128-bit domain.
    for op in ("+", "-", "*", "%"):
        for _ in range(18):
            a = rng.randint(lo, hi)
            b = rng.randint(lo, hi) or 1
            if op == "*" and rng.randrange(2):
                a >>= 65
                b >>= 65
            value = {"+": a+b, "-": a-b, "*": a*b, "%": (abs(a) % abs(b)) * (-1 if a < 0 else 1)}[op]
            sql = f"SELECT ? {op} ?, ? < ?"
            args = ["query", *DUCK, "--sql", sql]
            for v in (a,b,a,b):
                args.extend(["--bind", f"hugeint:{v}"])
            if lo <= value <= hi:
                result = run(*args)
                check(result.stdout == f"{value},{str(a<b).lower()}\n", (sql,a,b,value,result.stdout))
            else:
                run(*args, error="Out of Range")
    raw, packed = tmp/"huge.csv", tmp/"huge.aukpack"
    values = [None, 0, 1, -1, 10, -10, hi, lo, 1 << 64, -(1 << 64)] * 5
    raw.write_text("v\n"+"".join("\n" if x is None else f"{x}\n" for x in values))
    run("pack", "--table", f"t={raw}", "--schema", "t=hugeint", "--output", packed)
    args = ["--table", f"t={packed}"]
    query("SELECT v FROM t ORDER BY v", "".join(f"{v}\n" for v in sorted(v for v in values if v is not None))
          + "NULL\n"*5, *args)
    query("SELECT MIN(v), MAX(v),COUNT(v) FROM t", f"{lo},{hi},45\n", *args)
    query("SELECT v,COUNT(*) FROM t GROUP BY v ORDER BY v", "".join(
        f"{v},5\n" for v in sorted(set(values)-{None})) + "NULL,5\n", *args)
    # Low 64-bit collisions must not become matches on the disk path.
    small = tmp/"small.csv"
    small.write_text("n\n1\n0\n-1\n")
    sql = "SELECT x.n,COUNT(*) FROM x JOIN t ON x.n=t.v GROUP BY x.n ORDER BY 1"
    for flags in ([], ["--spill","--memory-limit","512"]):
        p = run("query", *args, "--table",f"x={small}", "--schema","x=integer","--sql",sql,*flags)
        check(p.stdout == "-1,5\n0,5\n1,5\n", p.stdout)


def plans(tmp):
    table=tmp/"integers.csv"
    table.write_text("i\n9223372036854775807\n1\n-1\n")
    args=["--table",f"t={table}"]
    query("SELECT SUM(i)::BIGINT FROM t","9223372036854775807\n",*DUCK,*args)
    table.write_text("i\n9223372036854775807\n1\n")
    query("SELECT SUM(i) FROM t","9223372036854775808\n",*DUCK,*args)
    run("query",*args,"--sql","SELECT SUM(i) FROM t",error="Out of Range")
    run("query",*DUCK,*args,"--sql","SELECT SUM(i)::BIGINT FROM t",error="Conversion Error")
    for name,sql,opts,params,binds,want in [
        ("scalar","SELECT ?+1 UNION ALL SELECT NULL ORDER BY 1",["--null-order","first"],
         ["--param","hugeint"],["--bind","hugeint:9223372036854775807"],"NULL\n9223372036854775808\n"),
        ("wide","SELECT SUM(i) FROM t",args,[],[],"9223372036854775808\n"),
        ("empty","SELECT 10/0",["--null-on-division-by-zero"],[],[],"NULL\n"),
    ]:
        path=tmp/(name+".plan")
        run("compile",*DUCK,"--sql",sql,*opts,*params,"--output",path)
        for exe in (CLI,RUNTIME):
            v=run("run","--plan",path,*(args if name=="wide" else []),*binds,exe=exe)
            check(v.stdout==want,(name,v.stdout))
            run("run","--plan",path,"--dialect","native",exe=exe,error="invalid argument")


with tempfile.TemporaryDirectory() as folder:
    scalar()
    numeric(Path(folder))
    plans(Path(folder))
print(f"Passed {checks} scalar SQL, integer width and profile compatibility checks.")
