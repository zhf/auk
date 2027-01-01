"""Build fixtures with the native CLI, then verify adapter opens are read-only."""
from pathlib import Path
import subprocess
import sys
import tempfile

cli, client = (Path(s).resolve(strict=True) for s in sys.argv[1:])
with tempfile.TemporaryDirectory() as d:
    folder = Path(d)
    native = folder / "data.auk"
    pack = folder / "data.aukpack"
    damaged = folder / "tail.auk"
    foreign = folder / "untouched.duckdb"
    subprocess.run([cli, "create", native, "--input", "examples/events.csv"], check=True)
    subprocess.run([cli, "pack", "--table", "events=examples/events.csv", "--output", pack], check=True)
    damaged.write_bytes(native.read_bytes() + b"uncommitted")
    foreign.write_bytes(b"foreign file sentinel")
    valid = folder / "blocks.csv"
    bad = folder / "bad.csv"
    header = b"id,label,placed,amount,active\r\n"
    # A doubled quote straddles the first 64 KiB read boundary.
    prefix = header + b'0,"'
    first = prefix + b"x" * (65535-len(prefix)) + b'""value\nend",2024-02-29,1.25,true\r\n'
    rows = [f'{i},"tag, {i % 3}",1999-12-31,-0.01,FALSE\r\n'.encode() for i in range(1,8190)]
    payload = first + b"".join(rows) + b'8190,"",2000-01-01,3.50,true\r\n8191,,2000-01-02,9.25,false'
    valid.write_bytes(payload)
    bad.write_bytes(payload + b"\r\n8192,bad,2000-02-29,1.234,true\n")
    bulk, late, split = (folder / name for name in ("bulk.csv", "late.csv", "split.csv"))
    # Later partitions introduce labels absent from the sample. Each batch
    # must translate its own label codes before publication.
    def record(i):
        label = f"tag-{i % 19 + (i // 8000) * 100}"
        detail = f'"item,{i:06d} ""detail"""'
        if i in (776, 20560):
            detail = '""' if i == 776 else ''
        if i == 21888:
            label = ''
        return f"{i},{label},{detail},1.25".encode()

    data = b"id,label,detail,amount\r\n" + b"\r\n".join(record(i) for i in range(32001))
    bulk.write_bytes(data)
    late.write_bytes(data + b"\r\n32001,bad,suffix,1.234\n")
    # The physical LF following the midpoint lies inside a quoted value.
    split.write_bytes(b'id,detail\n1,"' + b'a' * 310000 + b'\n' + b'b' * 290000 + b'"\r\n2,last')
    widths = folder / "widths.csv"
    # Each partition has fewer than 256 distinct tags, but the merged
    # dictionary crosses that boundary. The extra column grows locally.
    numbers = {440: "", 441: -(2**31), 442: 2**31-1, 443: 2**31,
               9801: -(2**31)-1, 20001: -(2**63), 28666: 2**63-1}
    with widths.open("w", encoding="utf8", newline="") as f:
        f.write("id,num,price,tag,detail,placed\n")
        for i in range(32768):
            num = numbers.get(i, i-128)
            price = "-21474836.49" if i == 513 else "000001.25"
            tag = "" if i % 997 == 0 else f"tag-{i//8192}-{i%100:02}"
            detail = f"東京-{0 if i < 512 else i%390:03}"
            f.write(f"{i:05},{num},{price},{tag},{detail},2000-02-29\r\n")
    groups = folder / "groups.csv"
    with groups.open("w", encoding="utf8", newline="") as f:
        f.write("id,ref,city,kind,qty\n")
        for i in range(70013):
            f.write(f"{i-35000},{(i*13)%70013-35000},c{i%3},k{i%5},{i%97-48}\n")
    sources = (native, pack, damaged, foreign, valid, bad, bulk, late, split, widths, groups)
    original = {path: path.read_bytes() for path in sources}
    subprocess.run([client,*original], check=True,timeout=90)
    if {p:p.read_bytes() for p in folder.iterdir()} != original:
        raise AssertionError("the adapter modified a source file")
