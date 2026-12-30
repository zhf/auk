"""Run the same reader workload through two separately built C drivers."""
import argparse
import csv
import ctypes
import itertools
import math
import os
from pathlib import Path
import statistics
import subprocess
import sys

HEADER = "engine,trial,layout,query,readers,checks,p50_us,p95_us,p99_us,qps"
ENGINES = ("teal", "duckdb", "duckdb-default")
METRICS = ("p50_us", "p95_us", "p99_us", "qps")


def load_duckdb():
    try:
        import _duckdb
    except ImportError:
        sys.exit("The optional benchmark needs DuckDB 2.0.1. See docs/TOOLCHAIN.md.")
    lib = ctypes.CDLL(_duckdb.__file__, mode=ctypes.RTLD_GLOBAL)
    lib.duckdb_library_version.restype = ctypes.c_char_p
    version = lib.duckdb_library_version().decode().lstrip("v")
    if version != "2.0.1":
        sys.exit(f"Expected DuckDB 2.0.1, got {version}")
    return lib


def duckdb_trial(driver, samples, trial, defaults):
    lib = load_duckdb()  # Keep the C symbols available until the worker returns.
    handle = ctypes.CDLL(str(driver.resolve()))
    handle.run_readers.argtypes = [ctypes.c_int] * 3
    handle.run_readers.restype = ctypes.c_int
    return handle.run_readers(samples, trial, int(defaults))


def summarize(path, trials, samples):
    expected = set(itertools.product(ENGINES, ("ordered", "scattered"),
                                     ("range", "group32", "top10"), (1, 4, 16),
                                     range(1, trials + 1)))
    groups = {}
    with path.open() as f:
        for row in csv.DictReader(f):
            readers = int(row["readers"])
            key = (row["engine"], row["layout"], row["query"], readers)
            case = (*key, int(row["trial"]))
            values = [float(row[m]) for m in METRICS]
            if (case not in expected or int(row["checks"]) != readers * samples
                    or not all(math.isfinite(x) and x > 0 for x in values)
                    or not values[0] <= values[1] <= values[2]):
                sys.exit(f"Invalid reader result {row}")
            expected.remove(case)
            groups.setdefault(key, []).append(values)
    if expected:
        sys.exit(f"Missing {len(expected)} trial results")
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["engine", "layout", "query", "readers", *METRICS])
    for key, values in sorted(groups.items()):
        writer.writerow([*key, *(f"{statistics.median(v):.2f}" for v in zip(*values))])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=Path("build"))
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--samples", type=int, default=200)
    parser.add_argument("--duckdb-trial", type=int, help=argparse.SUPPRESS)
    parser.add_argument("--defaults", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not (1 <= args.samples <= 10000 and 1 <= args.trials <= 100):
        parser.error("samples must be 1..10000 and trials 1..100")
    driver = args.out / "duckbench.so"
    if args.duckdb_trial:
        return duckdb_trial(driver, args.samples, args.duckdb_trial, args.defaults)

    load_duckdb()
    flags = ["-dynamiclib", "-undefined", "dynamic_lookup"] if sys.platform == "darwin" else ["-shared"]
    subprocess.run([os.environ.get("HOST_CC", "cc"), "-O3", "-std=c17", "-fPIC", "-pthread",
                    "-DWITH_DUCKDB", *flags, str(Path(__file__).with_name("readers.c")),
                    "-o", str(driver)], check=True)
    path = args.out / "readers.csv"
    with path.open("w") as f:
        print(HEADER, file=f, flush=True)
        for trial in range(1, args.trials + 1):
            # Each process times just one engine. Rotate run order across trials.
            start = (trial - 1) % len(ENGINES)
            for engine in ENGINES[start:] + ENGINES[:start]:
                print(f"Trial {trial}/{args.trials} {engine}", file=sys.stderr)
                if engine == "teal":
                    cmd = [str(args.out / "readers"), str(args.samples), str(trial)]
                else:
                    cmd = [sys.executable, __file__, "--out", str(args.out), "--duckdb-trial",
                           str(trial), "--samples", str(args.samples)]
                    if engine == "duckdb-default":
                        cmd.append("--defaults")
                subprocess.run(cmd, stdout=f, check=True)
    summarize(path, args.trials, args.samples)


if __name__ == "__main__":
    sys.exit(main())
