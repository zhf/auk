# Auk

[aukdb.com](https://aukdb.com) · [MIT license](LICENSE)

[![Auk CI](https://github.com/zhf/auk/actions/workflows/preview.yml/badge.svg?branch=master)](https://github.com/zhf/auk/actions/workflows/preview.yml)

**A small embedded analytical database built in C17 with [FTLC](https://rysana.com/ftlc).**

**0.1.0-preview.25** adds transactions, UPDATE, DELETE, durable multi-table catalogs and native bindings for Python and Node.js. The DuckDB SQL profile matches 855 of 928 selected cases, including expected errors. See the [compatibility guide](docs/COMPATIBILITY.md) for scope and limitations.

The executable is `auk`, the plan runtime is `auk-runtime` and both language packages are named `aukdb`. This release uses new C symbols, file extensions and binary signatures. Rebuild applications and saved plans. Export earlier databases to CSV or Parquet with their original reader, then import them with Auk.

Use [the catalog](docs/CATALOG.md) to query CSV, typed Parquet, Arrow and native tables. Applications with known queries can [compile saved plans](docs/CATALOG.md#persist-and-run-without-a-sql-compiler) and ship the smaller runtime.

## Source layout

The [Makefile](Makefile) lists the exact inputs for each executable and binding. Run `make help` for the commands below, or `make -Bn build/auk-runtime` to inspect the parser-free build.

| Directory | Responsibility |
| --- | --- |
| [include](include) | Public Auk, catalog and Arrow headers |
| [src/range](src/range) | Two-column range kernel, prepared SQL, streaming, grouping and spill |
| [src/io](src/io) | CSV and Parquet inputs, page decoding, positioned file access and disk lookup |
| [src/duckfile](src/duckfile) | Read-only DuckDB checkpoint metadata, column decoders and scans |
| [src/storage](src/storage) | Single-table native snapshots, commit and recovery |
| [src/catalog](src/catalog) | Named tables, SQL binding, join planning, saved programs and Arrow |
| [src/exec](src/exec) | Execution, budgets, parallel workers, reduction, sorting and windows |
| [src/agent](src/agent) | Read-only file discovery, host policy and bounded JSON for tools |
| [src/cli](src/cli) | Argument handling and output for both executables |
| [compat/duckdb](compat/duckdb) | C API and statement dispatch, [resident tables](compat/duckdb/tables) and [vector execution](compat/duckdb/vector) |
| [bindings](bindings) | Private C interface and the Python, Node.js and [browser](bindings/wasm/) packages |

Private headers shared between modules remain in `src/` and `compat/duckdb/`. The compiler, executor and vector planner each keep their own local state definitions.

## Start without a table

Run `make doctor` and, if needed, `make bootstrap`. Build with `make all runtime`. In a full preview archive, use `./bin/auk` and `./bin/auk-runtime`.

```sh
./build/auk query --sql 'SELECT 6 * 7 AS answer' --header
./build/auk query --dialect duckdb --sql \
  'WITH t AS (SELECT 9223372036854775807 AS n UNION ALL SELECT 1) SELECT SUM(n) FROM t'
```

The first query prints an `answer` header followed by `42`. The second returns `9223372036854775808`. The [DuckDB catalog profile](docs/CATALOG.md#scalar-queries-and-profiles) widens integral sums to signed 128-bit HUGEINT. Native BIGINT sums keep their checked final conversion. Both profiles run entirely inside Auk.

## Run in a browser

The [Auk browser preview](bindings/wasm/README.md) runs native catalog SELECT queries in a dedicated Web Worker. It supports typed CSV, flat Parquet, prepared statements, Arrow batches, saved inputs and optional parallel scans of cached columns. See [browser build instructions](docs/TOOLCHAIN.md#browser-build) for Emscripten and browser tests.

Run `make wasm` and serve `build/wasm/` over localhost or HTTPS. From an ES module in that directory, try

```js
import { open } from './index.mjs';
const db = await open();
try {
    await db.registerCSV('items', 'id,amount\n1,100\n2,-7\n3,24\n', ['bigint', 'bigint']);
    const result = await db.query('SELECT SUM(amount) AS total FROM items');
    console.log(result.rows[0][0]); // 117n
} finally {
    await db.close();
}
```

## Query files from an agent

The [agent interface](docs/AGENT.md) discovers CSV and flat Parquet files in one host-selected directory. The new commands return bounded JSON with typed columns, exact result counts and explicit truncation. Try the included sales data.

```sh
AUK_AGENT_ROOT=examples ./build/auk inspect sales.csv
AUK_AGENT_ROOT=examples ./build/auk sql \
  "SELECT store, strftime(placed, '%Y-%m') AS month, SUM(price * units) AS revenue
   FROM sales GROUP BY ALL ORDER BY store, month"
./build/auk help --agent
```

With an explicit private session directory, `auk sql --keep-as NAME` retains the full typed result for later calls. [Session examples](docs/AGENT.md#keep-and-reuse-results) cover querying those results, exporting CSV and Parquet, and declaring parsing rules with a reject table. The Python and Node.js packages also expose the bounded interface and Arrow batches through `Agent`.

Use [assertions and receipts](docs/AGENT.md#assert-and-replay-an-analysis) to check intermediate results and reproduce an answer from the original files. For recurring checks, [compile a watch](docs/CATALOG.md#checked-examples-and-watches) with a typed example and let a scheduler run it without a SQL compiler.

Use `auk policy` to see the current limits. A host exposing this interface should control the environment and the command it runs. The ordinary `auk query` command retains its CSV contract.

## Write tables from Python and Node.js

Build the local [Python wheel](bindings/python/README.md) and [npm tarball](bindings/node/README.md) with the [binding toolchain](docs/TOOLCHAIN.md#python-and-nodejs-packages). Both packages embed Auk. Use separate calls for each SQL statement. An in-memory example in Python follows.

```python
import aukdb

with aukdb.connect() as db:
    db.execute("CREATE TABLE readings(id INTEGER, value BIGINT)")
    with db.transaction():
        db.executemany("INSERT INTO readings VALUES (?, ?)", [(1, 10), (2, 12)])
        db.execute("UPDATE readings SET value=value+1 WHERE id=?", [2])
        db.execute("DELETE FROM readings WHERE id=?", [1])
    print(db.execute("SELECT value FROM readings").fetchone())  # (13,)
```

For durable tables use `aukdb.connect("readings.aukdb")` in Python or `await require("aukdb").connect("readings.aukdb")` in Node.js. The path names a Auk [catalog directory](docs/STORAGE.md#multi-table-catalogs). Close the database before opening it from another process. Use the in-memory mode for scratch data.

## Read an existing DuckDB database

Close the writer after checkpointing the database. Auk reads supported tables directly from the file, with no conversion step or DuckDB installation.

```sh
./build/auk duckdb-info analytics.duckdb
./build/auk query --duckdb analytics.duckdb --sql 'SELECT COUNT(*) FROM sales'
./build/auk query --attach analytics=analytics.duckdb --sql 'SELECT * FROM analytics.sales LIMIT 10' --header
```

The [read-only guide](docs/DUCKDB_FILES.md) covers SQL attachment, the C and browser APIs, supported types and encodings, and files that require DuckDB recovery. This preview targets unencrypted, checkpointed files in storage versions 64 and 69. A pending WAL or conflicting writer prevents opening the file.

## Run a DuckDB C client

The [example](examples/duckdb_client.c) uses `<duckdb.h>` to create an in-memory table, prepare one grouped query, bind two different cutoffs and read the results. Run `make duckdb-example` with FTLC. To link an ordinary C program on macOS or Linux, use

```sh
make duckdb-libs
cc -std=c17 -Icompat/duckdb examples/duckdb_client.c build/compat/libauk_duckdb.a -pthread -lm -o build/client
./build/client
```

The adapter exposes [151 C functions](compat/duckdb/duckdb.h), including named and positional parameters, typed getters, Appenders and data chunks. All queries run inside Auk. Use a single provider per process. The [adapter guide](compat/duckdb/README.md) covers supported SQL, conversions, memory ownership and the optional file registration API. The adapter opens supported `.duckdb` files read-only. DuckDB extensions, C++ classes and the full DuckDB ABI remain unsupported. The native CLI and saved-plan runtime omit the adapter.

Run `make duckdb-appender` for a [buffered insert example](examples/duckdb_appender.c). It stages four readings, closes the Appender and checks a filtered aggregate. [Appender ownership and errors](compat/duckdb/README.md#buffered-appends) describes when buffered rows become visible.

For selective sums, bind a half-open range such as `WHERE id >= ? AND id < ?` on an INTEGER or BIGINT column. The adapter skips blocks using their minimum and maximum keys.

The adapter processes eligible expressions and joins in batches of 256 rows.

For an ordered result, specify the keys and any desired tie-breaker. For example, `SELECT city, units FROM orders ORDER BY units DESC, city LIMIT 2` returns the two largest orders from the C example.

Set `duckdb_set_config(config, "auk_workers", "8")` before `duckdb_open_ext` to allow up to eight workers for eligible resident queries and CSV imports. The default is one. Run `make compare-suite` for the focused queries and `make compare-appender` for buffered inserts.

## Run the TPC-H workload

With DuckDB 2.0.1 in the [optional test environment](docs/TOOLCHAIN.md#tpc-h-workload), run

```sh
make tpch-setup
make tpch-check
make bench-tpch
```

Auk matched the ordered values of the 22 unmodified DuckDB 2.0.1 TPC-H queries at scale factors 0.001, 0.01, 0.1 and 1. With the compact C defaults, twelve queries return narrower decimal metadata. With `AUK_WIDE_DECIMALS=1 make tpch-check`, all 22 match both values and types at SF 0.001. Use `make TPCH_FLAGS="--auk-workers 8" TPCH_SCALE=0.1 bench-tpch` to compare one and eight Auk workers, or `--matched-workers 8` for the same limit on both engines. These are local engineering measurements with no official TPC score.

## Query named tables

The [sales example](examples/revenue.sql) runs against two CSV files from the source tree.

```sh
make all runtime
./build/auk query \
  --table sales=examples/sales.csv --schema 'sales=bigint,bigint,date,decimal(12,2),bigint' \
  --table stores=examples/stores.csv --schema stores=bigint,text \
  --sql "$(cat examples/revenue.sql)" --bind date:2026-01-01 --header
```

```text
city,total,orders
Singapore,55.98,2
"Paris, France",18.50,1
東京,15.00,2
```

[This query](examples/revenue.sql) joins sales to stores, calculates revenue in a CTE and orders city totals. The CSV headers supply field names. The two type lists describe the columns in order. Add `--spill --memory-limit 512 --stats` to exercise external execution. Each table can have up to 32 fields.

The full CLI and runtime-only preview archives are built and tested with `make package`. These are experimental formats. Retain the original data and SQL.

## Rank grouped results

The [ranked sales query](examples/ranked_sales.sql) reads a derived table, counts distinct sale dates per city and retains the two highest revenue ranks. A tie at rank two can return more than two cities.

```sh
./build/auk query --dialect duckdb \
  --table sales=examples/sales.csv --schema 'sales=bigint,bigint,date,decimal(12,2),bigint' \
  --table stores=examples/stores.csv --schema stores=bigint,text \
  --sql "$(cat examples/ranked_sales.sql)" --bind date:2026-01-01 --bind 2 --header
```

```text
location,sale_days,total,position
Singapore,2,55.98,1
"Paris, France",1,18.50,2
```

[The catalog guide](docs/CATALOG.md#analytical-queries) describes scalar and correlated subqueries, ranking, offsets, running and moving aggregates, NULLs and spill limits. The full and runtime archives include the compiled plan and its two packed input tables.

## Run a range query

Use a native Apple Silicon or Linux shell with Make and FTLC. The tests also need Python 3.9+ and its standard library. Start with `make doctor`. If FTLC is missing or reports a different version, run `make bootstrap` to install the checksum-pinned [0.5.11 release](https://github.com/rysana-os/ftlc/releases/tag/0.5.11) locally, then repeat `make doctor`. See the [toolchain guide](docs/TOOLCHAIN.md) for supported targets and compiler overrides.

```sh
make doctor
make
./build/auk query --input examples/events.csv \
  --sql "$(cat examples/range.sql)" --bind 3 --bind 7
```

The command prints `117`. The interval includes ID 3 and excludes ID 7. The four matching amounts are 100, −7, NULL and 24. Here is the [query](examples/range.sql).

```sql
SELECT CAST(SUM(amount) AS BIGINT)
FROM events
WHERE event_id >= ? AND event_id < ?;
```

Replace the aggregate with `COUNT(*)` for all four rows or `COUNT(amount)` for the three non-NULL amounts. You can also use two signed integer literals and omit both bindings.

```sh
./build/auk query --input examples/events.csv \
  --sql 'SELECT COUNT(*) FROM events WHERE event_id >= 3 AND event_id < 7'
```

For the original `--input` interface, the header must be exactly `event_id,amount`. By default, fields are signed 64-bit integers or empty for NULL. Numeric fields reject quoting and extra spaces. For quoted text, use [a text amount column](#join-timestamps-and-text). Auk validates the whole file before printing results. Invalid input or queries leave stdout empty and produce a diagnostic on stderr. The CLI also reports write failures and returns a nonzero exit code. See the [full contract](tests/SQL.md) for grammar, input and overflow rules.

The CLI uses 16,384-row blocks. Add `--no-prune` to scan every block. Run `./build/auk demo` and `./build/auk demo --no-prune` to see scan counts on the eight example rows with two-row blocks.

## Stream a file or pipe

```sh
cat examples/events.csv | ./build/auk query --input - \
  --sql 'SELECT COUNT(*), MIN(amount), MAX(amount), CAST(SUM(amount) AS BIGINT) FROM events'
```

This prints `8,-7,120,306`. Without a range, every row contributes to `COUNT(*)`, including rows with a NULL event ID. The remaining aggregates ignore NULL amounts. Add the same range predicate as above to restrict the input.

The CLI streams the primary CSV file in batches of up to 16,384 rows or reads one Parquet row group at a time. A join builds its lookup index once. By default the right table stays in memory. With `--spill`, Auk can stream both input files. Group totals, top-K candidates and join results survive batch boundaries. Output starts only after the final batch and successful result conversion. Creating or appending a native database still materializes the import before committing it.

The [summary query](examples/summary.sql) keeps groups with at least three rows and counts only their non-NULL amounts.

```sh
./build/auk query --input examples/events.csv --sql "$(cat examples/summary.sql)" --bind 3
```

```text
1,-7,120,3
2,7,12,2
```

See the [streaming contract](tests/SQL.md#m6-streaming-and-aggregates) for details. Run `make bench-stream` to measure peak memory.

## Compute typed values

The [measurement file](examples/measurements.csv) contains decimal amounts. The [expression query](examples/expressions.sql) returns each ID, twice the amount with NULL replaced by zero, a Boolean comparison and a conditional half amount. The filter keeps NULLs and removes zeros.

```sh
./build/auk query --input examples/measurements.csv --amount-type double \
  --sql "$(cat examples/expressions.sql)" --bind 1 --bind 6
```

```text
1,-5,false,-1.25
2,16.5,true,4.125
3,0,NULL,0
5,7,true,1.75
```

```sql
SELECT event_id, COALESCE(amount, 0) * 2, amount > 0,
       CASE WHEN amount IS NULL THEN 0 ELSE amount / 2 END
FROM events
WHERE event_id >= ? AND event_id < ? AND (amount IS NULL OR amount <> 0);
```

Use `--amount-type boolean` for true/false amounts. IDs remain BIGINT. DOUBLE amounts support `SUM(amount)` and `AVG(amount)`. BIGINT sums still require an explicit BIGINT cast. See [type and expression rules](tests/SQL.md#m7-typed-expressions) for NULL handling, overflow, division and the limits of each profile.

## Join timestamps and text

The [visits query](examples/visits.sql) joins [timestamps](examples/readings.csv) to [city names](examples/locations.csv). The two CSV amount types are independent. ID 1 has an explicit UTC offset, ID 3 has no timestamp or match, and ID 4 has two matches.

```sh
./build/auk query --input examples/readings.csv --amount-type timestamp \
  --lookup examples/locations.csv --lookup-type text \
  --sql "$(cat examples/visits.sql)" --spill --stats
```

```text
1,東京,2024-02-29T00:30:00.000000Z
3,Unknown,NULL
4,Singapore,2024-03-01T00:00:00.000000Z
4,上海,2024-03-01T00:00:00.000000Z
```

Use `--amount-type date` for calendar dates such as `2024-02-29`. SQL accepts `DATE '2024-02-29'`, `TIMESTAMP '2024-03-01T00:00:00Z'` and strings such as `'O''Brien'`. Text CSV distinguishes an empty unquoted field (NULL) from `""` (empty string). Quote commas and newlines and double embedded quotes. See [M8 input and ordering rules](tests/SQL.md#m8-typed-inputs-and-disk-joins).

## Limit operator memory and spill to disk

```sh
./build/auk query --input examples/events.csv \
  --sql 'SELECT event_id, COUNT(*) FROM events GROUP BY event_id' \
  --memory-limit 1024 --spill --stats
```

This deliberately small budget forces a temporary run. The eight result rows go to stdout. The result count, number of initial runs and cumulative scratch bytes written go to stderr. The default operator and result budget is 64 MiB. Without `--spill`, an execution that cannot fit returns a resource error.

With `--spill`, Auk streams a CSV or Parquet lookup into a private disk index before scanning the primary input. A native lookup stays in memory and can use a disk index if the hash table exceeds the budget. The `join_bytes` statistic measures the logical size of the disk index. Run `make bench-disk-join` to measure the extra I/O cost.

Grouped aggregates, top-K and projected rows can also spill to disk. Distinct text retained for groups, extrema and top-K must still fit the budget. Input batches, resident tables, expression state and fixed I/O buffers use additional memory. Set `TMPDIR` to a local directory with enough space.

## Persist a table

Use a fresh destination. The following commands create a native database, append a second batch and query it from another process.

```sh
dir=$(mktemp -d)
./build/auk create "$dir/events.auk" --input examples/events.csv
./build/auk append "$dir/events.auk" --input examples/events.csv
./build/auk info "$dir/events.auk"
./build/auk query --input "$dir/events.auk" --sql "$(cat examples/range.sql)" --bind 3 --bind 7
```

The result is `234` across 16 stored rows in generation 2. Omit `--input` on create for an empty table. Use `auk export DB` to write CSV to stdout or `auk compact DB --output NEW_DB` to create a validated copy. Neither create nor compact overwrites a path. A `.auk` file can serve as either input to a join.

For a typed database, specify the amount type at creation. Subsequent CSV appends and native queries use the stored type. The following commands use the same temporary directory.

```sh
./build/auk create "$dir/readings.auk" --amount-type timestamp
./build/auk append "$dir/readings.auk" --input examples/readings.csv
./build/auk query --input "$dir/readings.auk" --sql 'SELECT MAX(amount) FROM events'
```

The result is `2024-03-01T00:00:00.000000Z`. BIGINT files retain format 1. Format 2 stores DOUBLE, BOOLEAN, TEXT, DATE or TIMESTAMP amounts.

The database has an exclusive file lock and one serialized writer. Readers in the owning process can keep a snapshot across commits and database close. Open validates the latest complete commit. Check recovery warnings on stderr. If a commit outcome is unknown, reopen and inspect the rows before retrying. See [native storage](docs/STORAGE.md) for the API, format, filesystem assumptions and crash tests.

## Group rows and fetch the top results

The [grouping example](examples/group.sql) groups the eight sample rows by `event_id % 3`. Each line gives the group key, sum, row count and non-NULL amount count. Group 2 has three rows and two amounts.

```sh
./build/auk query --input examples/events.csv --sql "$(cat examples/group.sql)" --bind 1 --bind 9
```

```text
0,124,2,2
1,163,3,3
2,19,3,2
```

The [top-K example](examples/top.sql) orders amounts from highest to lowest and breaks ties by ascending event ID. The third binding sets the result limit.

```sh
./build/auk query --input examples/events.csv --sql "$(cat examples/top.sql)" \
  --bind 1 --bind 9 --bind 3
```

```text
7,120
3,100
1,50
```

Both forms accept the same optional range filter. Results have comma-separated values, no header, and `NULL` for missing values. An empty group or top-K result produces no output. The [SQL contract](tests/SQL.md#m2-multi-row-queries) specifies grouping, ties, limits and NULL ordering.

## Join two inputs

Use `--lookup` for a second table with a BIGINT event ID. Its CSV amount defaults to BIGINT. The [join example](examples/join.sql) groups event amounts by the matching lookup value.

```sh
./build/auk query --input examples/events.csv --lookup examples/lookup.csv \
  --sql "$(cat examples/join.sql)" --bind 1 --bind 9
```

```sql
SELECT l.amount, CAST(SUM(e.amount) AS BIGINT), COUNT(*), COUNT(e.amount)
FROM events AS e LEFT JOIN lookup AS l ON e.event_id = l.event_id
WHERE e.event_id >= ? AND e.event_id < ?
GROUP BY l.amount ORDER BY l.amount;
```

```text
100,62,2,2
200,93,2,2
300,24,1,1
400,24,1,1
NULL,127,3,2
```

ID 6 matches two lookup rows, so its amount contributes to both groups. An unmatched event survives a left join with NULL lookup columns. Use `INNER JOIN` to drop unmatched rows. NULL keys never match.

## Parquet and SQL profiles

Both paths accept `.parquet` files independently. Use `--format parquet` to override the primary file's suffix. Auk reads flat signed INT64 columns named `event_id` and `amount` from uncompressed or Snappy files. It seeks to the footer, reads the required column chunks and indexes each batch. The [file contract](tests/SQL.md#m3-files-and-joins) lists the supported encodings and limits.

For single-table Parquet queries with an event-ID range, `--parquet-pushdown` decodes keys first and skips the amount payload of any row group with no matching IDs. For example, given a local Parquet file with those columns, run

```sh
./build/auk query --input events.parquet --parquet-pushdown \
  --sql "$(cat examples/range.sql)" --bind 3 --bind 7
```

This opt-in path skips reading, decompressing and validating unused amount payloads. Leave the option off for full validation. Embedders can call `auk_load_parquet_range` to load a fixed half-open interval and inspect the input row count, selected row count and skipped amount chunks in `auk_parquet_stats`. Use the ordinary loader to reuse a complete table with unrelated bounds.

For the two-column `--input` interface, the default `native` syntax uses `?`. Both source profiles accept `SUM(amount)::BIGINT` and consecutive parameters starting at `$1`. The DuckDB profile also accepts `?`. The PostgreSQL profile defaults to NULLs first on descending order. Quote SQL containing dollar signs with single quotes in the shell.

```sh
./build/auk --dialect postgres query --input examples/events.csv \
  --sql 'SELECT SUM(amount)::BIGINT FROM events WHERE event_id >= $1 AND event_id < $2' \
  --bind 3 --bind 7
```

This prints `117`. The [tested profiles](tests/SQL.md#source-profiles) cover a small subset of the two SQL dialects. Auk does all execution locally and needs no external database or runtime.

## Embed Auk

For named tables, use [the catalog C API](include/auk_catalog.h) and optional [Arrow C interface](include/auk_arrow.h). The [embedded example](docs/CATALOG.md#embedded-execution) returns an independently owned result. The [toolchain guide](docs/TOOLCHAIN.md#source-lists) lists the source sets for interactive and saved-plan execution.

### Embed the two-column range engine

Compile `src/range/range.c`, `src/range/types.c`, `src/range/sql.c`, `src/range/expr.c`, `src/range/rows.c`, `src/range/join.c`, `src/range/spill.c`, `src/io/file.c`, `src/io/disk_join.c` and your application together with `-Iinclude -Isrc`. Add `src/io/input.c` for CSV and owned inputs. Native databases and Parquet also need `src/io/checksum.c` and POSIX thread support. Add `src/storage/storage.c` and `src/storage/snapshot.c` for native files, and `src/io/parquet.c` and `src/io/pages.c` for Parquet. For one-shot `auk_query_file` execution, include both file adapters and `src/range/stream.c` alongside the SQL engine. The [public header](include/auk.h) is valid C and C++. This example executes one statement twice.

```c
#include "auk.h"

auk_status two_sums(const auk_table *table, auk_result results[2], auk_error *error) {
    const char sql[] = "SELECT CAST(SUM(amount) AS BIGINT) FROM events "
                       "WHERE event_id >= ? AND event_id < ?";
    const int64_t ranges[2][2] = {{3, 7}, {1, 3}};
    auk_statement *s = NULL;
    auk_status rc = auk_prepare(table, sql, sizeof(sql) - 1, &s, error);
    for (size_t i = 0; i < 2 && rc == AUK_OK; ++i)
        rc = auk_execute(s, ranges[i], 2, true, &results[i]);
    auk_release(s);
    return rc;
}
```

- `auk_table_create` borrows the caller's columns and optional validity bitmaps. Keep them unchanged until after `auk_table_destroy`.
- `auk_load_csv` or `auk_load_parquet` returns a `auk_input` that owns its columns and index. Borrow its table with `auk_input_table`. Release statements first, then call `auk_input_destroy` once.
- `auk_prepare` reads exactly the supplied byte count. You can free the SQL immediately. A statement borrows its table and retains no execution parameters. Literal queries take `NULL, 0` for the bindings.
- Read `auk_result` only on `AUK_OK`. Check `is_null` before using `value`. The result includes rows matched and scanned, blocks considered and blocks skipped. A failed execution leaves the statement reusable.
- `auk_status_string` describes the returned status. Preparation and loading accept an optional `auk_error` with a static message and a zero-based SQL byte offset or one-based CSV row and field. Row 1 is the header.

Use `auk_prepare_ex(events, lookup, dialect, sql, length, &statement, &error)` for joins or a source profile. Pass a NULL lookup for a single table. Both table pointers are borrowed through statement release. Choose `AUK_NATIVE`, `AUK_DUCKDB_2` or `AUK_POSTGRES_18`. Use `auk_execute_rows` or `auk_execute_cursor` for joins, including a scalar sum or count.

For native reads, acquire a handle with `auk_db_snapshot`, pass `auk_snapshot_table` to prepare and keep the handle alive until statement release. Use `auk_snapshot_release` to drop that reference. [The storage guide](docs/STORAGE.md#embedded-lifetime) shows how to keep a snapshot after releasing the file lock.

### One-shot file queries

```c
auk_status summary(const char *path, auk_rows *out, auk_error *error) {
    const char sql[] = "SELECT COUNT(*), MIN(amount), MAX(amount) FROM events";
    const auk_file_options options = {
        .max_bytes = AUK_DEFAULT_QUERY_BYTES, .dialect = AUK_NATIVE,
        .format = AUK_CSV, .prune = true
    };
    return auk_query_file(path, &options, sql, sizeof(sql) - 1, NULL, 0, out, error);
}
```

Use `AUK_PARQUET` for seekable Parquet files and `AUK_CSV` for CSV files or `"-"` on stdin. The optional `lookup` is borrowed during the call. The caller owns the returned rows. Use `auk_load_csv` or `auk_load_parquet` when you want a full table for repeated prepared queries.

### Multi-row C results

Use `auk_execute_rows` for any prepared statement. Use the allocation-free `auk_execute` for a single BIGINT aggregate on a single table. Scalar lists use `auk_execute_rows` and return one row. The example below uses the three placeholders in [top.sql](examples/top.sql). The caller owns the returned rows.

```c
auk_status highest_three(const auk_statement *top, auk_rows *out) {
    const int64_t values[] = {1, 9, 3};
    return auk_execute_rows(top, values, 3, true, AUK_DEFAULT_QUERY_BYTES, out);
}
```

Read `out->row_count` rows and `out->column_count` columns. In row `r`, bit `j` of `r.nulls` marks column `j` as NULL. Only BIGINT values can be read directly from `r.values[j]`. For typed access, call `auk_row_value(&r, j, out->types[j], &value)` and check `value.is_null` before using `value.as.bigint`, `value.as.real`, `value.as.boolean`, `value.as.text`, `value.as.days` or `value.as.micros`. Text in a materialized result stays valid until `auk_rows_destroy`. Dates count days and timestamps count microseconds from the Unix epoch. Use `auk_parse_temporal` and `auk_format_temporal` for conversion. Results also carry block and row counters. `rows_matched` counts qualifying input rows before grouping or limiting. Rows survive statement and table destruction. Call `auk_rows_destroy(out)` before reusing the output or leaving scope.

Readers can share immutable tables and statements with independent bindings and outputs. Join all readers before releasing a shared statement. The byte budget is per execution and covers the join hash index, group storage, heap and output rows. The CLI uses 64 MiB. Input columns and indexes are separate. A query exceeding its budget returns `AUK_RESOURCE_LIMIT` with an empty result. Top-K retains at most K candidates.

### Typed inputs and spill cursors

Use `auk_table_create_typed` to borrow the event IDs and copy a typed array of amount values. Each non-NULL amount must match the declared column type. Use `auk_load_csv_typed` to materialize typed CSV or set `auk_file_options.amount_type` when streaming. Zero-initialize options to keep BIGINT as the default. The typed table owns a copy of each non-NULL text value. Use `auk_db_create_typed` to persist the schema, even for an empty table. The two-column Parquet adapter remains BIGINT-only. Recompile C and C++ clients with the updated header.

`auk_execute_cursor` and `auk_query_file_cursor` opt into spill. Cursor creation completes the scan and result validation. The cursor owns the result and may outlive the statement and tables. Read batches until the returned count is zero. Close the cursor after use, including after a failed read. For example, this function consumes a prepared statement without retaining output rows.

```c
auk_status read_batches(const auk_statement *s, const int64_t *args, size_t count,
                          size_t *rows_seen) {
    auk_cursor *cursor = NULL;
    *rows_seen = 0;
    auk_status rc = auk_execute_cursor(s, args, count, true, 65536, &cursor);
    if (rc != AUK_OK) return rc;
    auk_row rows[64];
    size_t n;
    while ((rc = auk_cursor_read(cursor, rows, 64, &n)) == AUK_OK && n)
        *rows_seen += n;
    auk_cursor_close(cursor);
    return rc;
}
```

Text returned by `auk_cursor_read` is borrowed until the next read or close. Copy it before advancing. Use `auk_cursor_metadata(cursor)` for result types, scan counters and spill measurements. See the [typed C tests](tests/typed_test.c) for examples that retain and inspect individual values.

For repeated disk-backed joins, use `auk_disk_lookup_open` with CSV or Parquet and pass `auk_disk_lookup_table` as the right table. Include the file adapters and `src/range/stream.c`. Release all borrowing statements before `auk_disk_lookup_destroy`. The [schema tests](tests/schema_test.c) exercise both modes and their lifetimes.

## Verify and measure

Run `make conformance` with DuckDB 2.0.1 in the [optional test environment](docs/TOOLCHAIN.md#duckdb-conformance). The [conformance suite](tests/conformance/runner.py) replays 928 checks from 87 pinned DuckDB SQLLogicTest files for each of two catalog profiles. The DuckDB profile matched 771 results exactly and 84 expected errors. The native profile matched 233 results and 66 expected errors. It reports result values, type and ordering differences, expected errors, unsupported SQL and fixture gaps separately. A green run means the case-by-case outcomes match the reviewed baseline. The CLI and runtime continue to build without DuckDB.

| Command | Scope |
| --- | --- |
| `make doctor` | Report FTLC and the host platform |
| `make bootstrap` | Verify or install the pinned compiler under `.tools/` |
| `make wasm` | Build the single-threaded browser worker and WebAssembly engine |
| `make wasm-threads` | Build the optional parallel module for isolated pages |
| `make wasm-test` | Verify both browser builds in headless Chrome |
| `make wasm-ubsan` | Run the browser tests with undefined-behavior checks |
| `make bench-wasm` | Measure browser startup, file scans, column caching and grouped queries |
| `make package-wasm` | Test and pack both browser modules as a local npm archive |
| `make playground` | Build the [browser SQL playground](playground/README.md) into `build/playground/` |
| `make playground-dev` | Run the playground with Vite and hot reload on localhost |
| `make playground-serve` | Serve the production build with the site headers; add `ISOLATE=1` for threads |
| `make playground-test` | Run the playground's Playwright tests in Chrome |
| `make agent-test` | Check host cancellation, source replacement and the JSON CLI contract |
| `make agent-reference` | Repeat the agent stories with DuckDB and a Parquet fixture |
| `make agent-lib` | Build the optional C agent interface with the host compiler |
| `make agent-sanitize` | Run the agent tests under host AddressSanitizer and UBSan |
| `make bench-agent` | Measure startup and raw CSV answers in fresh processes |
| `make bench-session` | Time keeping 371,905 rows, then filtering and exporting them in separate processes |
| `make check` | FTLC version, C suites, concurrency, recovery, demos, fixtures, CLI tests and executable size |
| `make duckfile-test` | Check two frozen formats, locking, read-only behavior, saved plans and 54 upstream DuckDB checkpoints offline |
| `make duckfile-reference` | Compare with independent live DuckDB 2.0.1 checkpoints |
| `make duckfile-upstream` | Replay 56 [DuckDB storage tests](docs/DUCKDB_FILES.md#upstream-storage-tests) and compare checkpoint reads in both pruning modes |
| `make duckfile-tpch` | Check all 22 ordered answers from the same DuckDB database at SF 0.01 |
| `make duckdb-api-test` | FTLC adapter and C client tests without an external database |
| `make import-sanitize` | Check CSV imports, width changes and result lifetimes with host ASan and UBSan |
| `make durability-test` | Interrupt catalog commits and verify recovery |
| `make transaction-test` | Compare [multi-connection SQL and writes](tests/transactions/runner.py) against DuckDB 2.0.1 |
| `make bindings-test` | Build, install and test both packages and verify shared catalog files |
| `make bench-transactions` | Time prepared changes, commit, rollback and memory retention |
| `make conformance-test` | Offline checks for the SQLLogicTest reader, pinned inputs, comparator and regression gate |
| `make duckdb-compat` | FTLC client and lifetime checks plus host libraries and 12 upstream C API cases |
| `make duckdb-reference` | Run [the same compiled clients](tests/duckdb_api/compare.py) against DuckDB 2.0.1 and Auk |
| `make package-duckdb` | Extract the adapter archive and build a client against each library |
| `make bench-duckdb-api` | FTLC adapter preparation, then bind, execute, fetch and release |
| `make duckdb-appender` | Build and run the C Appender example |
| `make tpch-setup` | Install and verify the optional DuckDB extension under `build/` |
| `make tpch-check` | Verify the 22 pinned queries at SF 0.001, including execution with pruning disabled |
| `make bench-tpch` | [Verify and time the 22 queries](bench/tpch.py) at SF 0.01 by default |
| `make bench-tpch-joins` | Measure Q5, Q9 and Q10 separately on all inputs |
| `make compare-appender` | Compare buffered row and chunk inserts with DuckDB |
| `make compare-suite` | [All six C API comparisons](bench/compare_api.py), with a combined CSV summary |
| `make bench-analytics-api` | Standalone DISTINCT, ranking, offsets, frames and joined counts |
| `make compare-analytics-api` | Compare the analytical C client across Auk and DuckDB |
| `make bench-order-api` | Standalone FTLC sort and top-K correctness and timing checks |
| `make compare-order-api` | [Compare ordered results](bench/order_api.c) using one C client across providers |
| `make bench-text-memory` | Resident storage for repeated and unique UTF-8 labels |
| `make bench-text-api` | Check the five text workloads in the FTLC client |
| `make compare-text-api` | [Measure text grouping, filtering, joins and projection](bench/text_api.c) with the same C client |
| `make bench-numeric-api` | Check DOUBLE, DECIMAL and fixed-width projections with FTLC |
| `make compare-numeric-api` | [Numeric execution and retrieval costs](bench/numeric_api.c) across providers |
| `make bench-batch-api` | Check the standalone FTLC expression, grouping and join workloads |
| `make compare-batch-api` | [Batch execution comparison](bench/batch_api.c) with DuckDB and an optional earlier Auk library |
| `make compare-duckdb-api` | [Same C client](bench/duckdb_api.c) against the Auk and DuckDB libraries, with a standalone FTLC control |
| `make conformance` | [DuckDB 2.0.1 reference replay](tests/conformance/runner.py) and per-case report under `build/conformance/` |
| `make test` | [Range](tests/range_test.c), [SQL and CSV](tests/sql_test.c), [multi-row](tests/rows_test.c), [join](tests/join_test.c), [storage](tests/storage_test.c), [stream](tests/stream_test.c), [typed](tests/typed_test.c), [schema](tests/schema_test.c) and [catalog](tests/catalog_test.c) C tests |
| `make runtime` | Saved-plan runner without the SQL compiler |
| `make package` | Build, extract and run both preview archives under `build/release/` |
| `make catalog-contract` | Catalog SQL, subqueries, grouping, windows, packed data and saved-plan compatibility |
| `make headers` | C++17 public header check |
| `make interchange` | Optional Arrow C, typed Parquet and DuckDB comparisons |
| `make bench-analytics` | [Grouped DISTINCT counts and window ranking with and without spill](bench/analytics.py) |
| `make bench-preview` | [Named table packing, queries, saved plans and sorting](bench/preview.py) |
| `make sql-contract` | Catalog, scalar, grouped, top-K, join, streaming, profile and Parquet checks in both pruning modes |
| `make storage-contract` | Independent file decoding, corruption, I/O failures and kill-and-reopen tests |
| `make ubsan` | FTLC debug build of the C suites and CLI tests. Stops on undefined behavior |
| `make portable` | Run the core and adapter suites with the host C compiler |
| `make bench` | Single-reader range kernel |
| `make bench-sql` | SQL preparation and release, then repeated prepared execution |
| `make bench-readers` | Three prepared workloads on two layouts at 1, 4 and 16 readers |
| `make compare` | [Optional comparison](bench/compare.py) with DuckDB 2.0.1 |
| `make profiles` | [Optional source-engine and file checks](docs/TOOLCHAIN.md#optional-m3-checks) |
| `make bench-disk-join` | [Lookup index size, peak RSS and process time](bench/disk_join.py) for in-memory and disk joins |
| `make bench-spill` | [Peak memory, spill traffic and elapsed time](bench/spill.py) with two budgets |
| `make bench-stream` | [Peak RSS and wall time](bench/stream.py) for CSV and Parquet file queries |
| `make bench-files` | [Parquet import, scan and join measurements](bench/files.py) |
| `make bench-storage` | [Durable writes, validated reopen, first query and reader startup](bench/storage.py) |
| `make bench-growth` | [Repeated small appends](bench/growth.c) with a pinned reader |
| `make OPT=-Os size` | Build the CLI for size and report file bytes. The default is `-O3`. |
| `make clean` | Remove the generated build directory |

Use `make bench` to time the range kernel, `make bench-sql` for SQL preparation and repeated execution, and `make bench-readers` for concurrent readers. The optional [DuckDB reference tools](bench/reference/) have their own [dependencies](bench/reference/requirements.txt).

The catalog streams native reads. The original snapshot API still materializes its table. See the [compatibility guide](docs/COMPATIBILITY.md) for supported SQL, transaction semantics and write limitations.

## License

Copyright (c) 2026 Nexushubs Software. Auk is released under the [MIT License](LICENSE).

The DuckDB compatibility declarations and upstream test cases retain their [original license and copyright notices](compat/duckdb/DUCKDB-LICENSE).
