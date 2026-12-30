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

Autocommit is the default. Use `transaction()` or explicit `begin()`, `commit()` and `rollback()`. Wrap `executemany` in a transaction for an atomic batch. Close rolls back an open transaction. A path ending in `.aukdb` opens a Auk catalog directory. Keep backups of important data during the preview. DuckDB database files are unsupported.

Use lists or tuples for positional parameters and dictionaries for named ones. Python integers support signed 128-bit values. Use finite floats, Decimal up to 38 digits, Unicode strings without embedded NULs, date and datetime values. Aware datetimes use UTC. Out-of-range datetime results and sub-microsecond timestamps raise conversion errors. A SQL failure raises a subclass of `aukdb.Error` with a numeric `code`.
