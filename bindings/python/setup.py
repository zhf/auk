from pathlib import Path
from setuptools import Extension, setup

engine = Path("engine/sources.txt").read_text().splitlines()
setup(
    name="tealdb",
    version=Path("VERSION").read_text().strip(),
    python_requires=">=3.10",
    description="Embedded Teal analytical database",
    packages=["tealdb"],
    package_data={"tealdb": ["py.typed", "*.pyi"]},
    license_files=["engine/compat/duckdb/DUCKDB-LICENSE"],
    ext_modules=[
        Extension(
            "tealdb._native",
            ["tealdb/native.c", "common/bridge.c", *engine],
            include_dirs=["common", "engine/include", "engine/src", "engine/compat/duckdb"],
            define_macros=[("DUCKDB_C_API", "")],
            extra_compile_args=["-std=c17", "-fvisibility=hidden", "-O2", "-pthread"],
            extra_link_args=["-pthread", "-lm"],
        )
    ],
)
