"""End-to-end replay from raw files with no original result files in scope."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

FIRST = """SELECT customer, MIN(placed) AS first_placed FROM orders
           WHERE status <> 'void' GROUP BY customer ORDER BY customer"""
COHORT = """SELECT f.customer, COUNT(*) FILTER (
            WHERE o.placed > f.first_placed AND o.placed <= f.first_placed + 60) AS repeats
            FROM first_order f JOIN orders o ON o.customer=f.customer
            WHERE f.first_placed >= DATE '2026-01-01' AND f.first_placed < DATE '2026-02-01'
              AND o.status <> 'void' GROUP BY f.customer ORDER BY f.customer"""
CHECKS = ["SELECT COUNT(*) = COUNT(DISTINCT customer) FROM cohort",
          """SELECT (SELECT COUNT(*) FROM cohort) = (SELECT COUNT(*) FROM first_order
             WHERE first_placed >= DATE '2026-01-01' AND first_placed < DATE '2026-02-01')"""]
ANSWER = """SELECT COUNT(*) AS customers, COUNT(*) FILTER (WHERE repeats > 0) AS returned,
            ROUND(100.0 * COUNT(*) FILTER (WHERE repeats > 0) / COUNT(*), 1) AS percent FROM cohort"""


def run(auk, folder, reference=False, capture=None):
    inputs, private, exports, replay = (folder / name for name in ("data", "store", "out", "review"))
    for path in (inputs, private, exports, replay):
        path.mkdir()
    orders = inputs / "orders.csv"
    orders.write_text("customer,placed,status\n1,2026-01-05,paid\n1,2026-01-11,paid\n2,2026-01-01,paid\n"
                      "3,2026-01-31,void\n4,2026-01-04,paid\n4,2026-03-05,paid\n")
    if reference:
        import duckdb
        with duckdb.connect() as db:
            db.execute("create table orders as select * from read_csv(?)", [str(orders)])
            db.execute("copy orders to ? (FORMAT PARQUET, COMPRESSION UNCOMPRESSED)",
                       [str(inputs / "orders.parquet")])
            orders.unlink()
            orders = inputs / "orders.parquet"
            db.execute("create table first_order as " + FIRST)
            db.execute("create table cohort as " + COHORT)
            for sql in CHECKS:
                assert db.execute(sql).fetchall() == [(True,)]
            assert db.execute(ANSWER).fetchall() == [(3, 2, 66.7)]
    policy = dict(ROOT=inputs, SESSION=private, EXPORT_ROOT=exports)
    env = {k: v for k, v in os.environ.items() if not k.startswith("AUK_AGENT_")}
    transcript = []

    def call(*args, error=None, **options):
        grants = {"AUK_AGENT_"+k: str(v) for k, v in {**policy, **options}.items() if v is not None}
        p = subprocess.run([auk, *args], env={**env, **grants}, capture_output=True, timeout=15)
        assert p.returncode == int(bool(error)) and not p.stderr, (args, p)
        assert len(p.stdout) <= options.get("OUTPUT", 4096)
        doc = json.loads(p.stdout)
        if error:
            assert doc["errors"][0]["code"] == error, (args, doc)
        else:
            assert "errors" not in doc, (args, doc)
        transcript.append({"args": args, "result": doc})
        assert not list(private.glob(".auk-*")) and not list(replay.glob(".auk-*"))
        return doc

    assert call("assert", "SELECT 1=1", SESSION=None)["passed"]
    for query, code in [("SELECT 1", "ASSERT_SHAPE"), ("SELECT true, true", "ASSERT_SHAPE"),
                        ("SELECT true WHERE false", "ASSERT_SHAPE"), ("SELECT true FROM range(2)", "ASSERT_SHAPE"),
                        ("SELECT NULL::BOOLEAN", "ASSERT_NULL"), ("SELECT false", "ASSERT_FALSE"),
                        ("DELETE FROM orders", "READ_ONLY")]:
        assert call("assert", "SELECT true", query, error=code)["step"] == 2
    assert not list(private.iterdir())
    assert call("sql", "SELECT round(1.25,1),round(-1.25,1),round(99.95::decimal(4,2),1)")["rows"] == [
        ["1.3", "-1.3", "100.0"]]
    call("sql", "--keep-as", "unrelated", "SELECT 1 AS x")
    call("assert", "SELECT x=1 FROM unrelated")
    start = len(transcript)
    call("sql", "--keep-as", "first_order", FIRST, ROWS=1)
    call("sql", "--keep-as", "cohort", COHORT, ROWS=1)
    assert call("assert", *CHECKS)["assertions"] == 2
    assert call("sql", "--keep-as", "answer", ANSWER)["rows"] == [["3", "2", "66.7"]]
    receipt = exports / "retention.receipt"
    doc = call("receipt", "answer", "--to", receipt.name)
    assert (doc["statements"], doc["assertions"], doc["inputs"]) == (3, 2, 1)
    parsed = [json.loads(line) for line in receipt.read_bytes().split(b'\n') if line]
    head, body = parsed[0], parsed[1:]
    version = subprocess.check_output([auk, "--version"], text=True).strip().split()[-1]
    assert head[:3] == ["auk-receipt-1", version, "answer"]
    assert head[3] == hashlib.sha256(receipt.read_bytes().split(b"\n", 1)[1]).hexdigest()
    assert body[0] == ["input", orders.name, hashlib.sha256(orders.read_bytes()).hexdigest()]
    assert [line[4] for line in body[1:]] == [FIRST, COHORT, *CHECKS, ANSWER]
    assert "unrelated" not in receipt.read_text()
    assert call("verify", receipt.name, SESSION=replay)["result_sha256"] == doc["result_sha256"]
    assert not list(replay.iterdir())
    if capture:
        capture.mkdir(exist_ok=True, parents=True)
        (capture / "transcripts.json").write_text(json.dumps(transcript[start:], indent=2)+"\n")
        (capture / receipt.name).write_bytes(receipt.read_bytes())
        (capture / orders.name).write_bytes(orders.read_bytes())
    call("receipt", "answer", "--to", receipt.name, error="ALREADY_EXISTS")
    call("receipt", "answer", "--to", "../x.receipt", error="INVALID_REQUEST")
    call("receipt", "answer", "--to", "small.receipt", EXPORT_BYTES=128, error="EXPORT_LIMIT")
    call("verify", "../retention.receipt", error="ACCESS_DENIED")
    call("verify", receipt.name, SESSION=replay, WORK=3, error="ROW_BUDGET")
    call("verify", receipt.name, SESSION=replay, SESSION_BYTES=128, error="SESSION_LIMIT")
    assert not (exports / "small.receipt").exists()
    (exports / "link.receipt").symlink_to(receipt)
    call("verify", "link.receipt", error="ACCESS_DENIED")
    call("forget", "first_order")
    call("forget", "cohort")
    # The final retained result carries the recipe after parents disappear.
    call("receipt", "answer", "--to", "again.receipt")
    assert receipt.read_bytes() == (exports / "again.receipt").read_bytes()
    call("forget", "answer")
    assert call("verify", receipt.name)["verified"]
    original = orders.read_bytes()
    orders.write_bytes(original+b"\n")
    call("verify", receipt.name, error="INPUT_CHANGED")
    orders.write_bytes(original)

    altered = exports / "altered.receipt"
    altered.write_bytes(receipt.read_bytes().replace(b"COUNT(*)", b"COUNT(1)", 1))
    call("verify", altered.name, error="RECEIPT_CHANGED")

    def changed(index, value, code):
        lines = [row[:] for row in body]
        lines[index][4] = value
        data = "".join(json.dumps(x, separators=(",", ":")).replace(r"\n", r"\u000a")+"\n" for x in lines).encode()
        altered.write_bytes(json.dumps(head[:3]+[hashlib.sha256(data).hexdigest()], separators=(",", ":")).encode()+b"\n"+data)
        call("verify", altered.name, error=code)
        assert orders.read_bytes() == original

    changed(-1, "SELECT 0 AS customers FROM cohort", "RESULT_CHANGED")
    changed(-1, "DELETE FROM orders", "READ_ONLY")
    changed(3, "SELECT false", "ASSERT_FALSE")
    (inputs / "legacy.csv").write_text("id,price\n1,1.23\n2,invalid\n")
    call("table", "legacy", "--type", "price=decimal(8,2)")
    call("sql", "--keep-as", "clean", 'SELECT SUM(price) AS "new total" FROM legacy')
    call("receipt", "clean", "--to", "clean.receipt")
    assert call("verify", "clean.receipt", SESSION=replay)["statements"] == 2
    # The result fingerprint covers rows and bytes outside the bounded JSON.
    call("sql", "--keep-as", "samples", "SELECT i,'a\"b' AS v FROM range(70) t(i)", ROWS=1, CELL=1)
    sample_hash = call("receipt", "samples", "--to", "samples.receipt")["result_sha256"]
    # Compute a typed result independently, including every undisplayed row.
    typed = bytearray(b"AUK_ROWS1\x02i\x00\x00\x00\x00v\x00\x03\x00\x00")
    for i in range(70):
        typed.extend(b"\0\0")
        x = 2*i
        if x >= 128:
            typed.append((x & 127) | 128)
            x >>= 7
        typed.append(x)
        typed.extend(b'\x03a"b')
    assert sample_hash == hashlib.sha256(typed).hexdigest()
    assert call("verify", "samples.receipt", SESSION=replay)["verified"]
    result_file = private / "samples.aukres"
    data = bytearray(result_file.read_bytes())
    at = data.index(b'a"b')
    data[at] ^= 1
    result_file.write_bytes(data)
    call("receipt", "samples", "--to", "damaged.receipt", error="CORRUPT")
    assert not (exports / "damaged.receipt").exists()
    print(f"Analysis checks passed {len(transcript)} requests, reference={reference}")


if __name__ == "__main__":
    with TemporaryDirectory() as directory:
        run(Path(sys.argv[1]).resolve(), Path(directory), "--reference" in sys.argv,
            Path(sys.argv[-1]) if "--capture" in sys.argv else None)
