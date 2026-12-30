from datetime import date, datetime, timezone, timedelta
from decimal import Decimal
from pathlib import Path
import gc
import importlib.util
import json
import sys
import threading
import weakref

if len(sys.argv) > 1 and sys.argv[1] == "reference-first":
    import duckdb
import tealdb

if len(sys.argv) > 1:
    import duckdb

    assert duckdb.__version__ == "2.0.1"
else:
    assert importlib.util.find_spec("duckdb") is None


def workload(writer, reader):
    for name, sql, *args in json.loads(Path(__file__).with_name("workload.json").read_text()):
        client = {"writer": writer, "reader": reader}[name]
        result = client.execute(sql, args[0] if args else [])
        if len(args) == 2:
            actual = result.fetchall()
            assert actual == list(map(tuple, args[1])), (sql, actual)


def expect(kind, action):
    try:
        action()
    except kind:
        return
    raise AssertionError(f"expected {kind}")


if len(sys.argv) > 1:
    with duckdb.connect() as ref:
        workload(ref, ref.cursor())

with tealdb.Database() as db, db.connect() as a, db.connect() as b:
    workload(a, b)
    with a.cursor() as cursor:
        cursor.execute("SELECT id AS k, balance AS k FROM accounts ORDER BY id")
        assert [f[:2] for f in cursor.description] == [("k", "INTEGER"), ("k", "BIGINT")]
        assert cursor.fetchone() == (1, 83)
        assert cursor.fetchmany(10) == [(2, 67)] and cursor.fetchone() is None
    expect(tealdb.OperationalError, cursor.fetchall)

    with a.prepare(
        "UPDATE accounts SET balance=balance+$delta WHERE id=$target RETURNING balance"
    ) as stmt:
        try:
            with a.transaction():
                r = stmt.execute({"target": 1, "delta": 1})
                assert r.fetchone() == (84,)
                raise LookupError
        except LookupError:
            pass
        assert stmt.execute({"delta": 0, "target": 1}).fetchone() == (83,)
        expect(tealdb.ProgrammingError, lambda: stmt.execute({"delta": 0, "missing": 1}))
        assert stmt.execute([1, 1]).fetchall() == [(84,)]
    expect(tealdb.OperationalError, lambda: stmt.execute([1, 2]))

    values = [
        None,
        True,
        -(2**127),
        2**127 - 1,
        2**53 + 1,
        0.125,
        "Teal 🦆",
        "",
        date(1969, 12, 31),
        datetime(2000, 2, 29, 1, 2, 3, 456789),
        datetime(2001, 1, 1, 0, 0, 0, 100, tzinfo=timezone(timedelta(hours=8))),
        Decimal("-0.045"),
        Decimal("9999999999999999999999999999.0000000001"),
    ]
    for v in values:
        got = a.execute("SELECT ? AS value", [v]).fetchone()[0]
        assert got == v and type(got) is type(v), (got, v)
    expect(tealdb.DataError, lambda: a.execute("SELECT ?", [2**127]))
    expect(tealdb.DataError, lambda: a.execute("SELECT ?", [float("nan")]))
    expect(ValueError, lambda: a.execute("SELECT ?", ["x\0y"]))
    expect(tealdb.ProgrammingError, lambda: a.execute("SELECT x_missing FROM accounts"))
    expect(tealdb.ProgrammingError, lambda: a.execute("SELECT ?+?", [2]))
    expect(tealdb.DataError, lambda: a.execute("SELECT 'bad'::INTEGER"))
    a.execute("CREATE TABLE values_table(i BIGINT)")
    a.executemany("INSERT INTO values_table VALUES (?)", ((i,) for i in range(3000)))
    assert a.rowcount == 3000
    assert list(a.execute("SELECT i FROM values_table ORDER BY i")) == [(i,) for i in range(3000)]
    a.execute("CREATE MACRO increment(v) AS v + 1")
    assert a.execute("SELECT increment(6)").fetchone() == (7,)
    assert a.execute("SELECT SUM(i::DECIMAL(18,2)) FROM values_table").fetchone() == (
        Decimal("4498500.00"),
    )
    a.begin()
    a.execute("DELETE FROM accounts")
    a.close()
    assert b.execute("SELECT COUNT(*) FROM accounts").fetchone() == (2,)
    a.close()
    created = db.connect()
    weak = weakref.ref(created)
    created.begin()
    created.execute("DELETE FROM accounts")
    del created
    gc.collect()
    assert weak() is None
    assert b.execute("SELECT COUNT(*) FROM accounts").fetchone() == (2,)

# A concurrent close must wait until a running query releases its handle.
for _ in range(10):
    conn = tealdb.connect()
    errors = []

    def query():
        try:
            conn.execute("SELECT SUM(i) FROM range(100000) t(i)")
        except tealdb.OperationalError as exc:
            if exc.code != 21:
                errors.append(exc)
        except BaseException as exc:
            errors.append(exc)

    worker = threading.Thread(target=query)
    worker.start()
    conn.close()
    worker.join()
    assert not errors, errors
print("Python binding checks passed", sys.argv[1:])

import tempfile

with tempfile.TemporaryDirectory() as temporary:
    path = Path(temporary) / "db.tdb"
    huge = Decimal("999999999999999999999999999999999999.99")
    with tealdb.connect(path) as c:
        c.execute("CREATE TABLE records(k INTEGER, price DECIMAL(38,2), label VARCHAR)")
        with c.transaction():
            c.execute("INSERT INTO records VALUES (?, ?, ?)", [1, huge, "α"])
            c.execute("INSERT INTO records VALUES (?, ?, ?)", [2, None, ""])
        c.execute("CREATE MACRO triple(x) AS x*3")
        c.begin()
        c.execute("DELETE FROM records")
    with tealdb.connect(path, read_only=True) as c:
        assert c.execute("SELECT triple(k),price,label FROM records ORDER BY k").fetchall() == [
            (3, huge, "α"),
            (6, None, ""),
        ]
        expect(tealdb.Error, lambda: c.execute("DELETE FROM records"))
