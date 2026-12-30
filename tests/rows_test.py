"""M2 black-box checks against exact Python grouping and a full reference sort."""
from collections import defaultdict
from pathlib import Path
import random
import subprocess
import sys
import tempfile

from sql_contract import MIN, MAX, encode

FILTER = " WHERE event_id >= ? AND event_id < ?"
SUM = "CAST(SUM(amount) AS BIGINT)"
TOP = "SELECT event_id, amount FROM events"


def field(value):
    return "NULL" if value is None else str(value)


def order(value, desc=False, first=False):
    if value is None:
        return (0 if first else 2, 0)
    return (1, -value if desc else value)


def grouped(data, column, divisor, desc, first):
    amounts = defaultdict(list)
    for row in data:
        key = row[column]
        if divisor and key is not None:
            key = (abs(key) % divisor) * (-1 if key < 0 else 1)
        amounts[key].append(row[1])
    result = []
    for key in sorted(amounts, key=lambda x: order(x, desc, first)):
        values = [x for x in amounts[key] if x is not None]
        total = sum(values)
        if not MIN <= total <= MAX:
            return None
        result.append((key, total if values else None, len(amounts[key]), len(values)))
    return result


def main():
    exe = str(Path(sys.argv[1]).resolve(strict=True))
    checks = 0
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "data with spaces.csv"

        def check(sql, params=(), expected=None):
            nonlocal checks
            args = [exe, "query", "--input", str(path), "--sql", sql]
            for parameter in params:
                args.extend(["--bind", str(parameter)])
            for flags in ([], ["--no-prune"]):
                proc = subprocess.run(args + flags, capture_output=True, timeout=15)
                if expected is None:
                    ok = proc.returncode > 0 and not proc.stdout and proc.stderr.strip()
                else:
                    output = "".join(",".join(map(field, row)) + "\n" for row in expected)
                    ok = not proc.returncode and proc.stdout == output.encode() and not proc.stderr
                if not ok:
                    raise SystemExit(f"{sql} {params} {flags}, got {proc.returncode} "
                                     f"{proc.stdout[:300]!r} {proc.stderr[:300]!r}, "
                                     f"expected {str(expected)[:300]}")
                checks += 1

        rng = random.Random(8341)
        mixed = [(None, None), (None, 7), (-7, -2), (3, 0), (0, None), (1, 7),
                 (3, 7), (3, 7), (-2, None), (-9, 10), (0, None), (4, -2)]
        skew = [(None if i % 41 == 0 else (7 if i % 5 else rng.randrange(-3000, 3001)),
                 None if i % 17 == 0 else rng.randrange(-12, 13)) for i in range(17021)]
        limits = [(MIN, MAX), (MAX, MIN), (1, -1), (None, MAX), (0, 0)]
        for data in ([], mixed, limits, skew):
            path.write_bytes(encode(data).encode())
            for params in ((), (-7, 9), (2, 2)):
                rows = data if not params else [row for row in data if row[0] is not None
                                                and params[0] <= row[0] < params[1]]
                where = FILTER if params else ""
                for col, div, desc, first in ((0, 0, False, False), (1, 0, True, True),
                                              (0, 32, True, False), (1, 3, False, True)):
                    expr = ["event_id", "amount"][col] + (f"%{div}" if div else "")
                    sql = (f"SELECT {expr},{SUM},COUNT(*),COUNT(amount) FROM events{where} "
                           f"GROUP BY {expr} ORDER BY {expr}" + (" DESC" if desc else " ASC")
                           + (" NULLS FIRST;" if first else " NULLS LAST;"))
                    check(sql, params, grouped(rows, col, div, desc, first))
                for descending, first, tie_desc, k in ((False, True, True, 1), (True, False, False, 10),
                                                       (True, True, False, 0), (False, False, True, 53)):
                    ordered = sorted(rows, key=lambda r: (order(r[1], descending, first),
                                                           order(r[0], tie_desc)))
                    sql = (TOP + where + " ORDER BY amount" + (" DESC" if descending else " ASC")
                           + (" NULLS FIRST" if first else " NULLS LAST")
                           + ", event_id" + (" DESC" if tie_desc else " ASC") + " LIMIT ?")
                    check(sql, (*params, k), ordered[:k])

        path.write_bytes(encode(mixed).encode())
        check(TOP + " ORDER BY amount DESC LIMIT 9223372036854775807", (),
              sorted(mixed, key=lambda r: (order(r[1], True), order(r[0]))))
        check(TOP + " WHERE event_id>=-1 AND event_id<4 ORDER BY amount DESC LIMIT ?", (2,),
              [(1, 7), (3, 7)])
        check("SeLeCt amount,COUNT(*) FROM EVENTS GROUP BY AMOUNT", (),
              [(-2, 2), (0, 1), (7, 4), (10, 1), (None, 4)])
        check("SELECT event_id,COUNT(amount) FROM events WHERE event_id>=0 AND event_id<2 "
              "GROUP BY event_id", (), [(0, 0), (1, 1)])

        for start, extra in ((MAX, 1), (MIN, -1)):
            sql = f"SELECT event_id,{SUM} FROM events GROUP BY event_id"
            data = [(0, 1), (1, start), (1, extra)]
            path.write_bytes(encode(data).encode())
            check(sql)
            check("SELECT event_id,COUNT(*) FROM events GROUP BY event_id", (), [(0, 1), (1, 2)])
            path.write_bytes(encode(data + [(1, -extra)]).encode())
            check(sql, (), [(0, 1), (1, start)])

        for suffix in ("", " LIMIT 1", " ORDER BY event_id LIMIT 2", " ORDER BY amount",
                       " ORDER BY amount LIMIT -1", " ORDER BY amount LIMIT 9223372036854775808",
                       " ORDER BY amount LIMIT 1.5", " ORDER BY amount LIMIT 3; SELECT 1",
                       " ORDER BY amount, amount LIMIT 2", " ORDER BY amount NULLS MIDDLE LIMIT 2"):
            check(TOP + suffix)
        for args in [(), (-1,), (2, 3)]:
            check(TOP + " ORDER BY amount LIMIT ?", args)
        for expr, clause in (("x", "x"), ("amount", "event_id"), ("event_id%3", "event_id%2"),
                             ("amount%0", "amount%0"), ("amount%-1", "amount%-1"),
                             ("event_id", "event_id ORDER BY amount"),
                             ("amount%2", "amount%2 ORDER BY amount")):
            check(f"SELECT {expr}, COUNT(*) FROM events GROUP BY {clause}")
        check("SELECT amount,COUNT(unknown) FROM events GROUP BY amount")
        check("SELECT event_id,COUNT(*),COUNT(*),COUNT(*),COUNT(*) FROM events GROUP BY event_id")
        check("SELECT event_id,COUNT(*) FROM events WHERE event_id>=? AND event_id<5 GROUP BY event_id", (0,))
    print(f"Passed {checks} grouped and top-K CLI checks across both pruning modes.")


if __name__ == "__main__":
    main()
