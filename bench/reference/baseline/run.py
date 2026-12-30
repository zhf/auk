"""Compile and run the C++ benchmark using DuckDB's C ABI from a local wheel."""
import argparse
import ctypes
import os
from pathlib import Path
import subprocess
import sys
import tempfile

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--samples', default=200, type=int, help='measured queries per reader and case')
    p.add_argument('--trials', default=3, type=int)
    p.add_argument('--library', type=Path, help='standalone DuckDB 2.0.1 shared library')
    args = p.parse_args()
    if not 1 <= args.samples <= 100000 or not 1 <= args.trials <= 100:
        p.error('samples must be 1..100000 and trials 1..100')
    if args.library:
        lib = args.library.resolve()
    else:
        import _duckdb
        lib = Path(_duckdb.__file__)
    handle = ctypes.CDLL(str(lib), mode=ctypes.RTLD_GLOBAL)
    try:
        version = handle.duckdb_library_version
        version.restype = ctypes.c_char_p
        print('DuckDB', version().decode(), file=sys.stderr)
        if version().decode().lstrip('v') != '2.0.1':
            p.error('use DuckDB 2.0.1 for this baseline')
    except AttributeError:
        p.error('C API symbols unavailable. Use --library with the standalone libduckdb.')
    source = Path(__file__).resolve().with_name('range.cpp')
    with tempfile.TemporaryDirectory() as scratch:
        out = Path(scratch) / 'driver.so'
        flags = ['-dynamiclib','-undefined','dynamic_lookup'] if sys.platform == 'darwin' else ['-shared']
        subprocess.run([os.environ.get('CXX', 'c++'), '-O3', '-std=c++17', '-fPIC', '-pthread',
                        '-DTEAL_REFERENCE_LIBRARY', *flags, str(source), '-o', str(out)], check=True)
        driver = ctypes.CDLL(str(out))
        driver.run_baseline.argtypes = [ctypes.c_int, ctypes.c_int]
        driver.run_baseline.restype = ctypes.c_int
        return driver.run_baseline(args.samples, args.trials)

if __name__ == '__main__':
    sys.exit(main())
