"""Time the catalog CLI, packing, a saved plan and an external sort independently."""
import csv
import os
from pathlib import Path
import subprocess
import sys
import tempfile

exe, runtime, meter = [Path(x).resolve(strict=True) for x in sys.argv[1:]]
out = csv.writer(sys.stdout,lineterminator="\n")
out.writerow(["mode","trial","rows","file_bytes","plan_bytes","rss_bytes","elapsed_ns","spill_bytes"])
count = 131072
with tempfile.TemporaryDirectory() as tmp:
    root=Path(tmp)
    src=root/"data.csv"
    plan=root/"report.plan"
    data=root/"data.aukpack"
    expected=[0,0]
    with src.open("w") as f:
        print("id,department,units,paid",file=f)
        for i in range(count):
            paid = i%7 != 0
            units = i*13%101-50
            print(i,"department"+str(i%89),units,"true" if paid else "false",file=f,sep=",")
            if paid and i>=1024:
                expected[0]+=units
                expected[1]+=1
    scalar=f"{expected[0]},{expected[1]}\n".encode()
    sql="SELECT SUM(units), COUNT(*) FROM sales WHERE paid AND id>=?"
    csv_args=["--table",f"sales={src}","--schema","sales=bigint,text,bigint,boolean"]
    native_args=["--table",f"sales={data}"]
    bind=["--bind","1024","--memory-limit","32768"]
    order="SELECT id, units FROM sales ORDER BY units DESC, id LIMIT 100"
    top=sorted(((i,i*13%101-50) for i in range(count)),key=lambda r:(-r[1],r[0]))[:100]
    answer="".join(f"{i},{v}\n" for i,v in top).encode()
    def trial(mode,cmd,expected,number):
        p=subprocess.run([meter,*cmd],env=dict(os.environ,TMPDIR=tmp),timeout=120,capture_output=True,check=True)
        if p.stdout!=expected:
            raise AssertionError((mode,p.stdout[:100]))
        lines=p.stderr.decode().splitlines()
        rss,ns=map(int,lines[-1].split())
        metrics={} if len(lines)==1 else dict(item.split("=") for item in lines[0].split())
        if mode=="sort" and (int(metrics["spill_runs"])<2 or int(metrics["peak_bytes"])>32768):
            raise AssertionError(metrics)
        if number:
            out.writerow([mode,number,count,src.stat().st_size if mode=="csv" else data.stat().st_size,
                          plan.stat().st_size if mode in ("compile","runtime") else 0,
                          rss,ns,metrics.get("spill_bytes",0)])
    for n in range(4):
        plan.unlink(missing_ok=True)
        data.unlink(missing_ok=True)
        trial("pack",[exe,"pack",*csv_args,"--output",data],b"",n)
        trial("compile",[exe,"compile",*native_args,"--sql",sql,"--param","bigint","--output",plan],b"",n)
        jobs=[("csv",[exe,"query",*csv_args,"--sql",sql,*bind]),
              ("packed",[exe,"query",*native_args,"--sql",sql,*bind]),
              ("runtime",[runtime,"run",*native_args,"--plan",plan,*bind])]
        start=n%3
        for mode,cmd in jobs[start:]+jobs[:start]:
            trial(mode,[*cmd,"--stats"],scalar,n)
        trial("sort",[exe,"query",*native_args,"--sql",order,"--memory-limit","32768","--spill","--stats"],answer,n)
