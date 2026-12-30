"""M7 expression, projection and external-merge checks against Python."""
from collections import defaultdict
import math
import os
from pathlib import Path
import random
import resource
import signal
import subprocess
import sys
import tempfile

from sql_contract import encode, MAX, MIN
from m3_test import parquet


def verify_output(data, expected):
    lines = data.decode("ascii").splitlines()
    if len(lines) != len(expected) or (lines and not data.endswith(b"\n")):
        raise AssertionError((len(lines), len(expected), data[:100]))
    for i, (line, row) in enumerate(zip(lines, expected)):
        actual = line.split(",")
        if len(actual) != len(row):
            raise AssertionError((i, line, row))
        for text, value in zip(actual, row):
            if value is None:
                ok = text == "NULL"
            elif isinstance(value, bool):
                ok = text == str(value).lower()
            elif isinstance(value, float):
                ok = math.isclose(float(text), value, rel_tol=1e-12, abs_tol=1e-12)
            else:
                ok = text == str(value)
            if not ok:
                raise AssertionError((i, text, value, line, row))


def main():
    exe = str(Path(sys.argv[1]).resolve(strict=True))
    checks = 0
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        scratch = folder / "temp files"
        scratch.mkdir()
        source = folder / "amounts.csv"
        lookup = folder / "lookup.csv"
        db = folder / "native.teal"

        def check(sql, expected=None, *, data=source, kind=None, params=(), right=None,
                  profile=None, spill=0, fail=None, no_spill=False, **kwargs):
            nonlocal checks
            args = [exe, "query", "--input", str(data), "--sql", sql]
            if kind:
                args += ["--amount-type", kind]
            if profile:
                args += ["--dialect", profile]
            if right:
                args += ["--lookup", str(right)]
            for v in params:
                args += ["--bind", str(v)]
            if spill:
                args += ["--memory-limit", str(spill)]
                if not no_spill:
                    args += ["--spill", "--stats"]
            env = dict(os.environ, TMPDIR=str(scratch if fail != "directory" else folder / "absent"))
            for flags in ([], ["--no-prune"]):
                p = subprocess.run(args+flags, capture_output=True, timeout=45, env=env, **kwargs)
                if expected is None:
                    if p.returncode <= 0 or p.stdout or not p.stderr:
                        raise AssertionError((sql, p.returncode, p.stdout[:150], p.stderr[:150]))
                    if fail and b"I/O" not in p.stderr:
                        raise AssertionError(p.stderr)
                else:
                    if p.returncode or (p.stderr and not spill):
                        raise AssertionError((sql, p.stderr[:200]))
                    verify_output(p.stdout, expected)
                    if spill:
                        metrics = dict(x.split("=") for x in p.stderr.decode().split())
                        if int(metrics["rows"]) != len(expected) or int(metrics["spill_runs"]) < 1 or \
                                int(metrics["spill_bytes"]) <= 0:
                            raise AssertionError(metrics)
                if list(scratch.iterdir()):
                    raise AssertionError("leftover temporary files")
                checks += 1

        rows = [(0, None), (1, -3), (2, 0), (3, 4), (None, 2)]
        source.write_text(encode(rows))
        check("SELECT event_id,amount*2+1,amount-3*2,amount/2 FROM events",
              [(i, a*2+1 if a is not None else None, a-6 if a is not None else None,
                a/2 if a is not None else None) for i, a in rows])
        check("SELECT event_id, amount > 0, NOT (amount = 0), amount IS NULL FROM events",
              [(i, a>0 if a is not None else None, a!=0 if a is not None else None, a is None)
               for i,a in rows])
        check("SELECT event_id,COALESCE(amount,0),CASE WHEN amount IS NULL THEN 1 ELSE amount END "
              "FROM events WHERE event_id>=? AND event_id<? AND (amount<0 OR amount IS NULL)",
              [(0,0,1),(1,-3,-3)], params=(0,4))
        check("SELECT COUNT(*),AVG(amount) FROM events WHERE amount IS NOT NULL AND amount<>0",
              [(3,1.0)])
        check("SELECT event_id, AVG(amount) FROM events WHERE amount>=0 GROUP BY event_id",
              [(2,0.0),(3,4.0),(None,2.0)])
        check("SELECT amount FROM events WHERE amount<0 OR event_id IS NULL", [(-3,),(2,)])
        check("SELECT event_id, amount FROM events WHERE (amount IS NULL OR amount=0)", [(0,None),(2,0)])
        check("SELECT CASE WHEN amount=0 THEN 12 ELSE 12/amount END,COALESCE(7,1/0) FROM events",
              [(None,7),(-4.0,7),(12.0,7),(3.0,7),(6.0,7)])
        check("SELECT TRUE OR 1/0=0, FALSE AND 1/0=0, NULL AND FALSE, NULL OR TRUE FROM events",
              [(True,False,False,True)]*5)
        check("SELECT NULL AND TRUE, FALSE OR NULL, NOT NULL, NULL=2 FROM events", [(None,)*4]*5)
        check("SELECT -7/2, -7%2, CAST(amount AS DOUBLE PRECISION)*1.5 FROM events WHERE amount<0",
              [(-3,-1,-4.5)], profile="postgres")
        check("SELECT -7/2, -7%2, CAST(amount AS DOUBLE)*1.5 FROM events WHERE amount<0",
              [(-3.5,-1,-4.5)], profile="duckdb")
        check(f"SELECT {MIN}% -1, {MAX} - 1 FROM events WHERE amount=0", [(0,MAX-1)])
        lookup.write_text(encode([(1, 1), (3, 12), (3, 20), (0, None)]))
        join = " FROM events e LEFT JOIN lookup l ON e.event_id=l.event_id"
        check("SELECT e.event_id, COALESCE(l.amount, -1), e.amount > l.amount" + join +
              " WHERE l.amount IS NULL OR e.amount>0",
              [(0,-1,None),(2,-1,None),(3,12,False),(3,20,False),(None,-1,None)], right=lookup, spill=104)
        check("SELECT AVG(l.amount), COUNT(*)" + join + " WHERE l.amount>1", [(16.0,2)], right=lookup)

        for expr in ("amount+true", "amount AND false", "1/0", "5%0", "amount * 1e308",
                     f"{MAX}+1", f"{MIN}-1", f"{MAX}*2", f"-({MIN})", "1e309", "1+",
                     "COALESCE(1,true)", "CASE WHEN 1 THEN 5 ELSE 6 END", "unknown + 1",
                     "CAST(amount AS TEXT)", "CAST(1.5 AS BIGINT)", "AVG(missing)",
                     "("*40 + "1" + ")"*40, "+".join(["1"]*51)):
            check("SELECT " + expr + " FROM events")
        check("SELECT event_id+2 FROM events WHERE amount")
        check("SELECT COUNT(*) FROM events WHERE event_id>=? AND event_id<? AND amount<0 OR amount>2",
              params=(0,4))
        check("SELECT AVG(amount) FROM events GROUP BY amount")
        check("SELECT AVG(amount) FROM events", profile="postgres")
        check("SELECT event_id,COUNT(*) FROM events GROUP BY event_id HAVING AVG(amount)>1")
        check("SELECT amount + 1 FROM events", kind="other")

        source.write_text("event_id,amount\n1,-2.5\n2,-10.75\n3,\n4,1e-1\n5,0.0\n6,-0.0\n")
        check("SELECT MIN(amount), MAX(amount), SUM(amount), AVG(amount) FROM events",
              [(-10.75,0.1,-13.15,-2.63)], kind="double")
        check("SELECT event_id, amount FROM events ORDER BY amount LIMIT 7",
              [(2,-10.75),(1,-2.5),(5,0.0),(6,0.0),(4,0.1),(3,None)], kind="double", spill=40)
        check("SELECT amount, COUNT(*) FROM events GROUP BY amount",
              [(-10.75,1),(-2.5,1),(0.0,2),(0.1,1),(None,1)], kind="double", spill=1024)
        check("SELECT event_id,amount*2 FROM events WHERE amount<0.5 AND amount<>0",
              [(1,-5.0),(2,-21.5),(4,0.2)],kind="double")
        for invalid in ("NaN","inf","+1"," 1.5","1.","1e","\0","2..3","1e500"):
            source.write_text(f"event_id,amount\n1,{invalid}\n")
            check("SELECT COUNT(*) FROM events", kind="double")
        real_groups = [(i, n) for n in (-1.5, 3.25, 0.5) for i in range(91)]
        source.write_text(encode(real_groups))
        check("SELECT event_id,SUM(amount),AVG(amount) FROM events GROUP BY event_id",
              [(i, 2.25, 0.75) for i in range(91)], kind="double", spill=1024)
        source.write_text("event_id,amount\n1,1e308\n2,1e308\n")
        check("SELECT SUM(amount) FROM events", kind="double")

        source.write_text("event_id,amount\n1,TRUE\n2,false\n3,\n4,True\n")
        check("SELECT event_id, NOT amount, CAST(amount AS BIGINT) FROM events",
              [(1,False,1),(2,True,0),(3,None,None),(4,False,1)], kind="boolean")
        check("SELECT COUNT(*) FROM events WHERE amount",[(2,)],kind="boolean")
        check("SELECT amount,COUNT(*) FROM events GROUP BY amount",
              [(False,1),(True,2),(None,1)], kind="boolean")
        check("SELECT AVG(amount) FROM events", kind="boolean")
        check("SELECT MIN(amount) FROM events", kind="boolean", profile="postgres")
        check("SELECT amount+1 FROM events", kind="boolean")
        source.write_text("event_id,amount\n1,yes\n")
        check("SELECT COUNT(*) FROM events", kind="boolean")

        file = folder / "measures.parquet"
        file.write_bytes(parquet(rows, snappy=True))
        check("SELECT event_id, amount IS NOT NULL, amount / 2 FROM events",
              [(i, a is not None, None if a is None else a/2) for i,a in rows],
              data=file, spill=40)
        check("SELECT COUNT(*) FROM events", data=file, kind="double")

        rng = random.Random(5819)
        data = [(None if i%29 == 0 else rng.randrange(-100,101),
                 None if i%17 == 0 else rng.randrange(-500,500)) for i in range(33037)]
        source.write_text(encode(data))
        subprocess.run([exe,"create",str(db),"--input",str(source)], check=True)
        sums = defaultdict(list)
        for key, amount in data:
            sums[key].append(amount)
        answer = []
        for key in sorted(sums, key=lambda k: (k is not None, -(k or 0))):
            items = [a for a in sums[key] if a is not None]
            if len(items) >= 150:
                answer.append((key, sum(items), len(items), sum(items)/len(items)))
        grouped = ("SELECT event_id,CAST(SUM(amount) AS BIGINT),COUNT(amount),AVG(amount) "
                   "FROM events GROUP BY event_id HAVING COUNT(amount)>=? ORDER BY event_id DESC NULLS FIRST")
        top = "SELECT event_id,amount FROM events ORDER BY amount DESC NULLS FIRST,event_id DESC LIMIT 1025"
        ordered = sorted(data, key=lambda r: (r[1] is not None, -(r[1] or 0), r[0] is None, -(r[0] or 0)))
        for file in (source,db):
            for sql,params,expected in ((grouped,(150,),answer),(top,(),ordered[:1025])):
                check(sql, expected, data=file, params=params)
                check(sql, data=file, params=params, spill=1024, no_spill=True)
                check(sql, expected, data=file, params=params, spill=1024)
        check(grouped, params=(150,), spill=1024, fail="directory")
        def small_file():
            signal.signal(signal.SIGXFSZ,signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE,(1500,1500))
        check(grouped, params=(150,), spill=1024, fail="full", preexec_fn=small_file)
        source.write_text(encode(data)+"1,bad\n")
        check(grouped, params=(150,), spill=1024)
        source.write_text(encode([(1,1)]*50+[(2,MAX)]))
        check("SELECT amount+1 FROM events", spill=40)
    print(f"Passed {checks} typed expression and spill CLI checks.")


if __name__ == "__main__":
    main()
