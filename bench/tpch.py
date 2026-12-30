"""Pinned DuckDB TPC-H workload for development. No SQL rewriting."""

import argparse
import csv
import math
import os
import statistics
from decimal import Decimal
import gzip
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / "build/duckdb-extensions"
VERSION = "2.0.1"
TABLES = ("region", "nation", "supplier", "customer", "part", "partsupp", "orders", "lineitem")


def reference(install):
    import duckdb

    if duckdb.__version__ != VERSION:
        raise RuntimeError(f"Expected DuckDB {VERSION}, found {duckdb.__version__}")
    db = duckdb.connect(":memory:", config={"extension_directory": str(CACHE), "threads": 1})
    if install:
        platform = db.execute("PRAGMA platform").fetchone()[0]
        path = Path("v" + VERSION, platform, "tpch.duckdb_extension")
        target = CACHE / path
        if not target.is_file():
            target.parent.mkdir(exist_ok=True, parents=True)
            url = "https://extensions.duckdb.org/" + path.as_posix() + ".gz"
            payload = subprocess.check_output(
                ["curl", "-fsSL", "--retry", "2", "--max-time", "90", url], timeout=300
            )
            with tempfile.TemporaryDirectory(dir=target.parent) as d:
                pending = Path(d) / target.name
                pending.write_bytes(gzip.decompress(payload))
                # LOAD verifies the signature and platform before publishing the file.
                db.execute("LOAD '" + str(pending).replace("'", "''") + "'")
                pending.replace(target)
                return db
    # DuckDB checks its extension signature at load time.
    db.execute("LOAD tpch")
    return db


def fixtures(folder, sf, install=False):
    db = reference(install)
    folder.mkdir(parents=True, exist_ok=True)
    queries = dict(db.execute("SELECT * FROM tpch_queries() ORDER BY query_nr").fetchall())
    if sorted(queries) != list(range(1, 23)):
        raise RuntimeError("Unexpected query inventory")
    digest = hashlib.sha256("".join(queries.values()).encode()).hexdigest()
    if digest != "88415ecb315ae9a9bacc467c7491a92c58cdc72cb7120ed32d34bfcb9ac3d2b1":
        raise ValueError("pinned SQL changed")
    db.execute(f"CALL dbgen(sf={sf})")
    counts = {}
    with (folder / "schema.tsv").open("w") as f:
        for table in TABLES:
            fields = db.execute("DESCRIBE " + table).fetchall()
            counts[table] = db.execute("SELECT COUNT(*) FROM " + table).fetchone()[0]
            types = ",".join(t[1].lower().replace(" ", "") for t in fields)
            ddl = ",".join(t[0] + " " + t[1] for t in fields)
            print(table, counts[table], types, ddl, sep="\t", file=f)
            file = str(folder / (table + ".csv")).replace("'", "''")
            db.execute(f"COPY {table} TO '{file}' (FORMAT CSV, HEADER true)")
    for nr, sql in queries.items():
        (folder / f"q{nr}.sql").write_text(sql)
    print("DuckDB", VERSION, "SF", sf, "query SHA256", digest, counts, file=sys.stderr)
    db.close()
    return counts


def worker(provider, client, samples, first, last, memory, workers="1"):
    import ctypes as c

    defaults = provider == "duckdb-default"
    reference = defaults or provider == "duckdb"
    if reference:
        import _duckdb

        provider = _duckdb.__file__
    lib = c.CDLL(provider, mode=c.RTLD_GLOBAL)
    lib.duckdb_library_version.restype = c.c_char_p
    version = lib.duckdb_library_version().decode()
    if reference and version.lstrip("v") != VERSION:
        raise RuntimeError(version)
    print(version, file=sys.stderr)
    driver = c.CDLL(client)
    driver.run_tpch.argtypes = [c.c_void_p, c.c_int, c.c_int, c.c_int, c.c_char_p, c.c_int, c.c_char_p]
    driver.run_tpch.restype = c.c_int
    reg = None if reference else lib.teal_duckdb_register_file
    return driver.run_tpch(reg, int(samples), int(first), int(last), memory.encode(), defaults, workers.encode())


def parse(text, phases=None, *, query=None):
    cases = {}
    for line in text.splitlines():
        kind, *values = line.split("\t")
        if kind in ("open_ns", "load_ns", "peak_bytes", "load_peak_bytes",
                    "open_rss_bytes", "load_rss_bytes", "end_rss_bytes"):
            if phases is not None:
                if kind in phases or len(values) != 1 or int(values[0]) < (0 if kind == "open_ns" else 1):
                    raise ValueError(f"invalid {kind}")
                phases[kind] = int(values[0])
        elif kind in ("prepare_ns", "first_ns"):
            if kind in case or len(values) != 1 or int(values[0]) < 0:
                raise ValueError(f"invalid {kind}")
            case[kind] = int(values[0])
        elif kind == "query":
            nr = int(values[0])
            if nr in cases:
                raise ValueError(f"duplicate query {nr}")
            case = {"runs": [], "ns": []}
            cases[nr] = case
        elif kind == "types":
            run = {"types": values, "rows": []}
            case["runs"].append(run)
        elif kind == "row":
            if len(values) != len(run["types"]):
                raise ValueError("wrong field count")
            run["rows"].append([None if v == "-" else bytes.fromhex(v).decode() for v in values])
        elif kind == "ns":
            case["ns"].append(int(values[0]))
        elif kind in ("prepare", "execute"):
            case["error"] = kind + " " + bytes.fromhex(values[0]).decode()
        else:
            raise ValueError(line)
    if sorted(cases) != ([query] if query is not None else list(range(1, 23))):
        raise ValueError("incomplete query run")
    return cases


def check_values(actual, expected):
    """Return the first difference, allowing rounding only on DOUBLE outputs."""
    if len(actual["types"]) != len(expected["types"]):
        return "column count"
    if len(actual["rows"]) != len(expected["rows"]):
        return f"row count {len(actual['rows'])} vs {len(expected['rows'])}"
    for j, (u, v) in enumerate(zip(actual["types"], expected["types"])):
        if u != v and not (
            u.startswith("19(") and v.startswith("19(") and u.split(",")[1] == v.split(",")[1]
        ):
            return f"column {j + 1} type {u} vs {v}"
    for i, (a, b) in enumerate(zip(actual["rows"], expected["rows"])):
        for j, (x, y, t) in enumerate(zip(a, b, expected["types"])):
            if x == y:
                continue
            if x is not None and y is not None:
                if t == "11" and math.isclose(float(x), float(y), rel_tol=1e-12, abs_tol=1e-12):
                    continue
                if t.startswith("19(") and Decimal(x) == Decimal(y):
                    continue
            return f"row {i + 1} column {j + 1}: {x!r} vs {y!r}"
    return None


def phase_summary(dest, info, phases):
    """Keep trial-level setup costs separate from per-query execution times."""
    with (dest / "phases.csv").open("w") as f:
        writer = csv.writer(f, lineterminator="\n")
        writer.writerow(["engine", "trials", "load_ms", "prepare_ms", "sum_query_ms", "peak_mib",
                         "sum_first_ms"])
        if any(q["errors"] for q in info.values()):
            return
        for name in dict.fromkeys(x["engine"] for x in phases):
            runs = [x for x in phases if x["engine"] == name]
            load = statistics.median(x["load_ns"] for x in runs)
            prep = statistics.median(x["prepare_ns"] for x in runs)
            peak = statistics.median(x["peak_bytes"] for x in runs)
            times = [q["timings_ns"].get(name) for q in info.values()]
            total = ""
            if all(times):
                ns = sum(statistics.median(map(statistics.mean, trials)) for trials in times)
                total = f"{ns / 1e6:.4f}"
            first = sum(statistics.median(q["first_ns"][name]) for q in info.values())
            writer.writerow([name, len(runs), f"{load / 1e6:.4f}", f"{prep / 1e6:.4f}",
                             total, f"{peak / 1048576:.2f}", f"{first / 1e6:.4f}"])


def memory_summary(dest, phases):
    """Report trial medians. Live RSS is available on the macOS shared client."""
    fields = ("open_rss_bytes", "load_rss_bytes", "load_peak_bytes", "end_rss_bytes", "peak_bytes")
    with (dest / "memory.csv").open("w") as f:
        writer = csv.writer(f, lineterminator="\n")
        writer.writerow(["engine", "trials", "open_ms", *(k.replace("_bytes", "_mib") for k in fields)])
        for name in dict.fromkeys(x["engine"] for x in phases):
            runs = [x for x in phases if x["engine"] == name]
            elapsed = statistics.median(x["open_ns"] for x in runs)
            values = [
                f"{statistics.median(x[k] for x in runs) / 1048576:.2f}" if k in runs[0] else ""
                for k in fields
            ]
            writer.writerow([name, len(runs), f"{elapsed / 1e6:.6f}", *values])


def compare(args):
    out = args.out.resolve(strict=True)
    library = args.library.resolve(strict=True)
    dest = out / "tpch" / ("sf-" + str(args.scale))
    folder = dest / "data"
    counts = fixtures(folder, args.scale)
    # Keep the same eight inputs and pinned SQL inventory. Isolate the
    # focused report so it cannot overwrite a complete suite's results.
    first, last = 1, 22
    if args.query is not None:
        first = last = args.query
        dest = dest / f"q{args.query}"
        dest.mkdir(exist_ok=True)
    client = dest / "client.so"
    link = (
        ["-dynamiclib", "-undefined", "dynamic_lookup"] if sys.platform == "darwin" else ["-shared"]
    )
    subprocess.run(
        [
            os.getenv("HOST_CC", "cc"),
            "-std=c17",
            "-O3",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fPIC",
            "-DSHARED_CLIENT",
            "-Ibench/reference/baseline",
            *link,
            "bench/tpch_client.c",
            "-o",
            client,
        ],
        cwd=ROOT,
        check=True,
    )
    providers = ["duckdb"]
    if args.teal_build != "ftlc":
        providers.append("teal")
    if args.teal_build != "shared":
        providers.append("ftlc")
    libraries = {"duckdb": "duckdb", "teal": library}
    if args.duckdb_default:
        providers.append("duckdb-default")
        libraries["duckdb-default"] = "duckdb-default"
    if baseline := os.getenv("TEAL_BASELINE_LIB"):
        libraries["baseline"] = Path(baseline).resolve(strict=True)
        providers.append("baseline")
    if args.no_prune:
        providers.append("unpruned")
    parallel = {}
    limit = args.matched_workers or args.teal_workers
    if args.matched_workers:
        parallel = {f"{name}-{limit}": name for name in providers}
        providers = list(parallel)
    elif limit > 1:
        parallel = {f"{name}-{limit}": name for name in providers if name in ("teal", "ftlc")}
        providers.extend(parallel)
    reference_rows = {}
    phases = []
    info = {i: {"timings_ns": {}, "first_ns": {}, "errors": {}} for i in range(first, last + 1)}
    for trial in range(args.trials):
        start = trial % len(providers)
        for name in providers[start:] + providers[:start]:
            print(f"trial {trial + 1}/{args.trials}, {name}", file=sys.stderr, flush=True)
            opts = [str(args.samples), str(first), str(last), args.memory]
            build = parallel.get(name, name)
            workers = str(limit if name in parallel else 1)
            if build in ("ftlc", "unpruned"):
                cmd = [out / "tpch-client", *opts, str(int(name == "unpruned")), workers]
            else:
                cmd = [
                    sys.executable,
                    "-B",
                    Path(__file__).resolve(),
                    "--worker",
                    libraries[build],
                    client,
                    *opts,
                    workers,
                ]
            result = subprocess.run(
                cmd, cwd=folder, stdout=subprocess.PIPE, timeout=args.timeout, check=True
            )
            metrics = {}
            cases = parse(result.stdout.decode(), metrics, query=args.query)
            # Peak RSS covers the whole worker, including startup, load and reporting.
            phases.append({
                "engine": name, "trial": trial + 1,
                "prepare_ns": sum(c["prepare_ns"] for c in cases.values()),
                **metrics,
            })
            for nr, case in cases.items():
                record = info[nr]
                if "error" in case:
                    record["errors"][name] = case["error"]
                    continue
                if (
                    len(case["runs"]) != args.samples + 1
                    or len(case["ns"]) != args.samples
                    or any(n <= 0 for n in case["ns"])
                ):
                    raise ValueError(f"incomplete Q{nr}")
                if build == "duckdb" and trial == 0:
                    reference_rows[nr] = case["runs"][0]
                    record["rows"] = len(reference_rows[nr]["rows"])
                record.setdefault("types", {})[name] = case["runs"][0]["types"]
                for run in case["runs"]:
                    error = (
                        check_values(run, reference_rows[nr])
                        if nr in reference_rows
                        else "no reference"
                    )
                    if error:
                        record["errors"][name] = error
                        break
                record["first_ns"].setdefault(name, []).append(case["first_ns"])
                if args.samples:
                    record["timings_ns"].setdefault(name, []).append(case["ns"])
    (dest / "results.json").write_text(
        json.dumps({
            "scale": str(args.scale), "tables": counts, "queries": info,
            "memory": args.memory, "samples": args.samples, "phases": phases,
        }, indent=2) + "\n"
    )
    passed = 0
    with (dest / "summary.csv").open("w") as f:
        writers = [csv.writer(stream, lineterminator="\n") for stream in [sys.stdout, f]]
        header = ["query", "rows", "status", "type_metadata"] + [name + "_us" for name in providers]
        for w in writers:
            w.writerow(header)
        for nr, record in info.items():
            errors = record["errors"]
            types = record.get("types", {})
            if not errors:
                passed += 1
            same = all(t == types.get(providers[0]) for t in types.values())
            row = [
                nr,
                record.get("rows", ""),
                "failed" if errors else "matched",
                "unverified" if errors else "equal" if same else "decimal_width",
            ]
            for name in providers:
                times = record["timings_ns"].get(name)
                if errors or not times:
                    row.append("")
                else:
                    row.append(f"{statistics.median(statistics.mean(t) for t in times) / 1000:.2f}")
            for w in writers:
                w.writerow(row)
            if errors:
                print(f"Q{nr} {errors}", file=sys.stderr)
    phase_summary(dest, info, phases)
    memory_summary(dest, phases)
    print(f"{passed}/{len(info)} queries matched, details in {dest}", file=sys.stderr)
    return int(passed != len(info))


def main():
    if sys.argv[1:2] == ["--worker"]:
        return worker(*sys.argv[2:])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path, nargs="?")
    parser.add_argument("library", type=Path, nargs="?")
    parser.add_argument("--install", action="store_true")
    parser.add_argument("--scale", type=Decimal, default=Decimal("0.01"))
    parser.add_argument("--query", type=int, choices=range(1, 23),
                        help="run one numbered query after loading all tables")
    parser.add_argument("--samples", type=int, default=3)
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--memory", default="2048MiB")
    parser.add_argument("--no-prune", action="store_true")
    limits = parser.add_mutually_exclusive_group()
    limits.add_argument("--teal-workers", type=int, choices=range(1, 17), default=1,
                        help="also run Teal with this many workers for eligible aggregates")
    limits.add_argument("--matched-workers", type=int, choices=range(1, 17),
                        help="use the same thread cap for DuckDB and Teal")
    parser.add_argument("--duckdb-default", action="store_true",
                        help="also run DuckDB with its default thread count")
    parser.add_argument("--teal-build", choices=("both", "shared", "ftlc"), default="both",
                        help="select the optimized Teal build(s) to compare")
    parser.add_argument("--timeout", type=int, default=600)
    args = parser.parse_args()
    if args.install:
        reference(True).close()
        print("Verified DuckDB TPC-H extension under", CACHE)
        return 0
    if args.matched_workers and (args.duckdb_default or args.no_prune):
        parser.error("--matched-workers requires a run without default-thread or unpruned controls")
    if not args.out or not args.library:
        parser.error("provide an output directory and shared library")
    if not args.scale.is_finite() or args.scale <= 0 or args.samples < 0 or args.trials < 1:
        parser.error("invalid scale, sample count or trial count")
    return compare(args)


if __name__ == "__main__":
    sys.exit(main())
