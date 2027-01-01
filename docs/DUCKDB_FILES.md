# Reading DuckDB files with Auk

Auk reads supported DuckDB checkpoints in C17. The storage reader uses Auk’s catalog and executor. The production build has no DuckDB library or service dependency.

## Before opening a file

Close the DuckDB writer cleanly. If the database needs recovery, use DuckDB to open it, run [CHECKPOINT](https://duckdb.org/docs/2.0/sql/statements/checkpoint) and close it before making a snapshot. Keep the original database and any write-ahead log together. Deleting a WAL or copying a live main file by itself can lose committed changes.

Auk opens a regular local file read-only and requests a shared POSIX record lock. It rejects a conflicting writer, symbolic links and files with an adjacent `.wal`, `.wal.checkpoint` or `.wal.recovery`. It never creates or updates the database, recovers a WAL or upgrades the storage format. Keep the path and file unchanged for the catalog lifetime. Use a local filesystem with working locks. Run DuckDB writers in a separate process. POSIX locks are process scoped, so unrelated code in the same process can release a lock by closing another descriptor for the same file.

## CLI and SQL

```sh
./build/auk duckdb-info analytics.duckdb
./build/auk query --duckdb analytics.duckdb --header \
    --sql 'SELECT region, SUM(revenue) AS revenue FROM sales GROUP BY region ORDER BY region'
./build/auk query --attach src=analytics.duckdb --workers 4 --stats \
    --sql 'SELECT COUNT(*) FROM src.sales'
```

`duckdb-info` reads the catalog and returns table name, column name and SQL type as CSV. Data blocks and codecs are checked as the corresponding columns are scanned. The CLI accepts one database per invocation and can combine it with regular `--table` inputs. The following attachment prefix is also supported by `auk query` and `auk compile`.

```sql
ATTACH 'analytics.duckdb' AS src (READ_ONLY);
SELECT region, SUM(revenue) FROM src.sales GROUP BY region ORDER BY region;
```

Use `--sql` to pass both statements in one argument. In a connection-based client, submit each statement separately. An alias qualifies tables as `src.sales` for the main schema or `src.reporting.sales` for a named schema. Without an alias these become `sales` and `reporting.sales`. Alias and table names together must fit 63 UTF-8 bytes. If a name is ambiguous or conflicts with an existing registration, attachment fails as a unit.

Select the SQL profile separately with `--dialect duckdb` when needed. The input format does not change SQL semantics. Saved plans can be compiled with the same inputs and run with `auk-runtime run --duckdb analytics.duckdb --plan report.plan`. Reuse the same alias when the saved plan references qualified names. The runtime contains no SQL parser. Agent SQL does not accept attachment commands.

## Client APIs

- C callers can use `auk_catalog_attach_duckdb(catalog, path, alias, &error)` from [auk_catalog.h](../include/auk_catalog.h). Pass NULL for an unqualified registration. Destroy the catalog after all queries to release the file. Register sources before sharing the catalog between threads.
- The [C adapter](../compat/duckdb/README.md) accepts a `.duckdb` filename with `duckdb_open` or `duckdb_open_ext`. Automatic and read-only modes open the database read-only. Explicit read-write mode fails. For SQL attachment, use an idle writable in-memory catalog. Attached tables are immutable. Copy selected data into a local table with `CREATE TABLE local AS SELECT * FROM src.sales` if needed.
- Python supports `aukdb.connect("analytics.duckdb", read_only=True)`. Node.js supports `await connect("analytics.duckdb", { access_mode: "read_only" })`. Both use the C adapter.
- The [browser API](../bindings/wasm/README.md#read-a-duckdb-snapshot) takes an immutable snapshot through `await db.attachDuckDB("src", file)`. The browser cannot inspect sibling WAL files or enforce native file locking. Only supply a standalone snapshot from a closed database.

## Storage coverage and limits

This preview reads a subset of [DuckDB storage versions](https://duckdb.org/docs/2.0/internals/storage) 64 and 69. A DuckDB release can write several storage versions. The reader checks the on-disk version. Tests include files written with DuckDB 1.0.0, 1.4.3 and 2.0.1.

| Area | Coverage |
| --- | --- |
| Layout | Unencrypted, little-endian, 2,048-value vectors and power-of-two blocks from 16 to 256 KiB |
| Tables | Flat physical columns, multiple tables and row groups, named schemas, checkpointed deletion masks, gaps left by reclaimed row groups, ordinary NOT NULL and primary key metadata |
| Types | BOOLEAN, signed integers through BIGINT, FLOAT, DOUBLE, VARCHAR, DATE, TIME, TIMESTAMP, TIMESTAMP_NS, TIMESTAMPTZ and DECIMAL through precision 18 |
| Encodings | Constant, uncompressed, RLE, bit packing, dictionary, FSST, DICT_FSST, ALP, ALPRD, Roaring Boolean values, plain and Roaring validity |
| Execution | Column projection, integer range pruning and eligible parallel scans over whole row groups. The default is serial. Use `--workers 1` through `--workers 16`. |

TINYINT widens to SMALLINT. Values must also fit [Auk’s scalar limits](CATALOG.md#scalar-queries-and-profiles). Unsupported layouts include nested and extension types, generated columns, most expressions in schema metadata, views, sequences, overflow strings, Zstandard and encrypted files. Unsupported catalog entries can prevent the entire attachment. An unsupported segment can fail when its column is first read. The reader does not load or execute stored SQL or index code.

The existing catalog limits of 16 tables and 32 columns apply. A row group may contain up to 1,048,576 physical rows. The reader limits metadata streams to 64 MiB and projected cells plus retained string buffers to 256 MiB per active row group. Decoder storage, metadata and output sit outside the operator workspace limit. Concurrent workers can each decode one group. `--no-prune` disables projection and row group pruning on ordinary scans. The engine can build a budgeted, execution-local lookup for eligible correlated EXISTS predicates.

## Verification

- `make duckfile-test` checks frozen checkpoints, file integrity, writer exclusion, overlapping readers, saved plans and error cleanup. The [fixture data](../tests/duckfile/checkpoints.json) includes the original SQL and two compressed snapshots.
- `make duckfile-reference` uses the optional DuckDB 2.0.1 test environment to generate fresh checkpoints, test projections and joins, and verify committed deletes against DuckDB.
- `make tpch-setup` followed by `make duckfile-tpch` checks the ordered values of all 22 pinned queries against the same SF 0.01 file, including a byte-for-byte check after the queries. This is a correctness test. The resident CSV performance comparison measures a different execution path.
