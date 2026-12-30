#!/usr/bin/env python3
"""Teal M1 black-box tests. The reference uses exact Python integers."""
import argparse
import random
import subprocess
import tempfile
from pathlib import Path

MIN, MAX = -(1 << 63), (1 << 63) - 1
AGGS = ("CAST(SUM(amount) AS BIGINT)", "COUNT(*)", "COUNT(amount)")
QUERY = "SELECT {} FROM events WHERE event_id >= ? AND event_id < ?"
HEADER = "event_id,amount\n"
ERROR = None  # Failure is distinct from SQL NULL, which prints "NULL".


def encode(rows):
    return HEADER + "".join(
        ",".join("" if n is None else str(n) for n in row) + "\n" for row in rows
    )


def reference(rows, lo, hi):
    selected = [a for k, a in rows if k is not None and lo <= k < hi]
    values = [a for a in selected if a is not None]
    total = sum(values)
    result = str(total) if values else "NULL"
    return (result if MIN <= total <= MAX else ERROR, str(len(selected)), str(len(values)))


def cases():
    rows = [(None, 9), (-1, 4), (0, 0), (0, -3), (1, None), (2, 7), (3, 99)]
    fixtures = [
        ("empty", [], 0, 1, ("NULL", "0", "0")),
        ("mixed", rows, -1, 3, ("8", "5", "4")),
        ("null-only", rows, 1, 2, ("NULL", "1", "0")),
        ("equal", rows, 1, 1, ("NULL", "0", "0")),
        ("reversed", rows, 2, -1, ("NULL", "0", "0")),
        ("limits", [(MIN, MIN), (MAX, 99)], MIN, MAX, (str(MIN), "1", "1")),
        ("overflow", [(0, MAX), (0, 1)], 0, 1, (ERROR, "2", "2")),
        ("underflow", [(0, MIN), (0, -1)], 0, 1, (ERROR, "2", "2")),
        ("cancellation", [(0, MAX), (0, 1), (0, -1)], 0, 1, (str(MAX), "3", "3")),
        ("zero", [(1, 30), (1, -30)], 0, 2, ("0", "2", "2")),
    ]
    rng = random.Random(1701)
    mixed = [(None if i % 11 == 0 else rng.randrange(-200, 201),
              None if i % 7 == 0 else rng.randrange(-10000, 10001)) for i in range(4097)]
    for i in range(6):
        lo, hi = sorted(rng.sample(range(-201, 202), 2))
        fixtures.append(("random-" + str(i), mixed, lo, hi, None))

    for name, data, lo, hi, known in fixtures:
        answers = reference(data, lo, hi)
        if known is not None and answers != known:
            raise AssertionError((name, known, answers))
        csv = encode(data)
        for agg, answer in zip(AGGS, answers):
            sql = QUERY.format(agg)
            yield name, csv, sql, (lo, hi), answer
            literal = sql.replace("?", str(lo), 1).replace("?", str(hi), 1)
            yield name, csv, literal, (), answer

    sql = " \tSeLeCt\n cast ( SUM ( AMOUNT ) AS BIGINT ) from EVENTS\nWHERE event_ID>=? AND Event_Id<? ;\t"
    yield "spacing", encode(rows).replace("\n", "\r\n"), sql, (-1, 3), "8"
    sql = QUERY.format(AGGS[0])
    for bad in (sql + "; SELECT 1", sql + ";;", sql + " garbage", sql.replace("AND", "OR"),
                sql.replace("events", "missing"), sql.replace("amount", "bad"),
                sql.replace(">=", ">"), sql.replace("?", "0", 1), sql.replace("< ?", "<")):
        yield "invalid SQL", encode(rows), bad, (0, 3), ERROR
    for args in ((), (0,), (0, 3, 4), ("x", 3), (MIN - 1, 3), (0, MAX + 1)):
        yield "invalid bindings", encode(rows), sql, args, ERROR
    for lo, hi, args in ((MIN - 1, 0, ()), (0, MAX + 1, ()), (0, 3, (0, 3))):
        literal = sql.replace("?", str(lo), 1).replace("?", str(hi), 1)
        yield "invalid literal range or extra bindings", encode(rows), literal, args, ERROR
    for row in ("1", "1,2,3", "1, 2", '1,"2"', "1,3.0", "1,+2", "1,-", "1,2x",
                str(MAX + 1) + ",1", "1," + str(MIN - 1)):
        yield "invalid data " + repr(row), HEADER + "1,1\n" + row + "\n", sql, (0, 3), ERROR
    yield "wrong header", "id,amount\n1,2\n", sql, (0, 3), ERROR


def check(exe, path, case, no_prune):
    name, csv, sql, binds, answer = case
    path.write_bytes(csv.encode("utf-8"))
    cmd = [exe, "query", "--input", str(path), "--sql", sql]
    for value in binds:
        cmd.extend(["--bind", str(value)])
    if no_prune:
        cmd.append("--no-prune")
    proc = subprocess.run(cmd, capture_output=True, timeout=10)
    if answer is ERROR:
        ok = proc.returncode > 0 and not proc.stdout and proc.stderr.strip()
    else:
        ok = proc.returncode == 0 and proc.stdout == (answer + "\n").encode("ascii")
    if not ok:
        raise SystemExit(
            f"{name} failed, expected {answer if answer is not ERROR else 'an error'}\n"
            f"{cmd!r}\nexit {proc.returncode}, stdout {proc.stdout[:300]!r}, stderr {proc.stderr[:500]!r}"
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="validate fixtures and oracle only")
    parser.add_argument("binary", nargs="?", type=Path)
    args = parser.parse_args()
    if args.self_test == bool(args.binary):
        parser.error("supply either --self-test or a path to the Teal executable")
    suite = list(cases())
    if args.self_test:
        print(f"Generated {len(suite)} cases and verified known answers. No Teal queries ran.")
        return
    exe = str(args.binary.resolve(strict=True))
    with tempfile.TemporaryDirectory() as tmp:
        for case in suite:
            for no_prune in (False, True):
                check(exe, Path(tmp) / "events data.csv", case, no_prune)
    print(f"Passed {2 * len(suite)} Teal CLI checks across both pruning modes.")


if __name__ == "__main__":
    main()
