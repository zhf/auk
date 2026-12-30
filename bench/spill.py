"""Verify complete output while measuring in-memory and external execution."""
import csv
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def measure(meter, exe, data, sql, expected, budget, scratch):
    cmd = [meter, exe, "query", "--input", data, "--sql", sql,
           "--spill", "--memory-limit", str(budget), "--stats"]
    proc = subprocess.run(cmd, capture_output=True, timeout=120, check=True,
                          env=dict(os.environ, TMPDIR=str(scratch)))
    if proc.stdout != expected:
        raise AssertionError((sql, proc.stdout[:200], expected[:200]))
    stats, usage = proc.stderr.decode().splitlines()
    fields = {name: int(value) for name, value in (word.split("=") for word in stats.split())}
    if fields["rows"] != expected.count(b"\n"):
        raise AssertionError(fields)
    if (budget == 65536) != (fields["spill_runs"] > 0 and fields["spill_bytes"] > 0):
        raise AssertionError(fields)
    if list(scratch.iterdir()):
        raise AssertionError("unreleased scratch file")
    rss, ns = map(int, usage.split())
    return fields["rows"], fields["spill_runs"], fields["spill_bytes"], rss, ns


def main():
    exe, meter = [Path(arg).resolve(strict=True) for arg in sys.argv[1:]]
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["phase", "trial", "budget", "rows", "runs", "written_bytes", "peak_rss_bytes", "ns"])
    with tempfile.TemporaryDirectory() as tmp:
        data = Path(tmp) / "events.csv"
        scratch = Path(tmp) / "scratch"
        scratch.mkdir()
        sums = {}
        rows = []
        with data.open("w") as handle:
            print("event_id,amount", file=handle)
            for i in range(262144):
                key = (i * 9973) % 65536
                amount = (i * 113) % 65537 - 32000
                print(key, amount, sep=",", file=handle)
                sums[key] = sums.get(key, 0) + amount
                rows.append((key, amount))
        groups = "".join(f"{k},{v}\n" for k, v in sorted(sums.items())).encode()
        rows.sort(key=lambda pair: (-pair[1], pair[0]))
        top = "".join(f"{k},{v}\n" for k, v in rows[:32768]).encode()
        for name, sql, expected in [
            ("group", "SELECT event_id, CAST(SUM(amount) AS BIGINT) FROM events "
                      "GROUP BY event_id HAVING COUNT(*) = 4 ORDER BY event_id", groups),
            ("top", "SELECT event_id,amount FROM events ORDER BY amount DESC,event_id LIMIT 32768", top)
        ]:
            for trial in range(4):
                budgets = [64 * 1024 * 1024, 65536]
                if trial % 2:
                    budgets.reverse()
                for budget in budgets:
                    results = measure(meter, exe, data, sql, expected, budget, scratch)
                    if trial:
                        writer.writerow([name, trial, budget, *results])


if __name__ == "__main__":
    main()
