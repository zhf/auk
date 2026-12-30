"""Assemble independent package sources from the Makefile's current engine source list."""

from pathlib import Path
import re
import shutil
import sys


def assemble(root, language, sources):
    folder = root / "bindings" / language
    version = re.search(r'#define AUK_VERSION "([^"]+)"', Path("include/auk.h").read_text())[1]
    folder.mkdir(parents=True, exist_ok=True)
    shutil.copytree(Path("bindings") / language, folder, dirs_exist_ok=True)
    shutil.copytree(Path("bindings/common"), folder / "common", dirs_exist_ok=True)
    shutil.copy2("LICENSE", folder / "LICENSE")
    engine = folder / "engine"
    # A source move must not leave old translation units in the tarball.
    if (engine / "sources.txt").is_file():
        shutil.rmtree(engine)
    for path in [*sources, "compat/duckdb/DUCKDB-LICENSE"]:
        target = engine / path
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, target)
    (engine / "sources.txt").write_text(
        "".join(f"engine/{src}\n" for src in sources if src.endswith(".c"))
    )
    if language == "python":
        (folder / "VERSION").write_text(version.replace("-preview.", ".dev") + "\n")
    else:
        manifest = folder / "package.json"
        manifest.write_text(manifest.read_text().replace("VERSION", version))


if __name__ == "__main__":
    assemble(Path(sys.argv[1]), sys.argv[2], sys.argv[3:])
