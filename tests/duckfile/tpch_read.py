"""Check the same physical database with Auk and DuckDB. No SQL rewriting."""
import csv
from decimal import Decimal
import hashlib
import io
import math
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))
import tpch

exe = Path(sys.argv[1]).resolve(strict=True)


def same(value, text):
    if value is None:
        return text == "NULL"
    if isinstance(value, float):
        return math.isclose(value, float(text), rel_tol=1e-12, abs_tol=1e-12)
    if isinstance(value, Decimal):
        return value == Decimal(text)
    return str(value) == text


with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "snapshot.duckdb"
    with tpch.reference(False) as writer:
        queries = dict(writer.execute("SELECT * FROM tpch_queries() ORDER BY query_nr").fetchall())
        assert list(queries) == list(range(1, 23))
        digest = hashlib.sha256("".join(queries.values()).encode()).hexdigest()
        assert digest == "88415ecb315ae9a9bacc467c7491a92c58cdc72cb7120ed32d34bfcb9ac3d2b1"
        escaped = str(path).replace("'", "''")
        writer.execute(f"ATTACH '{escaped}' AS demo")
        writer.execute("USE demo")
        writer.execute("CALL dbgen(sf=0.01)")
        writer.execute("CHECKPOINT")
    before = path.read_bytes()
    import duckdb
    with duckdb.connect(str(path), read_only=True, config={"threads": 1}) as reference:
        for nr, sql in queries.items():
            expected = reference.execute(sql).fetchall()
            data = subprocess.check_output([exe, "query", "--duckdb", path, "--dialect", "duckdb",
                                            "--sql", sql], text=True, timeout=120)
            actual = list(csv.reader(io.StringIO(data)))
            assert len(actual) == len(expected), (nr, len(actual), len(expected))
            for i, (a, b) in enumerate(zip(expected, actual)):
                assert len(a) == len(b) and all(same(x, y) for x, y in zip(a, b)), (nr, i, a, b)
    assert path.read_bytes() == before
print("Direct DuckDB file at SF 0.01 matched all 22 ordered answers, source bytes unchanged")
