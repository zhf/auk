"""Fresh CLI processes for a grouped distinct count, dense rank and QUALIFY."""
import csv
import os
from pathlib import Path
import subprocess
import sys
import tempfile

exe, meter = [Path(x).resolve(strict=True) for x in sys.argv[1:]]
sql = """SELECT department % 97 AS bucket, COUNT(DISTINCT code), SUM(amount),
                DENSE_RANK() OVER (ORDER BY SUM(amount) DESC) AS pos
         FROM (SELECT department, code, amount FROM orders WHERE active) AS filtered
         GROUP BY bucket QUALIFY pos <= 12 ORDER BY pos, bucket"""
count = 32768
output = csv.writer(sys.stdout, lineterminator="\n")
output.writerow(["mode","trial","rows","ns","rss_bytes","peak_bytes","runs","spill_bytes"])

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)/"orders.csv"
    totals, unique = {}, {}
    with path.open("w", encoding="ascii") as f:
        print("department,code,amount,active", file=f)
        for i in range(count):
            dept = i*31 % 257
            code = i*73 % 103 if i%13 else None
            amount = i*113 % 613 - 306
            active = i%5 != 0
            print(dept,code if code is not None else "",amount,str(active).lower(),file=f,sep=",")
            if active:
                group = dept%97
                totals[group] = totals.get(group,0) + amount
                values = unique.setdefault(group,set())
                if code is not None:
                    values.add(code)
    ranks = {total:i+1 for i,total in enumerate(sorted(set(totals.values()),reverse=True))}
    buckets = sorted(totals,key=lambda k:(ranks[totals[k]],k))
    expected = "".join(f"{k},{len(unique[k])},{totals[k]},{ranks[totals[k]]}\n"
                       for k in buckets if ranks[totals[k]]<=12).encode()
    for trial in range(4):
        for disk in (bool(trial%2),not trial%2):
            cmd = [meter,exe,"query","--table",f"orders={path}","--schema",
                   "orders=bigint,bigint,bigint,boolean","--sql",sql,"--stats"]
            if disk:
                cmd.extend(["--spill","--memory-limit","65536"])
            p = subprocess.run(cmd, capture_output=True, check=True, timeout=90, env=dict(os.environ,TMPDIR=tmp))
            if p.stdout != expected:
                raise AssertionError((disk,p.stdout[:160],expected[:160]))
            info, measured = p.stderr.decode().splitlines()
            stats = dict(pair.split("=") for pair in info.split())
            rss, ns = map(int,measured.split())
            if disk != bool(int(stats["spill_runs"])) or (disk and int(stats["peak_bytes"])>65536):
                raise AssertionError(stats)
            if trial:
                output.writerow(["disk" if disk else "memory",trial,count,ns,rss,stats["peak_bytes"],
                                 stats["spill_runs"],stats["spill_bytes"]])
