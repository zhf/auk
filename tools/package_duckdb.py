"""Ship only the adapter, public headers, notice and self-contained examples."""
import os
from pathlib import Path
import platform
import shutil
import sys
import tempfile

from package import archive, run


def smoke(root):
    examples = {"duckdb_client.c": b"1 Paris 5\n1 Tokyo 10\n6 Tokyo 7\n",
                "duckdb_appender.c": b"rows=4 west_values=1 sum=8\n"}
    cc = os.environ.get("HOST_CC", "cc")
    for mode, args in (
        ("static", ["lib/libauk_duckdb.a"]),
        ("shared", ["-Llib", "-lauk_duckdb", f"-Wl,-rpath,{root/'lib'}"]),
    ):
        exe = root / ("check-" + mode)
        for source, expected in examples.items():
            run(cc, "-std=c17", "-Wall", "-Wextra", "-Werror", "-O2", "-Iinclude",
                Path("examples") / source, *args, "-pthread", "-lm", "-o", exe, cwd=root)
            actual = run(exe, cwd=root)
            if actual != expected:
                raise AssertionError((mode, source, actual))
        print(f"Extracted {mode} client passed")


def main(out, shared):
    dest = out / "release"
    dest.mkdir(exist_ok=True)
    version = run(out / "auk", "--version").decode().strip().split()[-1]
    suffix = f"{version}-{platform.system().lower()}-{platform.machine()}"
    source = Path("compat/duckdb")
    with tempfile.TemporaryDirectory(dir=dest) as scratch:
        folder = Path(scratch) / ("auk-duckdb-c-" + suffix)
        for name in ("lib", "include", "examples"):
            (folder / name).mkdir(parents=True)
        for name in ("duckdb.h", "auk_duckdb.h"):
            shutil.copy2(source / name, folder / "include")
        shutil.copy2("LICENSE", folder / "LICENSE")
        for name in ("README.md", "DUCKDB-LICENSE"):
            shutil.copy2(source / name, folder)
        shutil.copy2("examples/duckdb_client.c", folder / "examples")
        shutil.copy2("examples/duckdb_appender.c", folder / "examples")
        shutil.copy2(shared, folder / "lib")
        shutil.copy2(shared.with_suffix(".a"), folder / "lib")
        archive(folder, dest, verify=smoke)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2]).resolve(strict=True))
