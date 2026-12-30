"""Stateful story checks. Each request starts a new process."""
from datetime import date
from decimal import Decimal
from pathlib import Path
from tempfile import TemporaryDirectory
import csv
import fcntl
import json
import os
import subprocess
import sys


def test(auk, base, reference):
    root, session, exports = (base / name for name in ("inputs", "session", "exports"))
    for d in (root, session, exports):
        d.mkdir()
    env = {k: v for k, v in os.environ.items() if not k.startswith("AUK_AGENT_")}
    policy = dict(ROOT=root, SESSION=session, EXPORT_ROOT=exports)
    calls = 0

    def call(*args, error=None, **limits):
        nonlocal calls
        calls += 1
        grants = {f"AUK_AGENT_{k}": str(v) for k, v in {**policy, **limits}.items() if v is not None}
        p = subprocess.run([auk, *args], env={**env, **grants}, timeout=20, capture_output=True)
        assert p.returncode == int(bool(error)) and not p.stderr, (args, p)
        assert len(p.stdout) <= limits.get("OUTPUT", 4096)
        out = json.loads(p.stdout)
        if error:
            assert out["errors"][0]["code"] == error and "rows" not in out, (args, error, out)
        assert not list(session.glob(".auk-tmp-*")) and not list(exports.glob(".auk-tmp-*"))
        return out

    assert call("policy", SESSION_BYTES=65536)["session_bytes"] == 65536
    fd = os.open(session, os.O_RDONLY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        call("sql", "--keep-as", "blocked", "SELECT 1", error="SESSION_BUSY")
        assert call("sql", "SELECT 1")["rows"] == [["1"]]
    finally:
        os.close(fd)
    sql = "SELECT i AS id, i%7 AS k FROM range(12345) t(i) ORDER BY i"
    call("sql", "--keep-as", "sales", sql, SESSION=None, error="SESSION_REQUIRED")
    call("sql", "--keep-as", "sales", sql, SESSION=root, error="ACCESS_DENIED")
    call("sql", "--keep-as", "../escape", sql, error="INVALID_NAME")
    call("sql", "--keep-as", "sales", sql, OUTPUT=128, error="OUTPUT_LIMIT")
    call("sql", "--keep-as", "sales", sql, SESSION_BYTES=5000, error="SESSION_LIMIT")
    call("sql", "--keep-as", "sales", sql, WORK=30000, error="ROW_BUDGET")
    assert not list(session.iterdir())
    saved = call("sql", "--keep-as", "sales", sql, ROWS=3, MEMORY=8192, SCRATCH=20000000)
    assert saved["result"] == "sales" and saved["row_count"] == 12345 and saved["truncated"]
    assert saved["rows"] == [["0", "0"], ["1", "1"], ["2", "2"]]
    call("sql", "--keep-as", "sales", "SELECT 1", error="ALREADY_EXISTS")
    call("sql", "--keep-as", "less", sql, SESSION_BYTES=600000, error="SESSION_LIMIT")
    assert not (session / "less.aukres").exists()
    for flags in ([], ["--no-prune"]):
        assert call("sql", *flags, "SELECT COUNT(*),SUM(id) FROM sales WHERE k=4")["rows"] == [
            [str(len(range(4, 12345, 7))), str(sum(range(4, 12345, 7)))]]
    join = "SELECT COUNT(*) FROM sales x JOIN sales y ON x.id=y.id"
    assert call("sql", join)["rows"] == [["12345"]]
    stored = call("inspect", "sales")["tables"][0]
    assert stored["rows"] == 12345 and stored["kind"] == "kept"
    call("sql", "SELECT * FROM sales", MEMORY=10, error="RESOURCE_LIMIT")
    call("sql", "--keep-as", "duplicate", "SELECT id,id FROM sales", error="INVALID_SCHEMA")
    call("sql", "--keep-as", "summary", "SELECT k, SUM(id) AS total FROM sales GROUP BY k")
    assert call("sql", "SELECT SUM(total) FROM summary")["rows"] == [[str(sum(range(12345)))]]
    call("export", "sales", "--to", "../escape.csv", error="ACCESS_DENIED")
    call("export", "sales", "--to", "out.csv", EXPORT_ROOT=None, error="ACCESS_DENIED")
    call("export", "sales", "--to", "out.csv", EXPORT_ROOT=root, error="ACCESS_DENIED")
    call("export", "sales", "--to", "out.csv", EXPORT_BYTES=256, error="EXPORT_LIMIT")
    (exports / "link.csv").symlink_to(base / "private")
    call("export", "sales", "--to", "link.csv", error="ALREADY_EXISTS")
    assert not (base / "private").exists()
    assert call("export", "sales", "--to", "out.csv")["row_count"] == 12345
    call("export", "sales", "--to", "out.csv", error="ALREADY_EXISTS")
    with (exports / "out.csv").open(newline="") as f:
        assert list(csv.reader(f)) == [["id", "k"]] + [[str(i), str(i % 7)] for i in range(12345)]
    pq = call("export", "sales", "--to", "sales.parquet")
    assert pq["row_count"] == 12345 and pq["bytes"] == (exports / "sales.parquet").stat().st_size
    assert call("sql", "SELECT count(*),sum(id) FROM sales", ROOT=exports, SESSION=None)["rows"] == [
        ["12345", str(sum(range(12345)))]]

    path = root / "legacy.csv"
    path.write_text('code,returned,amount,note\n001,04/03/2024,"1,299.00",""\n'
                    '002,31/02/2024,12.99,oops\n003,2024-12-10,N/A,\n004,01/12/2024,"5,01.01",invalid\n')
    declare = ["table", "legacy", "--type", "returned=date(DD/MM/YYYY|YYYY-MM-DD)",
               "--type", "amount=decimal(12,2)", "--thousands", ",", "--null-token", "N/A"]
    call(*declare, "--type", "unknown=date", error="INVALID_SCHEMA")
    call(*declare, SESSION_BYTES=64, error="SESSION_LIMIT")
    assert call("inspect", "legacy.csv")["tables"][0]["columns"][1]["type"] == "VARCHAR"
    report = call(*declare)
    profile = call("inspect", "legacy.csv")["tables"][0]
    assert profile["kind"] == "declared" and profile["input"] == "legacy.csv" and profile["rejected"] == 2
    assert report["accepted"] == report["rejected"] == 2 and report["rejects"] == "legacy_rejects"
    assert call("sql", "SELECT * FROM legacy ORDER BY code")["rows"] == [
        ["001", "2024-03-04", "1299.00", ""], ["003", "2024-12-10", None, None]]
    rejected = call("sql", "SELECT * FROM legacy_rejects ORDER BY record_number")["rows"]
    assert rejected[0][:3] == ["3", "returned", "31/02/2024"] and rejected[1][:3] == ["5", "amount", "5,01.01"]
    assert json.loads(rejected[0][4]) == ["002", "31/02/2024", "12.99", "oops"]
    assert call("sql", "SELECT count(*) FROM legacy_rejects")["discovery_rows"] == 0
    call("export", "legacy", "--to", "legacy.parquet")
    call("sql", "--keep-as", "legacy", "SELECT 1", error="ALREADY_EXISTS")
    path.write_text("code,returned,amount,note\n004,31/12/2024,1.11,z\n")
    call("sql", "SELECT * FROM legacy", error="SOURCE_CHANGED")
    assert call("forget", "legacy")["forgotten"] == "legacy" and path.is_file()
    assert call(*declare)["accepted"] == 1
    assert call("sql", "SELECT count(*) FROM legacy_rejects")["rows"] == [["0"]]
    call("forget", "legacy")
    call("sql", "--keep-as", "legacy", "SELECT 1", error="ALREADY_EXISTS")

    detail = """SELECT i, CASE WHEN i%3=0 THEN NULL ELSE i%2=0 END AS flag,
                CASE WHEN i%5=0 THEN NULL ELSE '東京' END AS city,
                (i-50)::DECIMAL(20,2) AS price, DATE '2024-02-29' AS placed,
                TIMESTAMP '2024-02-29 12:34:56' AS ts FROM range(4099) t(i)"""
    call("sql", "--keep-as", "detail", detail)
    call("export", "detail", "--to", "detail.parquet", EXPORT_BYTES=100, error="EXPORT_LIMIT")
    call("export", "detail", "--to", "detail.parquet")
    call("sql", "--keep-as", "emptyset", "SELECT i FROM range(0) t(i)")
    assert call("export", "emptyset", "--to", "empty.parquet")["row_count"] == 0
    (root / "notes.csv").write_bytes(b'v\n"abc\x00x"\n""\n\n"a\n""b"\n')
    call("sql", "--keep-as", "texts", "SELECT v FROM notes", CELL=1)
    assert call("sql", "SELECT * FROM texts")["rows"][:3] == [["abc\x00x"], [""], [None]]
    call("export", "texts", "--to", "texts.csv")
    assert call("sql", "SELECT * FROM texts", ROOT=exports, SESSION=None)["rows"] == call(
        "sql", "SELECT * FROM texts")["rows"]
    if reference:
        import duckdb
        import pyarrow.parquet as reader
        data = reader.read_table(exports / "detail.parquet")
        assert data.num_rows == 4099 and data.column("price")[0].as_py() == Decimal("-50.00")
        assert data.column("placed")[0].as_py() == date(2024, 2, 29)
        assert reader.read_table(exports / "empty.parquet").num_rows == 0
        assert reader.read_table(exports / "legacy.parquet").column("note").to_pylist() == ["", None]
        with duckdb.connect() as db:
            ref = db.execute(detail).fetchall()
            assert ref == db.read_parquet(str(exports / "detail.parquet")).fetchall()
            assert db.read_parquet(str(exports / "sales.parquet")).fetchall() == [(i, i % 7) for i in range(12345)]

    data = session / "sales.aukres"
    raw = data.read_bytes()
    data.write_bytes(raw[:-1] + bytes([raw[-1] ^ 255]))
    call("sql", "SELECT count(*) FROM sales", error="CORRUPT")
    call("export", "sales", "--to", "bad.csv", error="CORRUPT")
    assert not (exports / "bad.csv").exists()
    data.write_bytes(raw)
    call("forget", "sales")
    call("forget", "sales", error="UNKNOWN_RESULT")
    assert call("sql", "SELECT count(*) FROM summary")["rows"] == [["7"]]
    print(f"Session tests passed {calls} separate processes, reference={reference}")


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        test(Path(sys.argv[1]).resolve(), Path(tmp), "--reference" in sys.argv)
