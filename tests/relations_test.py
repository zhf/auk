"""General SQL features used by the analytical workload. Offline, with saved plans."""

from pathlib import Path
import subprocess
import sys
import tempfile

cli, runtime = map(Path, sys.argv[1:])
checks = 0


def run(exe, *args, error=None):
    global checks
    p = subprocess.run([exe, *map(str, args)], text=True, capture_output=True, timeout=30)
    if error:
        assert p.returncode and not p.stdout and error in p.stderr, (args, p)
    else:
        assert p.returncode == 0, (args, p.stderr)
    checks += 1
    return p.stdout


def query(sql, output, *args):
    global checks
    plan = root / "query.plan"
    plan.unlink(missing_ok=True)
    compile_args = list(args)
    for index, arg in enumerate(args):
        if arg == "--bind":
            compile_args[index:index + 2] = ["--param", "bigint"]
    run(cli, "compile", "--sql", sql, "--dialect", "duckdb", *compile_args, "--output", plan)
    for options in ([], ["--no-prune"], ["--memory-limit", "1024", "--spill"]):
        direct = run(cli, "query", "--sql", sql, "--dialect", "duckdb", *args, *options)
        replay = run(runtime, "run", "--plan", plan, *args, *options)
        assert direct == replay == output, (sql, direct, replay, output)
        checks += 1


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    # Precision, signed zero, offset normalization and typed plan replay.
    query("SELECT 0.1::FLOAT=0.1, 16777216::FLOAT=16777217, 16777217::REAL::BIGINT,"
          "2.5::FLOAT+1.25::FLOAT, -3::FLOAT/2", "true,true,16777216,3.75,-1.5\n")
    query("SELECT x,COUNT(*) FROM (VALUES (0::FLOAT),(-0::FLOAT),(1.25::FLOAT),"
          "(-1.5::FLOAT),(NULL)) t(x) GROUP BY x ORDER BY x",
          "-1.5,1\n0.0,2\n1.25,1\nNULL,1\n")
    query("SELECT SUM(x),AVG(x),MIN(x),MAX(x) FROM (VALUES(1.25::FLOAT),(-2.75::FLOAT),(NULL)) t(x)",
          "-1.5,-0.75,-2.75,1.25\n")
    query("SELECT '2000-01-01 00:00:00.1234-01'::TIMESTAMPTZ, TIMESTAMPTZ '2000-01-01 12:01:30Z',"
          "'1969-12-31 23:59:59.999999+00'::TIMESTAMP WITH TIME ZONE::VARCHAR",
          "2000-01-01 01:00:00.1234+00,2000-01-01 12:01:30+00,1969-12-31 23:59:59.999999+00\n")
    query("SELECT '2000-01-01 03:00:00+0300'::TIMESTAMPTZ = '1999-12-31 19:00:00-05'::TIMESTAMPTZ,"
          "'1970-01-01 00:00:00+01'::TIMESTAMPTZ::DATE", "true,1969-12-31\n")
    for sql in ["SELECT '1e50'::FLOAT", "SELECT '2024-01-01 12:34:56+25:01'::TIMESTAMPTZ"]:
        run(cli, "query", "--dialect", "duckdb", "--sql", sql, error="Conversion Error")
    # Include duplicate and NULL keys, the right tail of a FULL join,
    # and rows matched by ON but discarded later by WHERE.
    query(
        "SELECT a,b FROM (VALUES(1),(2),(2),(NULL)) l(a) FULL OUTER JOIN "
        "(VALUES(2),(2),(3),(NULL)) r(b) ON a=b ORDER BY ALL",
        "1,NULL\n2,2\n2,2\n2,2\n2,2\nNULL,3\nNULL,NULL\nNULL,NULL\n",
    )
    query(
        "SELECT a,b FROM (VALUES(1),(2)) l(a) FULL JOIN (VALUES(2),(3)) r(b) "
        "ON a=b WHERE a IS NULL ORDER BY ALL", "NULL,3\n",
    )
    query("SELECT COUNT(*) FROM range(0) l(a) FULL JOIN range(4097) r(b) ON a=b", "4097\n")
    query("SELECT COUNT(*) FROM range(2) l(a) FULL JOIN range(4097) r(b) ON a=b AND a=0", "4098\n")
    query("SELECT COUNT(*) FROM range(4097) l(a) FULL JOIN range(0) r(b) ON a=b", "4097\n")
    query("SELECT * FROM (VALUES(1),(1),(2),(NULL)) l(a) SEMI JOIN "
          "(VALUES (1),(1),(NULL)) r(b) ON a=b ORDER BY a", "1\n1\n")
    query("SELECT * FROM (VALUES(1),(1),(2),(NULL)) l(a) ANTI JOIN "
          "(VALUES (1),(1),(NULL)) r(b) ON a=b ORDER BY a", "2\nNULL\n")
    query("SELECT a,COUNT(*) FROM (VALUES(1),(2),(3)) l(a) SEMI JOIN "
          "(VALUES('a'),('b')) r(s) ON a<3 AND s<>'c' GROUP BY a ORDER BY a","1,1\n2,1\n")
    query("SELECT COUNT(*) FROM range(4) l(x) ANTI JOIN range(3) r(y) ON x=y AND y<1", "3\n")
    query("SELECT (SELECT SUM(x)+COUNT(x)) FROM (VALUES (3),(4)) t(x)", "9\n")
    query("SELECT (SELECT SUM(x)) FROM (VALUES (3),(4)) t(x) WHERE x<0", "NULL\n")
    query("SELECT x%2 AS k,(SELECT SUM(x)) FROM range(9) t(x) GROUP BY x%2 ORDER BY k",
          "0,20\n1,16\n")
    query("SELECT EXISTS(SELECT RANK() OVER (PARTITION BY SUM(DISTINCT x))) "
          "FROM (VALUES(4),(7),(4),(NULL)) t(x)", "true\n")
    for sql in [
        "SELECT b FROM range(2) l(a) SEMI JOIN range(2) r(b) ON a=b",
        "SELECT a FROM range(2) l(a) ANTI JOIN range(2) r(b) ON a=b WHERE r.b=0",
        "SELECT i FROM range(2) t(i) ORDER BY NULL",
    ]:
        run(cli, "query", "--dialect", "duckdb", "--sql", sql, error="Binder Error")
    query(
        "SELECT NULL IN (1,2),3 NOT IN (1,NULL,2),2 IN (NULL,2),5 NOT IN (1,2,3),"
        "2 BETWEEN 2 AND 2,2 NOT BETWEEN 3 AND 1, 1 BETWEEN 2 AND NULL",
        "NULL,NULL,true,true,true,true,false\n",
    )
    query(
        "SELECT '東京' LIKE '_京', '東京' NOT LIKE '_', 'abac' LIKE 'a%a_', "
        "'ab' LIKE '%%a%b%', '' LIKE '%', NULL LIKE '%%', 'x' NOT LIKE NULL",
        "true,true,true,true,true,NULL,NULL\n",
    )
    query(
        "SELECT substring('a東京🦆' FROM 2 FOR 2), substr('a東京🦆',4),"
        "substr('abc',7,2)='',substring('a' FROM 1 FOR 0)='',substring(NULL FROM 1 FOR 3)",
        "東京,🦆,true,true,NULL\n",
    )
    query(
        "SELECT CASE WHEN 1>2 THEN 4 WHEN 2 IN (1,2) THEN 7 ELSE 1/0 END,"
        "CASE WHEN TRUE THEN 1 WHEN CAST('bad' AS INTEGER)=1 THEN 0 END",
        "7,1\n",
    )
    query(
        "SELECT 0.2*AVG(i)>1234567890,SUM(i)*0.0001000000 FROM "
        "(VALUES (12345678901.23::DECIMAL(18,2)),(0::DECIMAL(18,2))) v(i)",
        "true,1234567.890123\n",
    )
    query("SELECT 1.1*2.00, -1.20*2.0, 0.125*2::DOUBLE", "2.200,-2.400,0.25\n")
    for sql in ["SELECT 1 IN ()", "SELECT 2 BETWEEN 2", "SELECT 1 IN (1,)", "SELECT 'a' LIKE"]:
        run(cli, "query", "--sql", sql, error="Parser Error")
    for sql in ["SELECT 5 LIKE '5'", "SELECT substr('x',0,3)", "SELECT substr(1,1)"]:
        run(cli, "query", "--sql", sql, error="Binder Error")
    query("SELECT * FROM range(10000000) LIMIT 3 OFFSET 9999998", "9999998\n9999999\n")
    query("SELECT * FROM generate_series(5,-1,-2)", "5\n3\n1\n-1\n")
    query("SELECT COUNT(*) FROM range(NULL) UNION ALL SELECT COUNT(*) FROM range(0,1,-1)", "0\n0\n")
    query("SELECT * FROM range(1,NULL,0)", "")
    query("SELECT * FROM range(9223372036854775806,9223372036854775807,3)", "9223372036854775806\n")
    query(
        "SELECT * FROM generate_series(-9223372036854775808,-9223372036854775808,-1)",
        "-9223372036854775808\n",
    )
    query("SELECT i FROM range(?, ?, ?) t(i) ORDER BY ALL DESC", "4\n1\n-2\n",
          "--bind", -2, "--bind", 6, "--bind", 3)
    query(
        "SELECT i,j FROM range(3) x(i) LEFT JOIN range(2) y(j) ON i<j ORDER BY ALL",
        "0,1\n1,NULL\n2,NULL\n",
    )
    query(
        "SELECT * FROM range(2) x(i) RIGHT OUTER JOIN range(4) y(j) ON (i=j) ORDER BY j",
        "0,0\n1,1\nNULL,2\nNULL,3\n",
    )
    query(
        "SELECT i,j FROM range(3) x(i) JOIN range(3) y(j) ON i=j AND i+j>0 WHERE i<>2",
        "1,1\n",
    )
    query(
        "SELECT i,j FROM range(2) x(i) LEFT JOIN range(3) y(j) ON i+j>1 WHERE j IS NULL",
        "",
    )
    query(
        "SELECT COUNT(*) FROM range(7) x(i) CROSS JOIN range(100) y(j) WHERE i+j<4",
        "10\n",
    )
    query(
        "SELECT i, COUNT(j) FROM range(3) x(i) LEFT JOIN range(100) y(j) "
        "ON i+j<2 GROUP BY i ORDER BY i",
        "0,2\n1,1\n2,0\n",
    )
    query(
        "SELECT CASE i WHEN 1 THEN 4 WHEN 2 THEN 7 ELSE -9 END AS k, ABS(k)//2 AS b "
        "FROM range(4) t(i) WHERE i ORDER BY ALL DESC",
        "7,3\n4,2\n-9,4\n",
    )
    query(
        "SELECT COUNT(*) FILTER (WHERE i%2=0), SUM(i) FILTER (i>2), "
        "COUNT(DISTINCT i%3) FILTER (WHERE i<4), SUM(i) FILTER (WHERE NULL) FROM range(6) t(i)",
        "3,12,3,NULL\n",
    )
    query(
        "SELECT FIRST(s),LAST(s),FIRST(s) FILTER(WHERE s IS NOT NULL),LAST(i) "
        "FROM (VALUES ('cat',1),('東京',2),(NULL,3)) x(s,i)",
        "cat,NULL,cat,3\n",
    )
    query("SELECT FIRST(i),LAST(i),STDDEV_SAMP(i) FROM range(0) x(i)", "NULL,NULL,NULL\n")
    query(
        "SELECT STDDEV_SAMP(i),STDDEV_POP(i) FILTER (WHERE i=2) FROM range(1,4) t(i)",
        "1,0\n",
    )
    query(
        "SELECT DATE('2024-02-28')+1, DATE '2024-03-01'-DATE '2024-02-28', "
        "AVG(d) FROM (VALUES(DATE '1970-01-01'),(DATE '1970-01-02')) a(d)",
        "2024-02-29,2,1970-01-01T12:00:00.000000Z\n",
    )
    for sql, error in [
        ("SELECT * FROM range(1,4,0)", "Binder Error"),
        ("SELECT * FROM range(1.5)", "Binder Error"),
        ("SELECT * FROM range(1,2,3,4)", "Binder Error"),
        ("SELECT ABS(-170141183460469231731687303715884105728)", "Out of Range"),
        ("SELECT -170141183460469231731687303715884105728 // -1", "Out of Range"),
        ("SELECT 7//0", "Division by zero"),
        ("SELECT SUM(1) FILTER (COUNT(*) = 1)", "Binder Error"),
        ("SELECT DATE '2020-01-01'+2::BIGINT", "Binder Error"),
    ]:
        run(cli, "query", "--dialect", "duckdb", "--sql", sql, error=error)
    query(
        "SELECT g,COUNT(DISTINCT v),COUNT(DISTINCT w) FILTER (WHERE v IS NOT NULL) "
        "FROM (VALUES (1,2,1),(2,NULL,2),(1,2,1),(1,-2,1),(NULL,3,2)) t(g,v,w) "
        "GROUP BY g ORDER BY 2 DESC,1 NULLS FIRST LIMIT 2 OFFSET 1",
        "NULL,1,1\n2,0,0\n",
    )
    query(
        "SELECT i%9 AS k,COUNT(*) FROM range(90) t(i) GROUP BY k ORDER BY COUNT(*) DESC "
        "LIMIT 4 OFFSET 3", "3,10\n4,10\n5,10\n6,10\n",
    )
    query(
        "SELECT i FROM range(35) t(i) ORDER BY CASE WHEN i%7=0 THEN NULL ELSE i%3 END "
        "NULLS FIRST LIMIT 3 OFFSET 1", "7\n14\n21\n",
    )
    query(
        "SELECT FIRST(t),LAST(t) FROM (SELECT i AS t FROM range(90) t(i) "
        "ORDER BY i%2 LIMIT 3 OFFSET 4) z", "8,12\n",
    )
    query(
        "SELECT YEAR(DATE '0001-01-01'),YEAR(DATE '1600-12-31'),"
        "YEAR(DATE '1900-03-01'),YEAR(TIMESTAMP '1969-12-31 23:59:59.999999'),"
        "YEAR(DATE '2000-02-29'),YEAR(DATE '9999-12-31')",
        "1,1600,1900,1969,2000,9999\n",
    )
    query(
        "SELECT v,substring(v FROM 1 FOR 2) IN ('aa','猫犬','xy'), v LIKE '%猫犬%' "
        "FROM (VALUES ('猫犬X'),('1234567猫犬'),('xy'),(NULL)) t(v)",
        "猫犬X,true,true\n1234567猫犬,false,true\nxy,true,false\nNULL,NULL,NULL\n",
    )
    query(
        "SELECT i IN (SELECT v FROM (VALUES (-9223372036854775808),"
        "(9223372036854775807),(NULL)) z(v)) FROM range(2) t(i)", "NULL\nNULL\n",
    )
    args = []
    for name, types, rows in [
        ("a", "bigint,text", "id,name\n1,A\n2,B\n3,C\n4,D\n"),
        (
            "b",
            "bigint,bigint,text",
            "aid,bid,note\n1,7,hello\n1,8,special requests\n2,7,blue\n3,9,\n",
        ),
        ("c", "bigint,bigint", "cid,region\n7,20\n8,30\n9,20\n"),
        ("d", "bigint,text", "region,label\n20,north\n30,south\n"),
    ]:
        path = root / (name + ".csv")
        path.write_text(rows)
        args += ["--table", f"{name}={path}", "--schema", f"{name}={types}"]
    query(
        "SELECT x.id, y.note, z.cid, w.label FROM a x, d w, b y, c z "
        "WHERE x.id=y.aid AND y.bid=z.cid AND w.region=z.region AND w.label='north' "
        "ORDER BY x.id",
        "1,hello,7,north\n2,blue,7,north\n3,NULL,9,north\n",
        *args,
    )
    query(
        "SELECT a.id, COUNT(b.bid) FROM a LEFT OUTER JOIN b ON a.id=b.aid "
        "AND b.note NOT LIKE '%special%requests%' GROUP BY a.id ORDER BY a.id",
        "1,1\n2,1\n3,0\n4,0\n",
        *args,
    )
    query(
        "SELECT a.id,b.bid FROM a,b WHERE (a.id=b.aid AND b.bid=7) OR "
        "(b.aid=a.id AND a.id=1) ORDER BY a.id,b.bid",
        "1,7\n1,8\n2,7\n",
        *args,
    )
    query(
        "SELECT x.name,y.name,c.cid FROM a x,b,c,a y WHERE x.id=b.aid AND "
        "b.bid=c.cid AND b.aid=y.id AND c.cid BETWEEN 7 AND 8 ORDER BY 1,3",
        "A,A,7\nA,A,8\nB,B,7\n",
        *args,
    )
    query(
        "SELECT x.name,b.bid FROM a x,b,c WHERE x.id=b.aid AND b.bid=c.cid "
        "AND EXISTS (SELECT 1 FROM d WHERE d.region=c.region AND d.label='south')",
        "A,8\n",
        *args,
    )
    query(
        "SELECT x.id,y.id FROM a x,a y,b WHERE x.id=b.aid AND y.id=b.aid AND x.id=y.id ORDER BY 1",
        "1,1\n1,1\n2,2\n3,3\n",
        *args,
    )
    query(
        "SELECT * FROM a,c,b WHERE a.id=b.aid AND c.cid=b.bid ORDER BY a.id,c.cid",
        "1,A,7,20,1,7,hello\n1,A,8,30,1,8,special requests\n2,B,7,20,2,7,blue\n3,C,9,20,3,9,NULL\n",
        *args,
    )
    query(
        "SELECT id, (SELECT MIN(b.bid) FROM b,c,d WHERE a.id=b.aid AND b.bid=c.cid "
        "AND c.region=d.region AND d.label='north') FROM a ORDER BY id",
        "1,7\n2,7\n3,9\n4,NULL\n",
        *args,
    )
    query(
        "SELECT id,id IN (SELECT aid FROM b),id NOT IN (SELECT aid FROM b UNION ALL SELECT NULL),"
        "id IN (SELECT aid FROM b ORDER BY aid LIMIT 1 OFFSET 2) FROM a ORDER BY id",
        "1,true,false,false\n2,true,false,true\n3,true,false,false\n4,false,NULL,false\n",
        *args,
    )
    query(
        "SELECT NULL IN (SELECT aid FROM b WHERE bid=0),NULL IN (SELECT aid FROM b),"
        "4 IN (SELECT DISTINCT aid FROM b)",
        "false,NULL,false\n",
        *args,
    )
    for sql in [
        "SELECT a.id FROM a,b WHERE a.id=b.aid OR b.bid=7",
        "SELECT * FROM a,b,c WHERE a.id=b.aid",
        "SELECT region FROM a,b,c,d WHERE a.id=b.aid AND b.bid=c.cid AND c.region=d.region",
        "SELECT * FROM a x,b x WHERE id=aid",
        "SELECT * FROM a LEFT JOIN b ON a.id=b.aid AND a.id>2",
    ]:
        run(cli, "query", "--dialect", "duckdb", "--sql", sql, *args, error="Binder Error")

print(f"Passed {checks} relational SQL and saved-plan checks.")
