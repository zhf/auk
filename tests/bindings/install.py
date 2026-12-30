"""Build targets install release artifacts into empty, offline consumer projects."""

import importlib.util
import os
import platform
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
root = Path(sys.argv[1]).resolve()
language = sys.argv[2]
folder = root / "bindings" / language
env = dict(os.environ)
for key in ("PYTHONPATH", "NODE_PATH", "PYTHONHOME"):
    env.pop(key, None)


def run(*argv, **kwargs):
    subprocess.run(argv, check=True, timeout=300, cwd=tmp, env=env, **kwargs)


def install_wheel(wheel):
    python = tmp / "env/bin/python"
    if importlib.util.find_spec("ensurepip"):
        run(sys.executable, "-m", "venv", "env")
        installer = [python, "-m", "pip"]
    else:
        # Some Linux distributions split ensurepip into a separate package.
        run(sys.executable, "-m", "venv", "--without-pip", "env")
        installer = [sys.executable, "-m", "pip", "--python", python]
    run(*installer, "install", "--no-index", "--no-deps", wheel)
    return python


def symbols(module):
    flags = ["-gU"] if sys.platform == "darwin" else ["-D", "--defined-only"]
    data = subprocess.check_output(["nm", *flags, module], text=True)
    if re.search(r"\b_?duckdb_\w+", data):
        raise AssertionError("package exports DuckDB C symbols")


with tempfile.TemporaryDirectory(dir=root) as directory:
    tmp = Path(directory)
    if language == "python":
        version = (folder / "VERSION").read_text().strip()
        abi = f"cp{sys.version_info.major}{sys.version_info.minor}"
        (wheel,) = (root / "packages").glob(f"aukdb-{version}-{abi}-{abi}-*{platform.machine()}.whl")
        python = install_wheel(wheel)
        run(python, "-I", "-c",
            "from importlib.metadata import metadata; m = metadata('aukdb'); "
            "assert m['Name'] == 'aukdb' and m['Home-page'] == 'https://aukdb.com'")
        (package,) = (tmp / "env/lib").glob("python*/site-packages/aukdb")
        symbols(next(package.glob("_native*.so")))
        run(python, "-I", "-X", "dev", here / "python_test.py")
        if ref := env.get("AUK_PYTHON_REFERENCE"):
            env["PYTHONPATH"] = str(package.parent)
            for order in ("reference-first", "auk-first"):
                run(Path(ref).absolute(), "-B", here / "python_test.py", order)
    elif language == "node":
        import json

        version = json.loads((folder / "package.json").read_text())["version"]
        package = root / "packages" / f"aukdb-{version}.tgz"
        run("npm", "install", "--offline", "--no-fund", "--no-audit", "--no-package-lock", package)
        for name in ("node_test.js", "workload.json", "consumer.ts"):
            shutil.copy2(here / name, tmp)
        installed = json.loads((tmp / "node_modules/aukdb/package.json").read_text())
        assert installed["name"] == "aukdb" and installed["homepage"] == "https://aukdb.com"
        symbols(tmp / "node_modules/aukdb/auk.node")
        run("node", "--expose-gc", "node_test.js")
        if shutil.which("tsc"):
            run(
                "tsc",
                "--strict",
                "--noEmit",
                "--target",
                "ES2020",
                "--module",
                "commonjs",
                "consumer.ts",
            )
        if ref := env.get("AUK_NODE_REFERENCE"):
            env["NODE_PATH"] = str(Path(ref).resolve())
            for order in ("reference-first", "auk-first"):
                run("node", "--expose-gc", "node_test.js", order)
    elif language == "cross":
        py = (root / "bindings/python/VERSION").read_text().strip()
        import json

        node = json.loads((root / "bindings/node/package.json").read_text())["version"]
        abi = f"cp{sys.version_info.major}{sys.version_info.minor}"
        (wheel,) = (root / "packages").glob(f"aukdb-{py}-{abi}-{abi}-*{platform.machine()}.whl")
        python = install_wheel(wheel)
        run(python, "-I", "-c",
            "from importlib.metadata import metadata; m = metadata('aukdb'); "
            "assert m['Name'] == 'aukdb' and m['Home-page'] == 'https://aukdb.com'")
        run(
            "npm",
            "install",
            "--offline",
            "--no-fund",
            "--no-audit",
            "--no-package-lock",
            root / "packages" / f"aukdb-{node}.tgz",
        )
        shutil.copy2(here / "cross.js", tmp)
        shutil.copy2(here / "agent.js", tmp)
        reference=env.get("AUK_PYTHON_REFERENCE")
        run(python,"-B",here / "agent.py",*([reference] if reference else []))
        run(python, "-B", here / "cross.py", Path(sys.argv[3]).resolve())
    else:
        raise ValueError(language)
