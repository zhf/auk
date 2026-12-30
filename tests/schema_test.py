"""Typed snapshots, Unicode and disk-backed joins against independent oracles."""
from collections import defaultdict
import csv
from datetime import datetime, timezone
import io
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import zlib

from m3_test import parquet
from sql_contract import encode, MIN, MAX

EXE = str(Path(sys.argv[1]).resolve(strict=True))
checks = 0


def verify(ok, context):
    global checks
    if not ok:
        raise AssertionError(context)
    checks += 1


def run(*args, bad=False, warning=False, **kwargs):
    p = subprocess.run([EXE, *map(str, args)], capture_output=True, timeout=45, **kwargs)
    if bad:
        verify(p.returncode > 0 and not p.stdout and p.stderr, (args, p.returncode, p.stdout[:100]))
    else:
        verify(not p.returncode and (warning or not p.stderr), (args, p.returncode, p.stderr[:200]))
    return p


def query(path, sql, expected, *args):
    for flags in ([], ["--no-prune"]):
        p = run("query", "--input", path, "--sql", sql, *args, *flags,
                bad=expected is None, warning="--stats" in args)
        if expected is not None:
            actual = list(csv.reader(io.StringIO(p.stdout.decode("utf8"), newline="")))
            verify(actual == expected, (sql, actual[:6], expected[:6]))
    return p


def typed(tmp):
    samples = {
        "double": ("1.5", "-0.25", "1.5", "-0.25"),
        "boolean": ("TrUe", "false", "true", "false"),
        "text": ('"one, two"', "東京", '"one, two"', "東京"),
        "date": ("2000-02-29", "0001-01-01", "2000-02-29", "0001-01-01"),
        "timestamp": ("2024-03-01T00:00:00+08:00", "1969-12-31 23:59:59.1",
                      "2024-02-29T16:00:00.000000Z", "1969-12-31T23:59:59.100000Z"),
    }
    source = tmp / "events.csv"
    for kind, (first, second, a, b) in samples.items():
        path = tmp / (kind + ".teal")
        compact = tmp / ("compact-" + kind + ".teal")
        source.write_text(f"event_id,amount\n1,{first}\n2,\n3,{second}\n")
        run("create", path, "--amount-type", kind)
        run("append", path, "--input", source)
        run("append", path, "--input", source)
        info = run("info", path).stdout.decode()
        verify("format=2" in info and f"amount_type={kind}" in info and "generation=3" in info, info)
        output = f"event_id,amount\n1,{a}\n2,\n3,{b}\n1,{a}\n2,\n3,{b}\n".encode()
        original = path.read_bytes()
        verify(run("export", path).stdout == output, kind)
        run("compact", path, "--output", compact)
        verify(run("export", compact).stdout == output, kind)
        run("append", path, "--input", source, "--amount-type", "bigint", bad=True)
        verify(path.read_bytes() == original, "schema mismatch wrote data")
        # A new segment with a torn checksum must fall back to the previous generation.
        pos = struct.unpack_from("<Q", original, 24)[0]
        segment = struct.unpack_from("<Q", original, pos + 48 + 40)[0]
        broken = bytearray(original)
        broken[segment] ^= 1
        path.write_bytes(broken)
        recovered = run("export", path, warning=True)
        verify(recovered.stdout == f"event_id,amount\n1,{a}\n2,\n3,{b}\n".encode()
               and b"recovered" in recovered.stderr, "typed fallback")
        # Give a wrong schema a valid root CRC. Never silently reinterpret payloads.
        broken = bytearray(original)
        struct.pack_into("<I", broken, 12, 200)
        struct.pack_into("<I", broken, 4092, zlib.crc32(broken[:4092]))
        path.write_bytes(broken)
        run("info", path, bad=True)
        path.write_bytes(original)
        if kind == "text":
            # A malformed string must fail even with valid segment, manifest and root CRCs.
            broken = bytearray(original)
            broken[segment+50] = 0xff
            struct.pack_into("<I", broken, pos+48+40+36, zlib.crc32(broken[segment:pos]))
            struct.pack_into("<I", broken, 40, zlib.crc32(broken[pos:]))
            struct.pack_into("<I", broken, 4092, zlib.crc32(broken[:4092]))
            path.write_bytes(broken)
            verify(b"recovered" in run("info", path, warning=True).stderr, "invalid UTF-8 accepted")
            path.write_bytes(original)
    query(tmp/"date.teal", "SELECT MIN(amount), MAX(amount) FROM events",
          [["0001-01-01", "2000-02-29"]])
    query(tmp/"timestamp.teal", "SELECT COUNT(*) FROM events WHERE amount < TIMESTAMP '1970-01-01T00:00:00Z'",
          [["2"]])
    query(tmp/"text.teal", "SELECT COUNT(*) FROM events WHERE amount='東京'", [["2"]])


def unicode_and_dates(tmp):
    path = tmp / "values.csv"
    path.write_text('event_id,amount\n1,猫\n2,\n3,""\n4,"a,b"\n5,"say ""yes"""\n6,"line\nbreak"\n7,é\n')
    expected = [["1","猫"],["2","NULL"],["3",""],["4","a,b"],["5",'say "yes"'],
                ["6","line\nbreak"],["7","é"]]
    query(path, "SELECT event_id,amount FROM events WHERE TRUE", expected, "--amount-type","utf8")
    query(path, "SELECT event_id,COALESCE(amount,'it''s empty') FROM events WHERE amount IS NULL",
          [["2","it's empty"]],"--amount-type","text")
    query(path, "SELECT MIN(amount),MAX(amount),COUNT(amount) FROM events",
          [["","猫","6"]],"--amount-type","text")
    query(path, "SELECT amount FROM events WHERE amount='a,b'", [["a,b"]],"--amount-type","text")
    query(path, "SELECT event_id,amount FROM events ORDER BY amount LIMIT 3",
          [["3",""],["4","a,b"],["6","line\nbreak"]],"--amount-type","text")
    query(path, "SELECT AVG(amount) FROM events", None,"--amount-type","text")
    query(path, "SELECT amount+1 FROM events", None,"--amount-type","text")
    query(path, "SELECT amount=DATE '2000-01-01' FROM events", None,"--amount-type","text")
    for bad in [b'\xff', b'\xf4\x90\x80\x80', b'\xc0\x80', b'\xed\xa0\x80',
                b'\xe2\x82', b'bad\0text', b'"missing', b'"quoted"junk', b'extra,field']:
        path.write_bytes(b"event_id,amount\n1,"+bad+b"\n")
        query(path, "SELECT COUNT(*) FROM events", None,"--amount-type","text")
    for kind, invalid in [("date", ["2023-02-29", "1900-02-29", "0000-12-12", "2001-04-31", "2020-1-1"]),
                          ("timestamp", ["1970-01-01T24:00:00Z","2024-02-29T01:20:60Z",
                                         "2000-01-01T00:00:00.1234567Z","0001-01-01T00:00:00+01:00",
                                         "2000-01-01T00:00:00+14:01"])]:
        for value in invalid:
            path.write_text(f"event_id,amount\n1,{value}\n")
            query(path, "SELECT COUNT(*) FROM events", None,"--amount-type",kind)
    timestamps = ["1970-01-01T00:00:00Z","1969-12-31T23:59:59.999999Z",
                  "2000-01-01T01:00:00+01:00","2025-01-31T17:00:12.5-07:00"]
    path.write_text(encode(list(enumerate(timestamps))))
    expected = [[datetime.fromisoformat(t.replace("Z","+00:00").replace(".5-", ".500000-")).astimezone(timezone.utc)
                 .strftime("%Y-%m-%dT%H:%M:%S.%fZ")] for t in timestamps]
    query(path,"SELECT amount FROM events",expected,"--amount-type","timestamp")
    path.write_text("event_id,amount\n"+"1,猫\n2,a\n3,été\n"*6000)
    db = tmp/"many.teal"
    run("create",db,"--input",path,"--amount-type","text")
    run("append",db,"--input",path)
    verify(run("export",db).stdout.decode()=="event_id,amount\n"+"1,猫\n2,a\n3,été\n"*12000,
           "cross-block string storage")
    query(db,"SELECT amount,COUNT(*) FROM events GROUP BY amount",
          [["a","12000"],["été","12000"],["猫","12000"]])
    query(path,"SELECT amount FROM events WHERE event_id=1",[["猫"]]*6000,
          "--amount-type","text","--spill","--memory-limit","1024")
    distinct = [(i, f"東京 number {i}") for i in range(4100)]
    path.write_text(encode(distinct))
    query(path, "SELECT amount FROM events", [[v] for _,v in distinct],
          "--amount-type","text","--spill","--memory-limit","1024")


def disk_join(tmp):
    left, right = tmp/"l.csv", tmp/"r.csv"
    rng = random.Random(4813)
    a = [(None,3),(MAX,1),(MIN,8),(99999,None)] + [(rng.randrange(2000),i) for i in range(113)]
    b = [(None,0),(MIN,7),(MAX,-1)] + [(rng.randrange(2000),None if i%17==0 else i)
                                        for i in range(33000)]
    left.write_text(encode(a))
    right.write_text(encode(b))
    mapping = defaultdict(list)
    for k,v in b:
        if k is not None:
            mapping[k].append(v)
    for outer in (False, True):
        sql = "SELECT e.event_id,e.amount,l.amount FROM events e " + ("LEFT " if outer else "") + \
              "JOIN lookup l ON e.event_id=l.event_id"
        pairs = [(k,v,r) for k,v in a for r in mapping.get(k,[None] if outer else [])]
        expected = [["NULL" if v is None else str(v) for v in pair] for pair in pairs]
        query(left,sql,expected,"--lookup",right)
        query(left,sql,None,"--lookup",right,"--memory-limit","4096")
        p = query(left,sql,expected,"--lookup",right,"--memory-limit","4096","--spill","--stats")
        verify(int(p.stderr.split(b"join_bytes=")[1]) > 4096, "expected disk index")
    right.write_text("event_id,amount\n1,東京\n1,Paris\n2,\n,ignored\n")
    left.write_text("event_id,amount\n1,5\n2,10\n3,1\n")
    sql = " FROM events e LEFT JOIN lookup l ON e.event_id=l.event_id"
    options = ["--lookup",right,"--lookup-type","text","--spill","--memory-limit","4096"]
    query(left,"SELECT e.event_id,COALESCE(l.amount,'unknown')"+sql,
          [["1","東京"],["1","Paris"],["2","unknown"],["3","unknown"]], *options)
    query(left,"SELECT l.amount,CAST(SUM(e.amount) AS BIGINT)"+sql+" GROUP BY l.amount",
          [["Paris","5"],["東京","5"],["NULL","11"]], *options)
    right.write_text("event_id,amount\n")
    query(left,"SELECT COUNT(*)"+sql,[["3"]],*options)
    bad = tmp/"missing"
    run("query","--input",left,"--lookup",right,"--spill","--sql","SELECT COUNT(*)"+sql,
        env=dict(os.environ,TMPDIR=str(bad)),bad=True)
    pq = tmp/"right.parquet"
    pq.write_bytes(parquet([(1,50),(1,70),(None,2),(2,None)],snappy=True))
    query(left,"SELECT COUNT(l.amount)"+sql,[["2"]],"--lookup",pq,"--spill","--memory-limit","40")


def main():
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        typed(tmp)
        unicode_and_dates(tmp)
        disk_join(tmp)
    print(f"Passed {checks} typed storage and external join CLI checks.")


if __name__ == "__main__":
    main()
