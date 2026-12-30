"""Dependency-free reference joins, profile semantics and Parquet page fixtures."""
from collections import defaultdict
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import zlib

from sql_contract import encode, MIN, MAX


def varint(v):
    data = bytearray()
    while v > 127:
        data.append((v & 127) | 128)
        v >>= 7
    return bytes(data) + bytes([v])


def number(n):
    return varint(n * 2 if n >= 0 else -n * 2 - 1)


def binary(s):
    return varint(len(s)) + s


def parquet(rows, snappy=False, codec=None, damage=False):
    """Single row group, optional INT64 columns, V1 PLAIN and CRCs.

    Compact field tags are (field ID delta << 4) | wire type. Only small
    fixtures are generated here. Independent writers run in make profiles.
    """
    file = bytearray(b"PAR1")
    schema = b"\x35\x00\x18" + binary(b"schema") + b"\x15\x04\x00"
    n = len(rows)
    chunks = bytearray()
    total = 0
    for col, name in enumerate([b"event_id", b"amount"]):
        schema += b"\x15\x04\x25\x02\x18" + binary(name) + b"\0"
        levels = b"".join(b"\x02" + bytes([r[col] is not None]) for r in rows)
        plain = struct.pack("<I", len(levels)) + levels
        plain += b"".join(struct.pack("<q", r[col]) for r in rows if r[col] is not None)
        data = plain
        if snappy:
            assert len(plain) <= 60
            data = varint(len(plain)) + bytes([(len(plain)-1)*4]) + plain
            if damage:
                data = varint(len(plain)) + b"\x02\0\0"  # invalid zero copy distance
        crc = zlib.crc32(data)
        if crc >= 2**31:
            crc -= 2**32
        page = (b"\x15\0\x15" + number(len(plain)) + b"\x15" + number(len(data)) +
                b"\x15" + number(crc) + b"\x1c\x15" + number(n) + b"\x15\0\x15\6\x15\6\0\0")
        raw_size = len(page) + len(plain)
        total += raw_size
        meta = (b"\x15\x04\x19\x25\x00\x06\x19\x18" + binary(name) + b"\x15" +
                number(int(snappy) if codec is None else codec) + b"\x16" + number(n) +
                b"\x16" + number(raw_size) + b"\x16" + number(len(page) + len(data)) +
                b"\x26" + number(len(file)) + b"\0")
        chunks += b"\x26\0\x1c" + meta + b"\0"
        file += page + data
    group = b"\x19\x2c" + chunks + b"\x16" + number(total) + b"\x16" + number(n) + b"\0"
    footer = (b"\x15\x02\x19\x3c" + schema + b"\x16" + number(n) +
              b"\x19\x1c" + group + b"\0")
    return bytes(file) + footer + struct.pack("<I", len(footer)) + b"PAR1"


def render(rows):
    return "".join(",".join("NULL" if v is None else str(v) for v in row) + "\n"
                   for row in rows).encode()


def main():
    exe = str(Path(sys.argv[1]).resolve(strict=True))
    checks = 0
    with tempfile.TemporaryDirectory() as tmp:
        left = Path(tmp) / "events data.csv"
        right = Path(tmp) / "right table.csv"
        pq = Path(tmp) / "sample.parquet"

        def check(sql, expected=None, params=(), source=left, lookup=None, options=()):
            nonlocal checks
            cmd = [exe, "query", "--input", str(source), "--sql", sql, *options]
            if lookup:
                cmd.extend(["--lookup", str(lookup)])
            for value in params:
                cmd.extend(["--bind", str(value)])
            for flags in ([], ["--no-prune"]):
                p = subprocess.run(cmd + flags, capture_output=True, timeout=10)
                if expected is None:
                    ok = p.returncode > 0 and not p.stdout and p.stderr.strip()
                else:
                    ok = p.returncode == 0 and not p.stderr and p.stdout == render(expected)
                if not ok:
                    raise SystemExit(f"{sql} {params} {flags} {options} failed: {p.returncode}, "
                                     f"{p.stderr[:300]!r}, {p.stdout[:200]!r}, "
                                     f"expected {str(expected)[:200]}")
                checks += 1

        rng = random.Random(12394)
        sample = [(MIN, 3), (0, -1), (1, None), (1, 4), (None, 8), (MAX, 0)]
        large = [(i, None if i % 13 == 1 else i % 31 - 4) for i in range(16391)]
        dimension = [(None if i % 17 == 0 else rng.randrange(-2, 4),
                      None if i % 7 == 1 else rng.randrange(-4, 12)) for i in range(127)]
        join = " FROM events e LEFT JOIN lookup l ON e.event_id = l.event_id"
        for a, b in (([], sample), (sample, []), (sample, sample), (sample, dimension),
                     (large, [(16388, 32), (16388, 0), (16389, None)])):
            left.write_text(encode(a))
            right.write_text(encode(b))
            for outer in (True, False):
                clause = join if outer else join.replace("LEFT", "INNER")
                for params in ((), (0, 3), (16385, 16390), (4, -2)):
                    where = " WHERE e.event_id>=? AND e.event_id<?" if params else ""
                    pairs = []
                    for key, amount in a:
                        if params and (key is None or not params[0] <= key < params[1]):
                            continue
                        matches = [r for r in b if key is not None and r[0] == key]
                        for rid, value in matches or ([(None, None)] if outer else []):
                            pairs.append((key, amount, rid, value))
                    check("SELECT e.event_id,e.amount,l.event_id,l.amount" + clause + where,
                          pairs, params, lookup=right)
                    check("SELECT COUNT(l.event_id)" + clause + where,
                          [(sum(r[2] is not None for r in pairs),)], params, lookup=right)
                    amounts = [r[1] for r in pairs if r[1] is not None]
                    check("SELECT CAST(SUM(e.amount) AS BIGINT)" + clause + where,
                          [(sum(amounts) if amounts else None,)], params, lookup=right)
                    grouped = defaultdict(list)
                    for _, x, _, y in pairs:
                        grouped[y].append(x)
                    expected = []
                    for key in sorted(grouped, key=lambda k: (k is None, k)):
                        values = [v for v in grouped[key] if v is not None]
                        expected.append((key, sum(values) if values else None, len(grouped[key])))
                    check("SELECT l.amount,CAST(SUM(e.amount) AS BIGINT),COUNT(*)" +
                          clause + where + " GROUP BY l.amount", expected, params, lookup=right)

        left.write_text(encode(sample))
        right.write_text(encode(sample))
        check("SELECT e.event_id FROM events e JOIN lookup l ON l.event_id=e.event_id",
              [(MIN,), (0,), (1,), (1,), (1,), (1,), (MAX,)], lookup=right)
        for bad in ("SELECT amount" + join, "SELECT q.amount" + join,
                    "SELECT e.amount" + join.replace("lookup", "missing"),
                    "SELECT e.amount" + join.replace("lookup l", "lookup e"),
                    "SELECT e.amount" + join.replace("l.event_id", "e.event_id"),
                    "SELECT e.amount" + join.replace("e.event_id", "e.amount"),
                    "SELECT e.amount" + join.replace("LEFT", "FULL"),
                    "SELECT e.amount" + join + " WHERE l.event_id>=0 AND l.event_id<2",
                    "SELECT l.amount,COUNT(e.amount),COUNT(l.amount)" + join + " GROUP BY l.amount"):
            check(bad, lookup=right)
        check("SELECT COUNT(*)" + join)
        check("SELECT COUNT(*)" + join, lookup=right, options=["--lookup", str(right)])
        check("SELECT COUNT(*)" + join, lookup=right, options=["--dialect", "other"])
        check("SELECT COUNT(*)" + join, lookup=right, options=["--format", "other"])
        cast = "SELECT SUM(amount)::BIGINT FROM events WHERE event_id>=$1 AND event_id<$2"
        for profile in ("duckdb", "postgres"):
            options = ["--dialect", profile]
            check(cast, [(3,)], (0, 2), options=options)
            check(cast.replace("$2", "$1"), params=(0, 2), options=options)
            check(cast.replace("$2", "?"), params=(0, 2), options=options)
            top = "SELECT event_id,amount FROM events ORDER BY amount DESC LIMIT $1"
            check(top, [(1, None)] if profile == "postgres" else [(None, 8)], (1,), options=options)
        check(cast, params=(0, 2))
        check(cast.replace("$1", "?").replace("$2", "?"), params=(0, 2), options=["--dialect", "postgres"])

        rows = [(MIN, MAX), (0, -1), (1, None), (None, MIN), (1, 4)]
        sql = "SELECT event_id,amount FROM events ORDER BY amount DESC,event_id LIMIT 10"
        expected = [rows[i] for i in (0, 4, 1, 3, 2)]
        for snappy in (True, False):
            data = parquet(rows, snappy)
            pq.write_bytes(data)
            check(sql, expected, source=pq)
            filtered = ("SELECT event_id,amount FROM events WHERE event_id >= ? AND event_id < ? "
                        "ORDER BY amount DESC, event_id LIMIT ?")
            options = ["--parquet-pushdown"]
            check(filtered, [rows[i] for i in (4, 1, 2)], (0, 2, 10), pq, options=options)
            check(filtered, [], (3, -2, 10), pq, options=options)
            check(filtered, params=(0, 2), source=pq, options=options)
            check(sql, source=pq, options=options)
            check(filtered, params=(0, 2, 10), source=pq, lookup=right, options=options)
            check("SELECT event_id,COUNT(*) FROM events WHERE event_id>=0 AND event_id<2 "
                  "GROUP BY event_id", [(0, 1), (1, 2)], source=pq, options=options)
            check("SELECT COUNT(*)" + join, [(7,)], source=pq, lookup=pq)
            check("SELECT COUNT(*)" + join, [(8,)], source=left, lookup=pq)
            check("SELECT COUNT(*)" + join, [(7,)], source=pq, lookup=right)
            damaged = bytearray(data)
            damaged[35] ^= 1
            for bad in (data[:-1], data[1:], data[:4] + data[-8:], damaged,
                        data[:-8] + b"\xff"*4 + b"PAR1", data.replace(b"amount", b"badcol"),
                        parquet(rows, codec=6), parquet(rows, True, damage=True)):
                pq.write_bytes(bad)
                check(sql, source=pq)
        left.write_bytes(parquet(rows))
        check(sql, expected, options=["--format", "parquet"])
        left.write_text(encode([(1, MAX), (1, 1)]))
        right.write_text(encode([(1, 7)]))
        check("SELECT CAST(SUM(e.amount) AS BIGINT)" + join, lookup=right)
        check("SELECT l.amount,CAST(SUM(e.amount) AS BIGINT)" + join + " GROUP BY l.amount",
              lookup=right)
        left.write_text(encode([(1, MAX), (1, 1), (1, -1)]))
        check("SELECT CAST(SUM(e.amount) AS BIGINT)" + join, [(MAX,)], lookup=right)
    print(f"Passed {checks} join, profile and Parquet CLI checks.")


if __name__ == "__main__":
    main()
