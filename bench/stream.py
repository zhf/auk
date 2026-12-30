"""Measure fresh CLI memory and elapsed time with identical inputs per build."""
import argparse
import csv
import subprocess
from pathlib import Path
import sys
import tempfile


def run(meter, executable, path, lo, hi, pushdown, expected):
    args = [str(executable), "query", "--input", str(path), "--sql",
            "SELECT CAST(SUM(amount) AS BIGINT) FROM events WHERE event_id >= ? AND event_id < ?",
            "--bind", str(lo), "--bind", str(hi)]
    if pushdown:
        args.append("--parquet-pushdown")
    result = subprocess.run([meter, *args], timeout=60, capture_output=True, check=True)
    if result.stdout != f"{expected}\n".encode():
        raise RuntimeError((args, result.stdout, expected))
    rss, elapsed = map(int, result.stderr.split())
    return rss, elapsed


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("binary", type=Path)
    p.add_argument("--baseline", type=Path)
    p.add_argument("--meter", type=Path, default=Path("build/measure"))
    args = p.parse_args()
    builds = [("current", args.binary.resolve(strict=True))]
    if args.baseline:
        builds.append(("baseline", args.baseline.resolve(strict=True)))
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["build", "rows", "mode", "trial", "file_bytes", "peak_rss_bytes", "process_ns"])
    with tempfile.TemporaryDirectory() as tmp:
        # Use a separate process for generation to keep writer memory out of
        # the measured child and avoid inheriting its database worker pool.
        subprocess.run([sys.executable, "-c", """
import duckdb
if duckdb.__version__ != '2.0.1':
    raise RuntimeError('expected DuckDB 2.0.1')
with duckdb.connect() as db:
    db.execute('SET threads=1')
    for n in (1048576,4194304):
        for ext, opts in [('csv','FORMAT csv, HEADER'),
                          ('parquet','FORMAT parquet, COMPRESSION snappy, ROW_GROUP_SIZE 65536')]:
            db.execute(f"copy (select i as event_id, case when i%17=0 then NULL else i%1009-500 "
                       f"end as amount from range({n}) t(i)) to '{n}.{ext}' ({opts})")
"""], cwd=tmp, check=True)
        for n in (1048576, 4194304):
            lo, hi = n // 2, n // 2 + 4096
            expected = sum(i % 1009 - 500 for i in range(lo, hi) if i % 17)
            for mode in ["csv", "parquet", "pushdown"]:
                path = Path(tmp) / f"{n}.{'csv' if mode == 'csv' else 'parquet'}"
                for trial in range(4):
                    for label, exe in (builds if trial % 2 else builds[::-1]):
                        rss, ns = run(args.meter.resolve(strict=True), exe, path, lo, hi, mode == "pushdown", expected)
                        if trial:
                            writer.writerow([label, n, mode, trial, path.stat().st_size, rss, ns])


if __name__ == "__main__":
    main()
