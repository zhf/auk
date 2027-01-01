# Auk for Python

[aukdb.com](https://aukdb.com)

Install the wheel for your Python and platform. The source distribution includes the engine and builds with a C17 compiler. No DuckDB installation is needed.

```python
import aukdb

with aukdb.connect() as db:
    db.execute("CREATE TABLE samples(k INTEGER, v BIGINT)")
    with db.transaction():
        db.executemany("INSERT INTO samples VALUES (?, ?)", [(1, 3), (2, 4)])
        db.execute("UPDATE samples SET v=v+1 WHERE k=$key", {"key": 2})
    print(db.execute("SELECT SUM(v) FROM samples").fetchone())
```

Use `Database().connect()` for multiple connections to the same in-memory catalog. Keep the Database object for as long as you need to create new connections. A cursor shares its connection's transaction. Connections serialize calls and release the GIL during native execution. A prepared statement belongs to its connection. Each prepared execution returns a new cursor. The engine materializes results before fetching.

Autocommit is the default. Use `transaction()` or explicit `begin()`, `commit()` and `rollback()`. Wrap `executemany` in a transaction for an atomic batch. Close rolls back an open transaction. A path ending in `.aukdb` opens an Auk catalog directory. Keep backups of important data during the preview. Open an existing checkpointed DuckDB database with `aukdb.connect("analytics.duckdb", read_only=True)`. Auk reads supported flat tables directly from unencrypted storage formats 64 and 69. Close the writer first. Auk refuses files with pending write-ahead logs and never writes to DuckDB files.

Use lists or tuples for positional parameters and dictionaries for named ones. Python integers support signed 128-bit values. Use finite floats, Decimal up to 38 digits, Unicode strings without embedded NULs, date and datetime values. Aware datetimes use UTC. Out-of-range datetime results and sub-microsecond timestamps raise conversion errors. A SQL failure raises a subclass of `aukdb.Error` with a numeric `code`.

## Agent tools and Arrow

Use a read-only agent for local CSV and flat Parquet files. Supply existing directories for the inputs, private results and optional exports. The host chooses these grants. Each call returns a dictionary containing a bounded preview or structured errors.

```python
import aukdb

db = aukdb.Agent("data", session="private", export_root="exports", preview_rows=5)
response = db.run("SELECT store, SUM(price) AS total FROM sales GROUP BY store",
                  keep_as="totals").tool_result()
if "errors" not in response:
    print(db.sql("SELECT COUNT(*) FROM totals"))
    db.export("totals", "totals.parquet")
    with db.result("totals", batch_rows=1024).batches() as reader:
        for batch in reader:
            print(batch.num_rows)
```

The optional PyArrow package supplies the Python batch reader. Call `db.result("totals").arrow()` to collect all batches into a table. Other Arrow consumers can use `__arrow_c_stream__` directly. Use `db.table("sales", types={"price": "decimal(12,2)"}, null_token="N/A")` to declare a CSV, `db.inspect()` for profiles and `db.forget("totals")` to remove a session result. SQL mistakes stay in the response. A missing or invalid stream raises an exception.

## Check and reproduce a result

With the same agent and its retained table, run these calls before forgetting the result. Check each response for errors before continuing. Verification uses a private scratch directory and the original inputs. Receipts contain SQL literals, so review them before sharing.

```python
db.assert_sql("SELECT COUNT(*) > 0 FROM totals")
db.receipt("totals", "sales.receipt")
print(db.verify("sales.receipt"))
```
