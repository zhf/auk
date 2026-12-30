"""Run the C adapter benchmark in isolated processes with identical input."""
import argparse
import csv
import ctypes
import os
from pathlib import Path
import statistics
import subprocess
import sys

from compare import load_duckdb

ROOT = Path(__file__).resolve().parents[1]
PHASES = ("insert_single", "prepare_release", "scalar", "range_8192", "range_1048576")


BATCH_PHASES = ("expression", "group", "group_expr", "join", "join_group")


NUMERIC_PHASES = ("floating_sum", "decimal_sum", "mixed_groups", "columns", "computed",
                  "columns_execute", "columns_fetch_release", "computed_execute", "computed_fetch_release")


TEXT_PHASES = ("text_equal", "text_groups", "text_join", "text_left", "text_columns")


ORDER_PHASES = ("sort", "top10", "expression_top", "text_top", "text_sort")


ANALYTICS_PHASES = ("distinct", "group_distinct", "ranks", "offsets", "frames", "join_distinct")


def worker(engine, path, client, trial):
    if engine.startswith("duckdb"):
        lib = load_duckdb()
    else:
        lib = ctypes.CDLL(path, mode=ctypes.RTLD_GLOBAL)
        lib.duckdb_library_version.restype = ctypes.c_char_p
    version = lib.duckdb_library_version().decode()
    if not engine.startswith("duckdb") and not version.startswith("Teal "):
        raise ValueError(f"Unexpected provider {version}")
    print(engine, version, trial, file=sys.stderr)
    driver = ctypes.CDLL(client)
    driver.run_trial.argtypes = [ctypes.c_int, ctypes.c_int]
    driver.run_trial.restype = ctypes.c_int
    return driver.run_trial(int(trial), engine == "duckdb-default")


HEADER = ["phase", "engine", "median_mean_us", "median_qps", "min_mean_us", "max_mean_us"]


def compare(out, library, trials, samples, name, combined=None):
    phases, driver, exe = {
        "appender": (("append_rows", "append_chunks"), "appender_api", "bench-appender-api"),
        "adapter": (PHASES, "duckdb_api", "bench-duckdb-api"),
        "batch": (BATCH_PHASES, "batch_api", "bench-batch-api"),
        "analytics": (ANALYTICS_PHASES, "analytics_api", "bench-analytics-api"),
        "order": (ORDER_PHASES, "order_api", "bench-order-api"),
        "text": (TEXT_PHASES, "text_api", "bench-text-api"),
        "numeric": (NUMERIC_PHASES, "numeric_api", "bench-numeric-api"),
    }[name]
    client = out / "compat" / (name + "-benchmark.so")
    flags = ["-dynamiclib", "-undefined", "dynamic_lookup"] if sys.platform == "darwin" else ["-shared"]
    subprocess.run([os.getenv("HOST_CC", "cc"), "-std=c17", "-O3", "-fPIC", "-Wall", "-Wextra",
                    "-Werror", "-DSHARED_CLIENT", f"-DTEAL_API_CALLS={samples}",
                    "-Ibench/reference/baseline", *flags,
                    f"bench/{driver}.c", "-o", client], cwd=ROOT, check=True)
    engines = ["teal", "duckdb", "duckdb-default", "teal-ftlc"]
    baseline = os.getenv("TEAL_BASELINE_LIB")
    if baseline:
        baseline = Path(baseline).resolve(strict=True)
        if baseline.samefile(library):
            raise ValueError("Use a separate build for the baseline")
        engines.append("baseline")
    results = {}
    with (out / (name + "-trials.csv")).open("w") as f:
        writer = csv.writer(f, lineterminator="\n")
        writer.writerow(["engine", "trial", "phase", "calls", "total_ns", "mean_us", "qps"])
        for trial in range(1, trials + 1):
            start = (trial - 1) % len(engines)
            for engine in engines[start:] + engines[:start]:
                if engine == "teal-ftlc":
                    cmd = [out / exe, str(trial)]
                else:
                    provider = baseline if engine == "baseline" else library
                    cmd = [sys.executable, "-B", __file__, "--worker", engine, provider, client, str(trial)]
                p = subprocess.run(cmd, check=True, stdout=subprocess.PIPE, text=True, timeout=180)
                expected = dict.fromkeys(phases, samples)
                if name == "adapter":
                    expected["insert_single"] = 8000
                for phase, n, ns in csv.reader(p.stdout.splitlines()):
                    n, ns = int(n), int(ns)
                    if expected.pop(phase, None) != n or ns <= 0:
                        raise ValueError(p.stdout)
                    writer.writerow([engine, trial, phase, n, ns, ns / n / 1e3, n * 1e9 / ns])
                    results.setdefault((engine, phase), []).append(ns / n / 1e3)
                if expected:
                    raise ValueError(f"Missing measurements {expected}")
                f.flush()
    writer = csv.writer(sys.stdout, lineterminator="\n")
    if combined is None:
        writer.writerow(HEADER)
    for phase in phases:
        for engine in engines:
            data = results[engine, phase]
            mid = statistics.median(data)
            row = [phase, engine, mid, statistics.median(1e6 / x for x in data), min(data), max(data)]
            if combined is not None:
                row = [name, 8000 if phase == "insert_single" else samples, *row]
                combined.writerow(row)
            writer.writerow(row)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--worker"]:
        sys.exit(worker(*sys.argv[2:]))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("library", type=Path)
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--samples", type=int, default=200)
    workload = parser.add_mutually_exclusive_group()
    workload.add_argument("--appender", dest="workload", action="store_const", const="appender")
    workload.add_argument("--batch", dest="workload", action="store_const", const="batch")
    workload.add_argument("--numeric", dest="workload", action="store_const", const="numeric")
    workload.add_argument("--text", dest="workload", action="store_const", const="text")
    workload.add_argument("--order", dest="workload", action="store_const", const="order")
    workload.add_argument("--analytics", dest="workload", action="store_const", const="analytics")
    workload.add_argument("--suite", type=int, nargs=6, metavar="CALLS")
    parser.set_defaults(workload="adapter")
    args = parser.parse_args()
    if not 1 <= args.samples <= 10000:
        parser.error("samples must be between 1 and 10000")
    if not 1 <= args.trials <= 100:
        parser.error("trials must be between 1 and 100")
    out = args.out.resolve(strict=True)
    library = args.library.resolve(strict=True)
    if args.suite:
        if not all(1 <= n <= 10000 for n in args.suite):
            parser.error("suite samples must be between 1 and 10000")
        suites = ("adapter", "batch", "numeric", "text", "order", "analytics")
        with (out / "suite-summary.csv").open("w") as f:
            writer = csv.writer(f, lineterminator="\n")
            header = ["suite", "calls", *HEADER]
            writer.writerow(header)
            csv.writer(sys.stdout, lineterminator="\n").writerow(header)
            for name, samples in zip(suites, args.suite):
                compare(out, library, args.trials, samples, name, writer)
    else:
        compare(out, library, args.trials, args.samples, args.workload)
