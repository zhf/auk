"""Compare resident and external lookups with duplicates, unmatched and NULL keys."""
import csv
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    exe, meter = [Path(p).resolve(strict=True) for p in sys.argv[1:]]
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["lookup_rows", "trial", "mode", "peak_rss_bytes", "index_bytes", "process_ns"])
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        left, right = folder/"left.csv", folder/"right.csv"
        keys = [None if i % 37 == 0 else i * 31 % 100000 for i in range(32768)]
        with left.open("w") as f:
            print("event_id,amount", file=f)
            for i, key in enumerate(keys):
                print("" if key is None else key, i, sep=",", file=f)
        sql = ("SELECT COUNT(*),COUNT(l.amount),CAST(SUM(l.amount) AS BIGINT) "
               "FROM events e LEFT JOIN lookup l ON e.event_id=l.event_id")
        for n in (16384, 131072):
            index = {}
            with right.open("w") as f:
                print("event_id,amount", file=f)
                for i in range(n):
                    key = (i * 43) % 75000 if i % 101 else None
                    value = i % 107 - 53 if i % 11 else None
                    print("" if key is None else key, "" if value is None else value, sep=",", file=f)
                    if key is not None:
                        index.setdefault(key, []).append(value)
            matches = [v for key in keys for v in index.get(key, [None])]
            values = [v for v in matches if v is not None]
            expected = f"{len(matches)},{len(values)},{sum(values)}\n".encode()
            for trial in range(4):
                for disk in ([True, False] if trial % 2 else [False, True]):
                    cmd = [meter, exe, "query", "--input", left, "--lookup", right, "--sql", sql, "--stats"]
                    if disk:
                        cmd.extend(["--spill", "--memory-limit", "4096"])
                    p = subprocess.run(cmd, check=True, timeout=90, capture_output=True,
                                       env=dict(os.environ, TMPDIR=tmp))
                    if p.stdout != expected:
                        raise AssertionError((n, p.stdout, expected))
                    stats, usage = p.stderr.decode().splitlines()
                    metrics = dict(item.split("=") for item in stats.split())
                    size = int(metrics.get("join_bytes", 0))
                    if disk != (size > 4096):
                        raise AssertionError(stats)
                    rss, ns = map(int, usage.split())
                    if trial:
                        writer.writerow([n, trial, "disk" if disk else "memory", rss, size, ns])


if __name__ == "__main__":
    main()
