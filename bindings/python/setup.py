from pathlib import Path
from setuptools import Extension, setup

engine = Path("engine/sources.txt").read_text().splitlines()
setup(
    name="aukdb",
    url="https://aukdb.com",
    version=Path("VERSION").read_text().strip(),
    python_requires=">=3.10",
    description="Embedded Auk analytical database",
    packages=["aukdb"],
    package_data={"aukdb": ["py.typed", "*.pyi"]},
    license="MIT",
    license_files=["LICENSE", "engine/compat/duckdb/DUCKDB-LICENSE"],
    ext_modules=[
        Extension(
            "aukdb._native",
            ["aukdb/native.c", "common/bridge.c", *engine],
            include_dirs=["common", "engine/include", "engine/src", "engine/compat/duckdb"],
            define_macros=[("DUCKDB_C_API", ""), ("AUK_AGENT", "1")],
            extra_compile_args=["-std=c17", "-fvisibility=hidden", "-O2", "-pthread"],
            extra_link_args=["-pthread", "-lm"],
        )
    ],
)
