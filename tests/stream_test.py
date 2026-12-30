"""One-shot file queries with results spanning multiple input batches."""
from collections import defaultdict
from pathlib import Path
import subprocess
import sys
import tempfile

from m3_test import render
from sql_contract import encode, MAX, MIN

SUM = "CAST(SUM(amount) AS BIGINT)"
TOTAL = f"SELECT MIN(amount), MAX(amount), COUNT(*), {SUM} FROM events"
HAVING = "SELECT event_id, MIN(amount), MAX(amount), COUNT(amount) FROM events GROUP BY event_id"
TOP = "SELECT event_id, amount FROM events ORDER BY amount DESC, event_id LIMIT ?"


def main():
    exe = str(Path(sys.argv[1]).resolve(strict=True))
    checks = 0
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "stream.csv"
        lookup = Path(tmp) / "lookup.csv"
        db = Path(tmp) / "test.teal"

        def check(sql, expected=None, args=(), source=path, right=None, pipe=None, error=None):
            nonlocal checks
            cmd = [exe, "query", "--input", str(source), "--sql", sql]
            if right:
                cmd += ["--lookup", str(right)]
            for value in args:
                cmd += ["--bind", str(value)]
            for flags in ([], ["--no-prune"]):
                p = subprocess.run(cmd+flags, input=pipe, capture_output=True, timeout=30)
                if expected is None:
                    ok = p.returncode > 0 and not p.stdout and p.stderr and (not error or error in p.stderr)
                else:
                    ok = not p.returncode and p.stdout == render(expected) and not p.stderr
                if not ok:
                    raise AssertionError((sql, args, source, flags, p.returncode, p.stderr[:300],
                                          p.stdout[:300], str(expected)[:200]))
                checks += 1

        for rows in [[], [(None, None)], [(MAX, MIN), (MIN, MAX)], [(1, None), (2, None)]]:
            path.write_text(encode(rows))
            amounts = [a for _, a in rows if a is not None]
            check(TOTAL, [(min(amounts, default=None), max(amounts, default=None),
                           len(rows), sum(amounts) if amounts else None)])
            check("SELECT COUNT(amount),COUNT(*) FROM events", [(len(amounts), len(rows))])
        path.write_text(encode([(1, None), (2, 2), (2, 4), (3, -5)]))
        for op, answer in [(">", [2]), ("<", [3]), ("=", [2]), (">=", [2]),
                           ("<=", [2, 3]), ("<>", [3]), ("!=", [3])]:
            where = "MIN(amount)" if op == ">" else "MAX(amount)"
            threshold = 0 if op in (">", "<") else 4
            result = {2: (2, 2, 4, 2), 3: (3, -5, -5, 1)}
            check(f"{HAVING} HAVING {where} {op} {threshold}", [result[i] for i in answer])
        check(HAVING + " HAVING MIN(amount) > ?", [(2, 2, 4, 2)], (0,))
        check(HAVING + " HAVING COUNT(*)>=?", [(2, 2, 4, 2)], (2,))
        check(HAVING + f" HAVING {SUM}<0", [(3, -5, -5, 1)])
        for bad in ("SELECT MIN(*) FROM events", "SELECT MAX(missing) FROM events",
                    "SELECT COUNT(*),MIN(amount),MAX(amount),COUNT(*),COUNT(*) FROM events",
                    "SELECT MAX(amount) FROM events HAVING COUNT(*)>=2",
                    HAVING + " HAVING COUNT(*)", HAVING + " HAVING COUNT(*)>=?",
                    HAVING + " HAVING COUNT(*)>=9223372036854775808", HAVING + " HAVING amount>=1"):
            check(bad)

        batch = 16384
        data = [(i%11, None if i%19 == 0 else i%23-10) for i in range(2*batch+117)]
        data.extend([(None, 3), (8, 99), (3, 99), (1, 99)])
        raw = encode(data).replace("\n", "\r\n").rstrip("\r\n").encode()
        path.write_bytes(raw)
        subprocess.run([exe, "create", str(db), "--input", str(path)], check=True, timeout=20)
        amounts = [a for _, a in data if a is not None]
        answer = [(min(amounts), max(amounts), len(data), sum(amounts))]
        ordered = sorted(((k, a) for k, a in data if a is not None),
                         key=lambda r: (-r[1], r[0] is None, r[0]))
        groups = defaultdict(list)
        for key, value in data:
            if key is not None and 2 <= key < 9 and value is not None:
                groups[key].append(value)
        threshold = max(map(len, groups.values()))
        grouped = [(k, min(g), max(g), len(g)) for k, g in sorted(groups.items()) if len(g) >= threshold]
        query = HAVING.replace(" GROUP", " WHERE event_id>=? AND event_id<? GROUP")
        query += " HAVING COUNT(amount)>=? ORDER BY event_id"
        for source in [path, db, "-"]:
            pipe = raw if source == "-" else None
            check(TOTAL, answer, source=source, pipe=pipe)
            check(query, grouped, (2, 9, threshold), source, pipe=pipe)
            check(TOP, ordered[:35], (35,), source, pipe=pipe)
        right = [(1, 50), (1, 42), (3, -1), (4, None), (None, -5)]
        lookup.write_text(encode(right))
        joined = [(k, a, b) for k, a in data if k is not None for j, b in right if j == k]
        clause = " FROM events e JOIN lookup l ON e.event_id=l.event_id"
        check("SELECT e.event_id,e.amount,l.amount" + clause, joined, right=lookup)
        check("SELECT COUNT(*),COUNT(l.amount),MIN(l.amount),MAX(l.amount)" + clause,
              [(len(joined), sum(v is not None for _, _, v in joined), -1, 50)], right=lookup)
        check("SELECT l.amount,MIN(e.amount),MAX(e.amount)" + clause +
              " GROUP BY l.amount HAVING COUNT(*)>1 ORDER BY l.amount",
              [(-1, -10, 99), (42, -10, 99), (50, -10, 99), (None, -10, 12)], right=lookup)
        path.write_bytes(raw + b"\n2,bad")
        for sql, args in [(TOP, (0,)), (TOTAL, ()), (query, (2, 9, threshold))]:
            check(sql, args=args, error=f"row {len(data)+2} field 2".encode())

        for value, delta in ((MAX, 1), (MIN, -1)):
            first = [(7, value), (7, delta)] + [(7, None)] * (batch-2)
            second = [(7, -delta)]
            path.write_text(encode(first+second))
            check(TOTAL, [(min(value, -1), max(value, 1), batch+1, value)])
            check(f"SELECT event_id,{SUM} FROM events GROUP BY event_id HAVING COUNT(*) > 16384",
                  [(7, value)])
            path.write_text(encode(first+[(7, delta)]))
            check(TOTAL, error=b"BIGINT result")
            check("SELECT MIN(amount),MAX(amount) FROM events",
                  [(min(value, delta), max(value, delta))])
    print(f"Passed {checks} streaming SQL CLI checks.")


if __name__ == "__main__":
    main()
