"""Offline checks against byte-for-byte upstream DuckDB storage fixtures."""
import csv
import gzip
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent
BASE = ROOT / "duckdb/data/storage/corrupt"


def sources():
    with (ROOT / "checkpoints.tsv").open(encoding="utf-8") as stream:
        cases = list(csv.DictReader(stream, delimiter="\t"))
    actual = {p.name for p in BASE.glob("*.db.gz")}
    if not cases or len(cases) != len(actual) or {c["file"] for c in cases} != actual:
        raise ValueError("checkpoint inventory differs from manifest")
    for case in cases:
        name = case["file"]
        if hashlib.sha256((BASE / name).read_bytes()).hexdigest() != case["sha256"]:
            raise ValueError(f"{name} checksum mismatch")
        if not re.fullmatch(r"-|\w+", case["table"]) or case["expect"] not in ("ok", "corrupt"):
            raise ValueError(f"{name} invalid checkpoint expectation")
    return cases


def unpack(name):
    with gzip.open(BASE / name) as stream:
        data = stream.read(2**21 + 1)
    if len(data) > 2**21:
        raise ValueError(f"{name} too large")
    return data


def check(exe, directory, case):
    name, table = case["file"], case["table"]
    path = directory / "snapshot.duckdb"
    data = unpack(name)
    path.write_bytes(data)

    def run(*args, corrupt=False, expected=None):
        p = subprocess.run([exe, *args], capture_output=True, timeout=10)
        if corrupt:
            valid = (p.returncode == 1 and not p.stdout and len(p.stderr.splitlines()) == 1
                     and p.stderr.startswith(b"auk: database corruption"))
        else:
            valid = p.returncode == 0 and not p.stderr and (expected is None or p.stdout == expected)
        if not valid:
            raise ValueError(f"{name} {args} exit {p.returncode}: {p.stderr[:240]!r} {p.stdout[:100]!r}")
        if path.read_bytes() != data or list(directory.iterdir()) != [path]:
            raise ValueError(f"{name} snapshot or directory changed")

    # Some invalid metadata is rejected during attachment. For the remaining
    # cases require a successful catalog read before forcing physical decoding.
    corrupt = case["expect"] == "corrupt"
    run("duckdb-info", path, corrupt=table == "-" and corrupt)
    if table != "-":
        sql = f'SELECT * FROM "{table}"' if corrupt else "SELECT sum(a) IS NOT NULL FROM t;"
        for flags in ([], ["--no-prune"]):
            run("query", "--duckdb", path, "--sql", sql, *flags, corrupt=corrupt, expected=b"true\n")


if __name__ == "__main__":
    cases = sources()
    with tempfile.TemporaryDirectory() as tmp:
        for case in cases:
            check(sys.argv[1], Path(tmp), case)
    errors = sum(case["expect"] == "corrupt" for case in cases)
    print(f"DuckDB upstream checkpoints: {errors} corrupt, {len(cases) - errors} readable, files unchanged")
