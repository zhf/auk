# FTLC build guide

Auk uses [FTLC](https://rysana.com/ftlc) to compile its C programs. Auk's own SQL frontend prepares range, grouped, top-K and join queries.

## Local installation

The pinned version is [**0.5.11**](https://github.com/rysana-os/ftlc/releases/tag/0.5.11). Use a native Apple Silicon terminal on the M3 Max. The bootstrap helper supports arm64 macOS, x86-64 Linux and arm64 Linux. The [official macOS target](https://github.com/rysana-os/ftlc/blob/master/docs/targets/a64-macos.md) is experimental and requires Apple silicon. The pinned helper has no Intel Mac target.

```sh
make doctor
# If FTLC is missing or differs from the pin, install and verify the local version.
make bootstrap
make doctor
make check
```

The bootstrap step uses a POSIX shell, Make, curl, awk, mktemp and either sha256sum or shasum. It downloads one executable from the pinned GitHub release. It checks the bytes against [the pinned manifest](../tools/ftlc-0.5.11.sha256), taken from [the release checksums](https://github.com/rysana-os/ftlc/releases/download/0.5.11/checksums.txt). It reuses a matching local installation and stops on a mismatch. It does not edit PATH or shell profiles. Normal builds require no downloads.

If FTLC is already installed, use it from PATH or specify its location. An explicit path overrides the local compiler. Without that override the local installation takes precedence over PATH.

```sh
make FTLC="$HOME/.ftlc/bin/ftlc" check
make OPT=-Os size
make OPT=-O3 size
```

The compiler binary and its caches are excluded from the distribution. The [Makefile](../Makefile) passes every translation unit for a program to FTLC in one invocation. To see the complete commands for your compiler and build directory, use the dry run below. It also shows which sources can be omitted when embedding only the saved-plan runtime.

Projects with their own source lists should follow the [source map](../README.md#source-layout) and add `-Isrc` to private engine builds. Adapter builds also use `-Icompat/duckdb`. The public headers and client include paths are unchanged. The old `compile.c` now spans `compile.c`, `expressions.c` and `joins.c` under `src/catalog`. The old `run.c` spans `run.c`, `query.c` and `parallel.c` under `src/exec`. The adapter's vector planner and executor now live in `vector/plan.c` and `vector/batch.c`.

```sh
make -n all runtime
make all runtime
./build/auk query --input examples/events.csv --sql "$(cat examples/range.sql)" --bind 3 --bind 7
```

## Portability and diagnostics

- FTLC supplies its own runtime. Use portable C headers, fixed-width types and `<inttypes.h>` format macros. Use the internal `__int128` extension only where it is tested. The benchmarks use a POSIX monotonic clock. The shared-statement test, reader benchmark, shared checksum initialization and native storage use POSIX threads. Native storage requires 64-bit positioned file I/O, advisory file locking and local durable flush support. The library itself runs on the calling thread.
- Keep precompiled archives, shared libraries, platform-specific headers and external objects out of the FTLC invocation. Use a separate host build for any integration that requires these. The native API supports source-level embedding. The optional DuckDB C adapter also has host-built libraries.
- `make ubsan` runs the C and live CLI suites under the FTLC undefined-behavior checker in `build/ubsan`. The compiler flag `-fno-sanitize-recover=undefined` makes the first diagnostic fatal. For structured diagnostics use `--diagnostics-format=json`. Use `--facts=build/facts.json` with a link command to inspect optimization decisions.
- `make portable HOST_CC=cc` independently checks all nine C suites. It leaves the FTLC output untouched. If FTLC is unavailable, continue portable work and report the outstanding FTLC verification separately.
- Python 3.9+ runs the CLI fixture suites using the standard library. The optional [DuckDB baseline](../bench/reference/) uses Python 3.12, additional packages and a separate C++17 compiler.

See the official [command reference](https://github.com/rysana-os/ftlc/blob/master/docs/command-line.md), [agent notes](https://github.com/rysana-os/ftlc/blob/master/docs/agents.md) and [target list](https://github.com/rysana-os/ftlc/blob/master/docs/targets.md).

The [reader comparison](../bench/compare.py) compiles the Auk driver with FTLC and the optional DuckDB driver with a separate host C17 compiler. It needs only the pinned DuckDB wheel in the benchmark environment.

## Optional M3 checks

The product and `make check` build without any external database, Parquet library or codec. The following commands reproduce the independent writer and SQL profile checks using Python 3.12, DuckDB 2.0.1, PyArrow 19.0.1 and PostgreSQL 18. The file and streaming benchmarks require only DuckDB and a host C compiler.

```sh
python3.12 -m venv build/duckdb-env
build/duckdb-env/bin/python -m pip install duckdb==2.0.1 pyarrow==19.0.1
pg_config --bindir
make profiles
make bench-files
```

The Makefile uses `build/duckdb-env/bin/python` when present. Override with `BENCH_PYTHON` to reuse another environment. The PostgreSQL check uses `pg_config` to locate `initdb`, `pg_ctl`, `postgres` and `psql`. Run as a regular user. It creates a temporary cluster and private Unix socket, disables TCP listening and removes the cluster after testing. No existing PostgreSQL database is needed.

## DuckDB conformance

The [catalog conformance runner](../tests/conformance/runner.py) uses the existing benchmark environment. To run it alone, install only DuckDB 2.0.1 using Python 3.12. The upstream files are included with their license and verified offline. Auk itself has no additional dependency.

```sh
python3.12 -m venv build/duckdb-env
build/duckdb-env/bin/python -m pip install duckdb==2.0.1
make conformance
```

Use `make BENCH_PYTHON=/path/to/python conformance` to select an existing environment. A separate instrumented run uses the following command.

```sh
make OUT=build/conformance/sanitized BENCH_PYTHON=build/duckdb-env/bin/python \
  OPT="-O0 -g -fsanitize=undefined -fno-sanitize-recover=undefined" conformance
```

The [CI workflow](../.github/workflows/preview.yml) runs the native and DuckDB catalog profiles against separate baselines after installing the optional dependencies. The ordinary `make check` uses the standard library to verify the test inventory and the harness itself.

## DuckDB file tests

The offline `make duckfile-test` runs under `make check` and `make ubsan`. With the DuckDB environment above, use `make duckfile-reference` to generate fresh databases and test both supported storage versions. Run `make tpch-setup` once and `make duckfile-tpch` for the [direct-file test](../tests/duckfile/tpch_read.py). The browser tests use the same frozen checkpoints as the native suite.

## TPC-H workload

Use the DuckDB 2.0.1 Python environment above. `make tpch-setup` downloads the platform-specific extension with curl from DuckDB’s HTTPS extension repository. DuckDB checks its signature before the adapter tests use it. The local cache is `build/duckdb-extensions/`. This step does not install a global extension or change the production dependency list.

`make tpch-check` generates eight tables, replays the 22 queries at SF 0.001 and checks shared-library and standalone FTLC execution, with an additional unpruned FTLC run. `make bench-tpch` defaults to SF 0.01 with three trials and three timed calls after one warmup per query. Set `TPCH_SCALE`, `TPCH_TRIALS`, `TPCH_CALLS` or `TPCH_MEMORY` to change the workload and memory setting. Set `AUK_BASELINE_LIB` to a prior Auk shared library to include it in the rotation and verify its output on the same fixtures. Results go under `$(OUT)/tpch/sf-<scale>/`.

To repeat one query after loading the same eight tables, include `--query N` in `TPCH_FLAGS` for N from 1 to 22. For example, `make TPCH_SCALE=1 TPCH_MEMORY=8192MiB TPCH_TRIALS=6 TPCH_CALLS=12 TPCH_FLAGS="--query 11 --auk-build shared --matched-workers 8" bench-tpch` runs Q11. This still checks the full SQL inventory and checks ordered values on every call to Q11. The focused reports go in `tpch/sf-1/q11/` under the output directory. A run without this flag continues to require all 22 queries.

Each TPC-H output directory includes `memory.csv` with trial medians for opening time, peak resident set size through loading and peak through the completed queries. The shared macOS client also records live RSS after opening, after loading and after releasing the last query. These fields are blank on other clients. `results.json` contains the individual byte counts. The memory limit setting and total process RSS account for different allocations.

To compare two Auk builds, set `AUK_BASELINE_LIB` to the absolute path of the other shared library. Use a separate output directory to preserve earlier results.

```sh
make OUT=build/m35 TPCH_SCALE=1 TPCH_MEMORY=8192MiB TPCH_TRIALS=8 TPCH_CALLS=3 TPCH_FLAGS="--matched-workers 8" bench-tpch
make OUT=build/m35 TPCH_SCALE=1 TPCH_MEMORY=8192MiB TPCH_TRIALS=8 TPCH_CALLS=12 TPCH_FLAGS="--query 3 --matched-workers 8" bench-tpch
```

Use `--query 1 --matched-workers 8` to time grouped fixed-point reductions.

Use `make bench-tpch-joins` for three focused runs. This target invokes the normal runner once each for Q5, Q9 and Q10. It accepts the same scale, memory, build, trial and call settings as `bench-tpch`. Omit `--query` from `TPCH_FLAGS` when using it. The three reports live alongside the full results in separate numbered directories.

`TPCH_FLAGS=--duckdb-default` adds a DuckDB worker with its default thread count. Use `TPCH_FLAGS="--duckdb-default --auk-build shared"` for shared libraries only or `TPCH_FLAGS="--auk-build ftlc"` to compare standalone FTLC with DuckDB. Add `--auk-workers 8` to `TPCH_FLAGS` to compare each current Auk build at one and up to eight workers. For that option the prior library selected by `AUK_BASELINE_LIB` stays at one worker. For an equal-cap comparison use `TPCH_FLAGS="--auk-build shared --matched-workers 8"` without the default-thread or unpruned controls. This also applies the cap to an optional baseline, which must support `auk_workers`. The thread cap also applies to eligible Auk CSV imports. The per-scale `phases.csv` separates the median load and preparation times, sum of median query times, peak process RSS and the corresponding sum for first executions. Use different output directories to preserve runs at the same scale.

`make compare-appender` runs the same row and chunk insert workload against shared Auk, standalone FTLC and both DuckDB thread settings. Each batch loads 65,536 rows. `APPENDER_CALLS` sets the batch count per trial after one warmup. `API_TRIALS` controls the number of trials for this target and `make compare-suite`.

## DuckDB C adapter

`make duckdb-api-test` is part of `make check` and `make ubsan`. It needs only FTLC and the standard Python test harness. Use `make duckdb-example` or `make bench-duckdb-api` for the FTLC C client and benchmark. The `DC_SRC` list adds the three `COMPILER` sources and the adapter sources in `compat/duckdb` to `RUNTIME`. Keep `-Iinclude -Isrc -Icompat/duckdb` on that one FTLC invocation. Use `make -Bn build/duckdb-example` to see the complete command.

`make duckdb-libs` uses `HOST_CC` and `AR` for objects compatible with conventional system linkers. FTLC 0.5.11 uses its own intermediate object format. The host compiler uses C17, `-O2 -fPIC -fvisibility=hidden -pthread` and warnings as errors. The shared library exports the supported C entry points and the Auk registration helper. On macOS the shared link uses `-Wl,-dead_strip` to discard unreachable private functions. The static archive retains the complete object files. The [linking guide](../compat/duckdb/README.md) covers both variants. `make headers` checks the C++ declarations.

`make duckdb-compat` also uses `HOST_CXX` for an offline C++17 harness containing 12 upstream cases. Use `make duckdb-reference` in the DuckDB environment above to run [the shared clients](../tests/duckdb_api/compare.py) against both providers. `make package-duckdb` produces a separate archive and SHA-256 sidecar in `build/release`. It compiles and runs the example twice from extracted files, once with each library. The regular full source archive includes the adapter sources and tests. The runtime-only archive omits them.

Use `make compare-duckdb-api` in the same reference environment to measure the C client with the shared libraries and an FTLC executable. Set `API_CALLS=10000` for longer batches.

Use `make bench-batch-api` for the standalone FTLC grouping and join benchmark, or `make compare-batch-api` for [the shared C client comparison](../bench/batch_api.c). `BATCH_CALLS` sets timed executions per query per trial, with 20 as the default. Set `AUK_BASELINE_LIB` to include another Auk shared library from a separate build. The runner checks every answer and rotates provider and query order across three trials.

Use `make bench-numeric-api` to verify DOUBLE, DECIMAL and projection workloads in a standalone FTLC client. `make compare-numeric-api` runs [the comparison](../bench/numeric_api.c) with the optional DuckDB environment and writes `build/numeric-trials.csv`. Set `NUMERIC_CALLS` to change the timed requests per trial. The driver reports execution and fetch/release intervals for both full-result workloads.

Use `make bench-text-api` for the standalone FTLC text driver or `make compare-text-api` for the [paired comparison](../bench/text_api.c). The latter writes `build/text-trials.csv` and prints the median and range of the batch means. `TEXT_CALLS` controls the number of measured queries per trial. Set `AUK_BASELINE_LIB` to include a separate earlier build.

Use `make bench-order-api` for the FTLC ordering driver and `make compare-order-api` for the [paired sort comparison](../bench/order_api.c). Set `ORDER_CALLS` to change the default ten measured requests per trial. The runner saves the batch measurements in `build/order-trials.csv`. `make bench-text-memory` covers the distinct-label storage checks.

Use `make bench-analytics-api` to check the analytical driver with FTLC or `make compare-analytics-api` to run the paired client with DuckDB. `ANALYTICS_CALLS` defaults to ten. `make compare-suite` first builds the drivers, then times the six comparisons sequentially, writing the individual trial files and `build/suite-summary.csv`.

## Source lists

Compile the range kernel with `src/range/types.c`. The two-column SQL path uses the nine sources in the [embedding guide](../README.md#embed-the-two-column-range-engine). Native and Parquet builds share `src/io/checksum.c`, which initializes the CRC tables once via POSIX threads.

The [Makefile](../Makefile) defines `RUNTIME` for embedding a precompiled catalog program. Include these C files in the same FTLC command as the host application with `-Iinclude -Isrc`.

```text
src/range/range.c src/range/types.c src/io/input.c src/io/checksum.c src/storage/storage.c src/storage/snapshot.c
src/io/disk_join.c src/io/file.c src/io/parquet.c src/io/pages.c
src/duckfile/reader.c src/duckfile/scan.c src/duckfile/decode.c src/catalog/catalog.c src/exec/numeric.c src/catalog/program.c
src/exec/sort.c src/exec/group.c src/exec/aggregate.c src/exec/reduce.c src/exec/window.c src/exec/run.c src/exec/query.c src/exec/parallel.c src/catalog/arrow.c
```

Add `src/catalog/compile.c`, `src/catalog/expressions.c` and `src/catalog/joins.c` to prepare SQL with `auk_compile`. The standalone `make runtime` target adds `src/cli/catalog_cli.c` with `-DAUK_RUNTIME` and omits both SQL frontends. The production binaries have no database, Arrow SDK or Python dependency. On a separate host compiler build add `-pthread -lm`. Use `make headers` with a C++17 compiler to check all public declarations. Run `make interchange` with the optional DuckDB and PyArrow environment for the independent C ABI checks.

`make package` compiles both executables with `-Os` under `build/release/`, packs example data and compiles revenue and ranked sales plans. The packaging script extracts each archive into a clean directory and verifies the printed rows in normal and low-memory execution. It writes SHA-256 sidecars. The targets do not upload artifacts or install files. The [CI workflow](../.github/workflows/preview.yml) also exercises the frozen format fixtures, host compiler, UBSan and preview benchmark on macOS and Ubuntu.

## Linux verification

The M6 run on Ubuntu 24.04 used FTLC 0.4.28 for x86-64 Linux, Python 3.12.3 and GCC 13.3.0. The native tests require a local writable filesystem, POSIX threads, file locking, `fork`, signals and directory sync. Use `make doctor` before building. When a host cannot reach the release site, transfer the appropriate FTLC binary, check it against the matching entry in [the manifest](../tools/ftlc-0.5.11.sha256) on the target, then set `FTLC` to its absolute path. No system installation is required.

```sh
make check
make sql-contract storage-contract
make portable
make ubsan
make OPT=-Os size test sql-contract storage-contract
make OPT=-O3 size
make bench bench-sql bench-storage bench-growth bench-readers bench-spill bench-disk-join bench-preview bench-analytics
```

Use `make bench-stream`, `make bench-files` and `make compare` with the optional DuckDB environment. The [stream benchmark](../bench/stream.py) uses a small host-built launcher to isolate peak RSS from the Python driver. The full `make profiles` target also needs PostgreSQL 18 and a regular user for its temporary cluster.


## Typed execution and temporary files

Auk uses 64-bit IEEE doubles and pointers that fit in a 64-bit slot. Its SQL build includes `src/range/expr.c`, `src/range/spill.c` and `src/io/disk_join.c` with `src/io/file.c` even when disk spilling is disabled. Host builds use POSIX positioned I/O and a 64-bit file offset. Scratch files are opened only on demand. A disk lookup can be used with both the cursor and materialized APIs. Make sure the process has a writable local temporary directory before enabling spill. The [spill benchmark](../bench/spill.py) and [disk join benchmark](../bench/disk_join.py) use the host-built RSS monitor and Python standard library.

## Browser build

The [browser package](../bindings/wasm/README.md) uses Emscripten separately from native FTLC. The tested SDK is 4.0.23 on Apple silicon. Set `EMCC` to the path to emcc or use it from PATH. The Makefile also recognizes a project-local `.tools/emsdk-auk/upstream/emscripten/emcc`. For a temporary shell setup with the [Emscripten SDK](https://github.com/emscripten-core/emsdk/tree/4.0.23), run the following from the repository root.

```sh
git clone --depth 1 --branch 4.0.23 https://github.com/emscripten-core/emsdk.git .tools/emsdk
./.tools/emsdk/emsdk install 4.0.23
./.tools/emsdk/emsdk activate 4.0.23
source .tools/emsdk/emsdk_env.sh
make EMCC=emcc wasm
python3 -m http.server 8000 --bind 127.0.0.1 --directory build/wasm
```

The output is a set of ES modules and a Wasm binary. On the localhost page, try `const db = await (await import('/index.mjs')).open()`, then `await db.query('SELECT 6 * 7 AS answer')` and `await db.close()` in the browser console. Use `make wasm-threads` for the optional threaded module. Parallel deployment needs the isolation headers in the [binding guide](../bindings/wasm/README.md#repeated-queries-and-threads). The simple server above serves the default single-threaded build.

The browser tests need Node.js, Python and Chrome. They start a temporary server on loopback and use a fresh profile. Set `AUK_CHROME` to a Chrome or Chromium executable if the Chrome channel is unavailable. The development dependencies below are local to the build directory. The package has no npm runtime dependencies.

```sh
npm install --prefix build/wasm-test --ignore-scripts --no-fund --no-audit playwright-core@1.58.2 apache-arrow@17.0.0
make -j2 wasm-test
make -j2 wasm-ubsan
make bench-wasm
make -j2 package-wasm
```

The [tests](../tests/wasm/suite.mjs) cover both pruning settings, typed parameters, Arrow IPC, local and ranged Parquet, changed remote files, OPFS reload, spill, cached columns and partitioned scans. The [benchmark](../bench/wasm.mjs) saves trial data in `build/wasm/bench.json`. Its timer includes messages between page and worker. The package target tests both builds and uses the SDK's `em-config` to collect notices before writing a local tarball under `build/packages/`.

Both builds use SIMD, link-time optimization and mimalloc for the alignment required by signed 128-bit accumulators. Emscripten warns about the cost of growing a threaded Wasm heap. Growth stays enabled for variable input sizes. The worker copies only the used Arrow buffers before transferring a batch to the page. The optional resident provider reuses Auk's own column storage and predicates from `compat/duckdb`. No external database is linked.

## Python and Node.js packages

Use CPython 3.10 or later with development headers, Node.js 18 or later with npm and Node-API headers, a host C17 compiler and the existing FTLC build. Only the language packages need these SDKs. The defaults below use Python 3.12.

```sh
make doctor
python3.12 -m venv build/bind-env
build/bind-env/bin/python -m pip install build wheel 'setuptools>=68'
make python-package node-package
make bindings-test
```

The [source packager](../tools/bindings.py) copies the engine sources named by the Makefile and the adapter notice into isolated package trees. Both native modules compile the same C bridge and engine with hidden symbols. The Python target builds a source distribution and a wheel for that CPython and platform. The npm tarball compiles locally at install time. Set `AUK_NODE_INCLUDE` to the directory containing `node_api.h` if automatic detection fails. Set `BIND_PYTHON` to change the build interpreter.

Find the artifacts in `build/packages`. Select the matching wheel for your Python version and operating system. For example, on an Apple Silicon Mac with Python 3.12, install the local preview with

```sh
build/bind-env/bin/python -m pip install --no-index build/packages/aukdb-0.1.0.dev25-cp312-cp312-macosx_11_0_arm64.whl
npm install --offline ./build/packages/aukdb-0.1.0-preview.25.tgz
```

Run `npm install` from a consumer project, adjusting the tarball path. Only local packages are built. The project does not publish to either registry. See [Python](../bindings/python/README.md), [Node.js](../bindings/node/README.md) and the [transaction contract](COMPATIBILITY.md#transaction-contract).

The standard install tests create fresh projects with access only to the local packages. To compare examples against both pinned DuckDB providers in both import orders, use the same Python minor version for the reference and build environments. Install TypeScript to check the [declaration consumer](../tests/bindings/consumer.ts).

```sh
npm install --prefix build/node-ref --ignore-scripts --no-audit --no-fund @duckdb/node-api@2.0.1-r.2
AUK_PYTHON_REFERENCE="$PWD/build/duckdb-env/bin/python" \
AUK_NODE_REFERENCE="$PWD/build/node-ref/node_modules" make bindings-test
make transaction-test durability-test
make transaction-sanitize
make bench-transactions
AUK_WIDE_DECIMALS=1 make tpch-check
```

The validation job uses the [pinned SQL and C reference](#duckdb-conformance). For the binding conversion benchmark, install both packages into a local consumer project and invoke the installed Python interpreter on [bench/bindings.py](../bench/bindings.py) from the directory where Node can resolve `aukdb`.
