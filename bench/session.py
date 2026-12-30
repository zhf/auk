"""Measure retention, a later filtered query and full export in separate CLI processes."""
import argparse
import csv
import json
import os
from pathlib import Path
from statistics import median
import subprocess
import sys
import tempfile
from time import perf_counter_ns


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--rows", type=int, default=371905)
    parser.add_argument("--trials", type=int, default=6)
    args = parser.parse_args()
    if args.rows < 1 or args.trials < 1:
        parser.error("rows and trials must be positive")
    builds = {"auk": args.binary.resolve()}
    if args.baseline:
        builds["baseline"] = args.baseline.resolve()
    writer = csv.writer(sys.stdout)
    writer.writerow(["build", "trial", "operation", "rows", "wall_ns", "preview_bytes", "file_bytes"])
    timings = {}
    for trial in range(args.trials):
        order = list(builds) if trial % 2 == 0 else list(reversed(builds))
        for name in order:
            with tempfile.TemporaryDirectory() as root:
                folder = Path(root)
                session, exports = folder / "store", folder / "out"
                session.mkdir()
                exports.mkdir()
                env = {k: v for k, v in os.environ.items() if not k.startswith("AUK_AGENT_")}
                env.update(AUK_AGENT_ROOT=root, AUK_AGENT_SESSION=str(session), AUK_AGENT_EXPORT_ROOT=str(exports))
                query = (f"SELECT i AS customer, (i%1000)::DECIMAL(18,2) AS total, i%23 AS orders "
                         f"FROM range({args.rows}) t(i)")
                cases = {
                    "keep": ["sql", "--keep-as", "totals", query],
                    "filter": ["sql", "SELECT COUNT(*) FROM totals WHERE orders>=10"],
                    "parquet": ["export", "totals", "--to", "totals.parquet"],
                }
                for op, argv in cases.items():
                    start = perf_counter_ns()
                    result = subprocess.run([builds[name], *argv], env=env, capture_output=True, check=True)
                    elapsed = perf_counter_ns() - start
                    doc = json.loads(result.stdout)
                    if op == "filter":
                        expected = sum(i % 23 >= 10 for i in range(args.rows))
                        assert doc["rows"] == [[str(expected)]]
                    else:
                        assert doc["row_count"] == args.rows
                    path = exports / "totals.parquet" if op == "parquet" else session / "totals.aukres"
                    writer.writerow([name, trial+1, op, args.rows, elapsed, len(result.stdout), path.stat().st_size])
                    timings.setdefault((name, op), []).append(elapsed)
    for (name, op), values in timings.items():
        print(f"{name} {op} {median(values)/1e6:.2f} ms", file=sys.stderr)


if __name__ == "__main__":
    main()
