"""Time fresh creators and readers, checking the complete result of each run."""
import csv
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def run(exe, *args):
    output = subprocess.check_output([exe, *args], timeout=60, text=True)
    return tuple(map(int, output.strip().split(",")))


def main():
    out = Path(sys.argv[1]).resolve()
    writer = csv.writer(sys.stdout, lineterminator="\n")
    writer.writerow(["trial", "block_rows", "db_bytes", "create_ns", "append_ns",
                     "reader", "exe_bytes", "open_ns", "query_ns", "process_ns", "scanned"])
    expected = sum(i % 1009 + 1 for i in range(523000, 527096) if i % 17)
    sizes = (16384, 65536, 131072)
    for trial in range(3):
        for block in sizes[trial:] + sizes[:trial]:
            with tempfile.TemporaryDirectory(dir=out) as tmp:
                path = Path(tmp) / "events.teal"
                create, append = run(out / "storage-write", path, str(block))
                readers = ["direct", "sql"]
                if trial % 2:
                    readers.reverse()
                for mode in readers:
                    exe = out / f"open-{mode}"
                    start = time.perf_counter_ns()
                    opened, query, rows, actual_block, scanned, matched, value = run(exe, path)
                    process = time.perf_counter_ns() - start
                    actual = rows, actual_block, scanned, matched, value
                    if actual != (1048576, block, block * 2, 4096, expected):
                        raise AssertionError(actual)
                    writer.writerow([trial+1, block, path.stat().st_size, create, append, mode,
                                     exe.stat().st_size, opened, query, process, scanned])


if __name__ == "__main__":
    main()
