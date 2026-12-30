"""Fresh-process wall time and peak RSS for a raw local CSV. No model time."""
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


def sample(command, cwd):
    with tempfile.TemporaryFile() as output:
        start = perf_counter_ns()
        p = subprocess.Popen(command, cwd=cwd, stdout=output,
                             env={k: v for k, v in os.environ.items() if not k.startswith("AUK_AGENT_")})
        _, status, stats = os.wait4(p.pid, 0)
        p.returncode = os.waitstatus_to_exitcode(status)
        ns = perf_counter_ns() - start
        output.seek(0)
        data = output.read()
        if p.returncode:
            raise RuntimeError((command, data))
    return (ns, stats.ru_maxrss * (1 if sys.platform == "darwin" else 1024), data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--rows", type=int, default=100000)
    parser.add_argument("--trials", type=int, default=15)
    args = parser.parse_args()
    binary = args.binary.resolve()
    query = "SELECT count(*) FROM sales WHERE placed >= DATE '2026-03-01' AND status='paid'"
    schema = "sales=bigint,date,text,decimal(12,2)"
    legacy = ["query", "--table", "sales=sales.csv", "--schema", schema, "--sql", query]
    cases = {"startup": [binary, "--version"], "policy": [binary, "policy"],
             "inspect": [binary, "inspect"], "sql_infer": [binary, "sql", query],
             "sql_typed": [binary, "sql", "--schema", schema, query], "query": [binary, *legacy]}
    if args.baseline:
        cases["previous_startup"] = [args.baseline.resolve(), "--version"]
        cases["previous_query"] = [args.baseline.resolve(), *legacy]
    writer = csv.writer(sys.stdout)
    writer.writerow(["case", "trial", "rows", "elapsed_ns", "peak_bytes", "output_bytes"])
    timings = {k: [] for k in cases}
    with tempfile.TemporaryDirectory() as directory:
        expected = 0
        with (Path(directory) / "sales.csv").open("w") as f:
            print("id,placed,status,price", file=f)
            for i in range(args.rows):
                day = "2026-03-07" if i % 2 else "2026-02-01"
                status = "paid" if i % 5 else "void"
                print(f"{i},{day},{status},{i % 200}.05", file=f)
                expected += day >= "2026-03-01" and status == "paid"
        names = list(cases)
        for trial in range(args.trials):
            offset = trial % len(names)
            for name in names[offset:] + names[:offset]:
                ns, rss, data = sample(cases[name], directory)
                if name.startswith("sql_"):
                    assert json.loads(data)["rows"] == [[str(expected)]]
                elif name.endswith("query"):
                    assert int(data.strip()) == expected
                elif name == "inspect":
                    assert json.loads(data)["tables"][0]["rows"] == args.rows
                elif name == "policy":
                    assert json.loads(data)["read_only"]
                else:
                    assert data.startswith(b"Auk ")
                writer.writerow([name, trial + 1, args.rows, ns, rss, len(data)])
                timings[name].append((ns, rss))
    for name, runs in timings.items():
        print(f"{name} {median(r[0] for r in runs)/1e6:.3f} ms, "
              f"{median(r[1] for r in runs)/1048576:.2f} MiB", file=sys.stderr)


if __name__ == "__main__":
    main()
