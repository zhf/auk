"""Stage identical files and alternate two builds of the file benchmark."""
import ctypes
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import duckdb

from compare import load_duckdb


def main():
    lib = load_duckdb()
    exe = Path(sys.argv[1]).resolve(strict=True)
    source = Path(__file__).resolve().with_name("files.c")
    flags = ["-dynamiclib", "-undefined", "dynamic_lookup"] if sys.platform == "darwin" else ["-shared"]
    print("engine,codec,trial,phase,calls,total_ns", flush=True)
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        subprocess.run([os.environ.get("HOST_CC", "cc"), "-O3", "-std=c17", "-fPIC", "-DWITH_DUCKDB",
                        *flags, str(source), "-o", "driver.so"], check=True)
        driver = ctypes.CDLL(str(Path("driver.so").resolve()))
        driver.run_files.argtypes = [ctypes.c_int, ctypes.c_char_p]
        driver.run_files.restype = ctypes.c_int
        for codec in ("uncompressed", "snappy"):
            with duckdb.connect() as db:
                db.execute("SET threads=1")
                db.execute("COPY (SELECT i % 65536 AS event_id, (i % 65536) % 1009 + 1 AS amount "
                           "FROM range(1048576) t(i)) TO 'events.parquet' "
                           f"(FORMAT parquet, COMPRESSION {codec})")
                db.execute("COPY (SELECT i AS event_id, i + 1 AS amount FROM range(0,65536,2) t(i)) "
                           f"TO 'lookup.parquet' (FORMAT parquet, COMPRESSION {codec})")
                db.execute("COPY (SELECT i AS event_id, i % 1009 + 1 AS amount "
                           "FROM range(1048576) t(i)) TO 'ordered.parquet' "
                           f"(FORMAT parquet, COMPRESSION {codec}, ROW_GROUP_SIZE 122880)")
            for trial in range(1, 4):
                if trial % 2:
                    subprocess.run([exe, str(trial), codec], check=True)
                if driver.run_files(trial, codec.encode()):
                    sys.exit("DuckDB driver failed")
                if not trial % 2:
                    subprocess.run([exe, str(trial), codec], check=True)


if __name__ == "__main__":
    main()
