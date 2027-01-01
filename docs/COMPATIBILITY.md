# Auk compatibility and transactions

Preview.25 supports a subset of the DuckDB 2.0.1 C API and SQL dialect. Auk runs its own compiler and executor. Python and Node.js use the same C implementation. The packages are named `aukdb`. Auk reads a [subset of DuckDB database files](DUCKDB_FILES.md) in read-only mode. DuckDB extensions, Python relations, data frames and the full DuckDB ABI remain unsupported.

## Choosing a client

| Client | How to start | Scope |
| --- | --- | --- |
| [C](../compat/duckdb/README.md) | Recompile against Auk's `duckdb.h` and link `libauk_duckdb` | 151 functions, one provider per application |
| [Python](../bindings/python/README.md) | `import aukdb` then `aukdb.connect()` | CPython, cursors, typed parameters, prepared statements, context managers |
| [Node.js](../bindings/node/README.md) | `const db = await require('aukdb').connect()` | Node-API, Promise-based calls, TypeScript declarations and async batches |
| [Catalog CLI](CATALOG.md) | `auk query --dialect duckdb --sql 'SELECT 1'` | Read-only SQL, file inputs and plan compilation |
| Saved-plan runtime | `auk-runtime run --plan query.plan` | Previously compiled reads |

The [build guide](TOOLCHAIN.md#python-and-nodejs-packages) covers offline consumer tests. The private binding interface hides adapter symbols from the process. Use a fresh connection or database from each provider. Handles cannot cross library boundaries.

To migrate an existing application, inventory its SQL, parameters and API calls. Export data through an interchange format that Auk accepts. Recreate the tables, check column types and compare ordered results and failure behavior before switching. Existing DuckDB database files cannot be opened by renaming them.

## SQL coverage

The [original catalog corpus](../tests/conformance/runner.py) has 928 cases. In the DuckDB profile, 771 successful results match in values, type, shape and requested order. Another 84 cases match expected errors. There are 32 unsupported queries, five mismatched diagnostics and 36 fixture or session gaps. None of the 928 cases returned a wrong result, unexpected execution error or different result type in the reviewed run. This is a selected sample.

Changes include wider decimal arithmetic, BC and six-digit timestamp years, TIME casts, date averages with nanosecond metadata, untyped NULL results, scalar macros, correlated grouping expressions, aliases across UNION branches, mixed-side outer join conditions, two-input non-equality comma joins and arithmetic LIMIT expressions. Remaining limitations include recursive queries, complex correlated and lateral subqueries, some set operations, interval handling, ordered aggregates and several scalar functions.

The original C adapter retains its 18-digit decimal arithmetic by default. Set `duckdb_set_config(config, "auk_wide_decimals", "true")` to use up to 38 digits. This is the default in both language packages and the DuckDB catalog SQL profile. Switching can change result widths, overflow behavior and eligibility for vector execution. Recheck your memory budget and queries when switching.

## Transaction contract

Use one connection per concurrent caller. Connections to the same Database see the same committed catalog. Separate opens of `:memory:` create separate databases. Use these SQL statements in separate calls.

```sql
CREATE TABLE accounts(id INTEGER, balance BIGINT)
INSERT INTO accounts VALUES (1, 100), (2, 50)
BEGIN TRANSACTION
UPDATE accounts SET balance = balance - 17 WHERE id = 1
UPDATE accounts SET balance = balance + 17 WHERE id = 2
COMMIT
SELECT id, balance FROM accounts ORDER BY id
```

The final balances are 83 and 67. Replacing COMMIT with ROLLBACK preserves 100 and 50. The [same example](../tests/bindings/workload.json) covers a second reader, prepared updates, a delete and a checked aggregate.

- Every statement runs in autocommit unless the connection has executed `BEGIN`, `BEGIN TRANSACTION` or `START TRANSACTION`. The first catalog access, including preparation, takes the snapshot. `SET immediate_transaction_mode=true` pins it at BEGIN. This setting and the supported `default_null_order` setting affect the database.
- Readers retain their original table versions. The writer sees its own changes. Validation and publication hold the catalog write lock. A competing writer can conflict even on a disjoint row of the same table. On a conflict, roll back and retry the **whole transaction** against a new snapshot. A failed commit ends the transaction. Do not retry a failed durable publication until you have reopened and checked the state.
- After a statement error, use ROLLBACK. An aborted transaction cannot publish earlier writes. Disconnect discards outstanding changes. Nested transactions and savepoints are unsupported. Previously fetched materialized results retain their own values.
- Explicit transactions include CREATE TABLE, CREATE TABLE AS, CREATE MACRO, DROP TABLE, INSERT, UPDATE, DELETE and Appender flushes. Closing an Appender tries to flush it. Flush and close inside the transaction. Crossing a transaction boundary invalidates a pending Appender batch, so a later close cannot publish rolled-back rows.
- The first edit of a shared table copies its data. UPDATE and DELETE build a replacement version from the original rows. Budget for the old version, replacement and any versions retained by readers. Readers can release old data by ending their transactions. The [write benchmark](../bench/transactions.c) measures single-row updates and memory retention with a reader holding a snapshot.

## Writable SQL

A statement targets one resident table. Assignments read the original row. Only TRUE matches a WHERE clause. Omitting WHERE modifies the whole table. A late cast, overflow or allocation error discards partial changes and result rows.

```sql
UPDATE pairs SET a=b, b=a WHERE id=? RETURNING a,b
UPDATE items SET price=s.price FROM staging s WHERE items.id=s.id
DELETE FROM items USING obsolete o WHERE items.id=o.id RETURNING id
```

The additional FROM or USING input can be one resident table with an alias. Multiple matching rows can make UPDATE FROM ambiguous. Auk stores the first matching update and reports each matching pair. DELETE USING removes and reports each target once. Ensure the join key is unique when the choice matters. RETURNING expressions read the updated or deleted target. Without RETURNING, use the affected-row count. Indexes and pruning metadata follow the published version.

Constraints, arbitrary schema changes, views and writeback to registered CSV, Arrow, Parquet, `.auk` and `.aukpack` inputs remain unsupported. Registered files are transient and must stay immutable while in use.

## Durable catalogs

Open a path ending in `.aukdb` to create or reopen a **directory** of Auk tables. Its parent must exist. Only one writable database handle may open that directory. Use several connections on that handle. Read-only opens can share the lock with other read-only handles. All resident tables are loaded into memory on open. The application's configured memory limit must accommodate them.

Each commit writes new immutable segments for changed tables and a single manifest. CHECKPOINT rotates the manifest and permits reclamation of previous versions. Two alternating manifests preserve the preceding generation. The directory is private to Auk. Close the database before backing up the entire directory. Keep an independent backup during this preview.

On damage, writable open can fail. Preserve the original directory. Use a read-only open on a copy to inspect the newest recoverable generation, which can predate the last commit if a manifest or segment has been damaged. Recovery from corruption differs from recovery after an interrupted write. See [storage and recovery](STORAGE.md#multi-table-catalogs) and the [fault tests](../tests/transactions/durability.py).
