"""Run identical client objects with either Teal or DuckDB in clean processes."""
import ctypes
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
UPSTREAM = ROOT / "bench/reference/baseline"
ADAPTER = ROOT / "compat/duckdb"


def api_names():
    functions = re.findall(r"^DUCKDB_C_API\s+[^;]+?\b(duckdb_\w+)\s*\(",
                           (ADAPTER/"duckdb.h").read_text(), re.M)
    if len(set(functions)) != 151:
        raise AssertionError(f"unexpected API inventory of {len(set(functions))} functions")
    return functions


def worker(provider, directory):
    reference = provider == "duckdb"
    if reference:
        import _duckdb
        provider = _duckdb.__file__
    # Loading only one provider per process also catches missing link symbols.
    library = ctypes.CDLL(provider, mode=ctypes.RTLD_GLOBAL)
    library.duckdb_library_version.restype = ctypes.c_char_p
    version = library.duckdb_library_version().decode()
    if reference and version.lstrip("v") != "2.0.1":
        raise RuntimeError(f"unexpected DuckDB reference version {version}")
    print(version, file=sys.stderr)
    functions = api_names()
    for fn in functions:
        getattr(library, fn)
    print(f"Checked {len(functions)} symbols", file=sys.stderr)
    for name, entry in [("example", "sample_main"), ("appender", "sample_main"), ("client", "run_client"), ("upstream", "run_cases")]:
        handle = ctypes.CDLL(str(directory / (name+".so")))
        run = getattr(handle, entry)
        run.restype = ctypes.c_int
        run.argtypes = []
        if run():
            raise RuntimeError(f"{name} failed")


def check_inputs():
    pinned = {
        HERE / "values.inc": "b1300c111071ad87f70a81ba907fc251144342c044d1808e3af763a1a14005a8",
        HERE / "additional.inc": "6466ee6ae482b5528585c0d44806d6b5a728ffcba9227335a54f813e3331a580",
        UPSTREAM / "duckdb.h": "1c79e6def4d34d0053d0976b292dd7ca558355dd62cd9d6242ff0cf3dfdd1f99",
        HERE / "cases.inc": "4ceda51d407037e9199aac277139bf492f6eb56b6979628d8cf91fcf3b654967",
    }
    for path, expected in pinned.items():
        if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
            raise AssertionError(f"unexpected contents of {path}")
    clients = "".join((HERE / name).read_text() for name in ("client.c","cases.inc","additional.inc","values.inc"))
    calls = set(re.findall(r"\b(duckdb_\w+)\s*\(", clients))
    missing = set(api_names()) - calls
    if missing:
        raise AssertionError(f"no client call for {sorted(missing)}")


def main(out, library):
    check_inputs()
    directory = out.resolve() / "compat/test"
    directory.mkdir(exist_ok=True, parents=True)
    cc, cxx = os.getenv("HOST_CC","cc"),os.getenv("HOST_CXX","c++")
    check = ["-Wall","-Wextra","-Werror","-I",str(UPSTREAM)]
    # Type-check every definition against the upstream declarations.
    subprocess.run([cc,"-std=c17",*check,"-Iinclude","-Isrc","-I",str(ADAPTER),
                    "-fsyntax-only",*sorted(ADAPTER.glob("*.c"))],check=True,cwd=ROOT)
    flags = ["-dynamiclib","-undefined","dynamic_lookup"] if sys.platform=="darwin" else ["-shared"]
    for name, source in [("client",HERE/"client.c"),("example",ROOT/"examples/duckdb_client.c"),
                         ("appender",ROOT/"examples/duckdb_appender.c"),("upstream",HERE/"upstream.cc")]:
        command = [cxx,"-std=c++17"] if source.suffix == ".cc" else [cc,"-std=c17"]
        define = "-Dmain=sample_main" if name in ("example", "appender") else "-DSHARED_CLIENT"
        subprocess.run([*command,*check,"-O2","-fPIC",*flags,define,source,
                        "-o",directory/(name+".so")],check=True)
    outputs = []
    for provider in ("duckdb",str(library.resolve(strict=True))):
        p = subprocess.run([sys.executable,"-B",__file__,"--worker",provider,directory],
                           stdout=subprocess.PIPE,timeout=120,check=True)
        outputs.append(p.stdout)
    if outputs[0]!=outputs[1]:
        raise AssertionError(outputs)
    print(outputs[0].decode(),end="")
    print("Same C and C++ clients passed against both providers.")


if __name__=="__main__":
    if sys.argv[1]=="--worker":
        worker(sys.argv[2],Path(sys.argv[3]))
    else:
        main(Path(sys.argv[1]),Path(sys.argv[2]))
