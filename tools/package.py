"""Build local, self-tested developer preview archives. No network or installation."""
import gzip
import hashlib
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile


def run(*args, cwd=None):
    return subprocess.run(args, cwd=cwd, check=True, timeout=60, capture_output=True).stdout


def archive(folder, dest, verify):
    path = dest / (folder.name + ".tar.gz")
    with tempfile.NamedTemporaryFile(dir=dest, delete=False) as raw:
        temp=Path(raw.name)
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as gz:
            with tarfile.open(fileobj=gz, mode="w") as tar:
                for source in sorted(folder.rglob("*")):
                    if not source.is_file():
                        continue
                    info = tar.gettarinfo(str(source), str(source.relative_to(folder.parent)))
                    info.uid=info.gid=info.mtime=0
                    info.uname=info.gname=""
                    info.mode=0o755 if source.parent.name=="bin" or source.name=="bootstrap.sh" else 0o644
                    with source.open("rb") as f:
                        tar.addfile(info,f)
    try:
        with tempfile.TemporaryDirectory(dir=dest) as d:
            with tarfile.open(temp) as tar:
                for item in tar:
                    if not item.isfile() or not item.name.startswith(folder.name+"/") or ".." in Path(item.name).parts:
                        raise ValueError("invalid archive member")
                    target=Path(d)/item.name
                    target.parent.mkdir(exist_ok=True,parents=True)
                    with tar.extractfile(item) as f:
                        target.write_bytes(f.read())
                    target.chmod(item.mode)
            verify(Path(d)/folder.name)
        temp.chmod(0o644)
        os.replace(temp,path)
    finally:
        temp.unlink(missing_ok=True)
    digest=hashlib.sha256(path.read_bytes()).hexdigest()
    path.with_name(path.name+".sha256").write_text(digest+"  "+path.name+"\n")
    print(path,path.stat().st_size,"bytes",digest)


def smoke(root):
    runner = root/"bin"/"auk-runtime"
    flags = ["--table","sales=examples/sales.aukpack","--table","stores=examples/stores.aukpack"]
    expected = 'Singapore,55.98,2\n"Paris, France",18.50,1\n東京,15.00,2\n'.encode()
    for extra in ([],["--spill","--memory-limit","512"]):
        actual=run(runner,"run",*flags,"--plan","examples/revenue.plan","--bind","date:2026-01-01",*extra,cwd=root)
        if actual!=expected:
            raise AssertionError(actual)
    ranked = 'Singapore,2,55.98,1\n"Paris, France",1,18.50,2\n'.encode()
    for extra in ([],["--spill","--memory-limit","1024"]):
        actual=run(runner,"run",*flags,"--plan","examples/ranked_sales.plan",
                   "--bind","date:2026-01-01","--bind","2",*extra,cwd=root)
        if actual!=ranked:
            raise AssertionError(actual)
    for threshold, code in [(1, 3), (2, 0)]:
        result = subprocess.run([runner, "run", *flags, "--plan", "examples/watch.plan", "--header",
                                 "--bind", f"threshold={threshold}", "--bind", "since=2026-01-01",
                                 "--exit-code-if-rows"], cwd=root, capture_output=True, timeout=60)
        wanted = (root/"examples/watch.csv").read_bytes() if code else b"store,n\n"
        if result.returncode != code or result.stdout != wanted or result.stderr:
            raise AssertionError(result)
    if (root/"bin"/"auk").exists():
        actual=run(root/"bin"/"auk","query",*flags,"--sql",(root/"examples"/"revenue.sql").read_text(),
                   "--bind","date:2026-01-01",cwd=root)
        if actual!=expected:
            raise AssertionError(actual)


def main(dest):
    exe=dest/"auk"
    version=run(exe,"--version").decode().strip().split()[-1]
    suffix=f"{version}-{platform.system().lower()}-{platform.machine()}"
    suffixes = {".md", ".sql", ".csv", ".h", ".c", ".cc", ".cpp", ".inc", ".sh", ".sha256"}
    suffixes.update({".py", ".pyi", ".typed", ".test", ".json", ".toml", ".in"})
    suffixes.update({".js", ".mjs", ".cjs", ".ts", ".mts"})
    with tempfile.TemporaryDirectory(dir=dest) as scratch:
        runtime=Path(scratch)/("auk-runtime-"+suffix)
        (runtime/"bin").mkdir(parents=True)
        (runtime/"examples").mkdir()
        shutil.copy2("LICENSE", runtime/"LICENSE")
        shutil.copy2(dest/"auk-runtime",runtime/"bin"/"auk-runtime")
        flags=[]
        for table,types in [("sales","bigint,bigint,date,decimal(12,2),bigint"),("stores","bigint,text")]:
            path=runtime/"examples"/(table+".aukpack")
            run(exe,"pack","--table",f"{table}=examples/{table}.csv","--schema",table+"="+types,"--output",path)
            flags+=["--table",table+"="+str(path)]
        shutil.copy2("examples/watch.csv",runtime/"examples/watch.csv")
        run(exe,"compile",*flags,"--sql",Path("examples/watch.sql").read_text(),
            "--param","since:date","--param","threshold:bigint","--header",
            "--example","since=2026-01-01","--example","threshold=1","--expect","examples/watch.csv",
            "--output",runtime/"examples/watch.plan")
        plan=runtime/"examples/revenue.plan"
        run(exe,"compile",*flags,"--sql",Path("examples/revenue.sql").read_text(),"--param","date","--output",plan)
        run(exe,"compile",*flags,"--dialect","duckdb","--sql",Path("examples/ranked_sales.sql").read_text(),
            "--param","date","--param","bigint","--output",runtime/"examples/ranked_sales.plan")
        print("CLI",exe.stat().st_size,"runtime",(dest/"auk-runtime").stat().st_size,"plan",plan.stat().st_size)
        (runtime/"README.md").write_text(
            "# Auk runtime "+version+"\n\n[aukdb.com](https://aukdb.com)\n\nRun the supplied revenue plan from this directory.\n\n"
            +'`'*3+"sh\n./bin/auk-runtime run --table sales=examples/sales.aukpack \\\n"
            "  --table stores=examples/stores.aukpack --plan examples/revenue.plan \\\n"
            "  --bind date:2026-01-01 --header\n"+'`'*3+"\n\n"
            "To rank cities by revenue, switch the plan to examples/ranked_sales.plan and "
            "append --bind 2 to retain the two highest ranks.\n\n"
            "For an alert, use examples/watch.plan with the sales table, --bind since=2026-01-01, "
            "--bind threshold=1 and --exit-code-if-rows. Exit 3 means there are results, 0 means no rows "
            "and 1 means an error. See examples/watch.csv for the output with --header.\n\n"
            "Use the matching Auk compiler to prepare other plans. Keep original source files and SQL. "
            "The preview formats can change between releases.\n")
        archive(runtime,dest,smoke)
        full=Path(scratch)/("auk-"+suffix)
        shutil.copytree(runtime,full)
        shutil.copy2(exe,full/"bin"/"auk")
        # Include the optional benchmark sources and fixtures, keeping
        # dependency installations and local results out of the archive.
        extras = ["README.md", "Makefile", ".editorconfig", ".clang-format", ".github/workflows/preview.yml",
                  "bench/reference/requirements.txt"]
        skip = {".venv", "local", "build", "__pycache__", "node_modules", "dist"}
        files = [Path(name) for name in extras]
        for folder in ("docs", "src", "include", "examples", "tests", "tools", "compat", "bindings", "bench"):
            for path in Path(folder).rglob("*"):
                if not skip.isdisjoint(path.parts) or path.is_symlink() or not path.is_file():
                    continue
                if (path.name in ("LICENSE", "DUCKDB-LICENSE") or path.suffix in suffixes or
                        path == Path("tests/duckfile/checkpoints.tsv") or
                        path.match("tests/duckfile/duckdb/data/storage/corrupt/*.db.gz")):
                    files.append(path)
        for path in files:
            (full / path).parent.mkdir(exist_ok=True, parents=True)
            shutil.copy2(path, full / path)
        (full/"README.md").write_text(
            "# Auk developer preview "+version+"\n\nThe prebuilt CLI and runtime are in `bin/`. "
            "See [the catalog guide](docs/CATALOG.md) for usage and scope. "
            "The source tree includes the tests and the optional [reference tools](bench/reference/).\n\n"
            +Path("README.md").read_text())
        archive(full,dest,smoke)


if __name__=="__main__":
    main(Path(sys.argv[1]).resolve(strict=True))
