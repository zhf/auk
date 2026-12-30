"""Optional M3 reference checks with real engines and independent Parquet writers."""
from contextlib import contextmanager
from itertools import product
from pathlib import Path
import subprocess
import sys
import tempfile

import duckdb
import pyarrow as pa
import pyarrow.parquet as parquet

from m3_test import render
from sql_contract import encode, MAX

EXE = str(Path(sys.argv[1]).resolve(strict=True))
ROWS = [(-1, 3), (0, -4), (1, None), (1, 5), (3, 5), (4, -8), (None, 5), (None, None)]
DIM = [(1, 9), (0, -1), (1, 10), (4, None), (None, 12)]
JOIN = " FROM events AS e LEFT JOIN lookup AS l ON e.event_id = l.event_id"
RANGE = " WHERE event_id >= $1 AND event_id < $2"
CASES = [
    ("SELECT MIN(amount), MAX(amount), COUNT(*), SUM(amount)::BIGINT FROM events", ()),
    ("SELECT COUNT(*),COUNT(amount),MIN(amount),MAX(amount) FROM events" + RANGE, (2, 2)),
    ("SELECT event_id, MIN(amount), MAX(amount) FROM events" + RANGE +
     " GROUP BY event_id HAVING COUNT(*) >= $3 ORDER BY event_id", (-2, 8, 2)),
    ("SELECT event_id, COUNT(*) FROM events GROUP BY event_id HAVING MAX(amount) <> 3 "
     "ORDER BY event_id DESC", ()),
    ("SELECT COUNT(*),COUNT(l.amount),MIN(l.amount),MAX(l.amount)" + JOIN, ()),
    ("SELECT l.amount,MIN(e.amount),MAX(e.amount)" + JOIN +
     " GROUP BY l.amount HAVING COUNT(e.amount) >= $1 ORDER BY l.amount", (1,)),
    ("SELECT SUM(amount)::BIGINT FROM events" + RANGE, (0, 4)),
    ("SELECT SUM(amount)::BIGINT FROM events" + RANGE, (4, 0)),
    ("SELECT COUNT(amount) FROM events" + RANGE, (-2, 2)),
    ("SELECT COUNT(*) FROM events" + RANGE, (2, 2)),
    ("SELECT event_id, amount FROM events ORDER BY amount DESC, event_id DESC LIMIT $1", (8,)),
    ("SELECT event_id, amount FROM events ORDER BY amount DESC NULLS LAST, event_id LIMIT $1", (8,)),
    ("SELECT event_id, amount FROM events" + RANGE +
     " ORDER BY amount ASC NULLS FIRST, event_id DESC LIMIT $3", (-2, 5, 3)),
    ("SELECT event_id % 3, SUM(amount)::BIGINT, COUNT(*), COUNT(amount) FROM events "
     "GROUP BY event_id % 3 ORDER BY event_id % 3 DESC", ()),
    ("SELECT amount, COUNT(*) FROM events GROUP BY amount ORDER BY amount ASC NULLS FIRST", ()),
    ("SELECT e.event_id,e.amount,l.event_id,l.amount" + JOIN, ()),
    ("SELECT e.event_id,e.amount,l.amount" + JOIN.replace("LEFT", "INNER") +
     " WHERE e.event_id >= $1 AND e.event_id < $2", (-1, 3)),
    ("SELECT COUNT(l.event_id)" + JOIN, ()),
    ("SELECT SUM(l.amount)::BIGINT" + JOIN, ()),
    ("SELECT l.amount, SUM(e.amount)::BIGINT, COUNT(e.amount), COUNT(*)" + JOIN +
     " GROUP BY l.amount ORDER BY l.amount DESC", ()),
]


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True, timeout=60).stdout


@contextmanager
def postgres():
    # Use a private directory and Unix socket. Never use a configured server.
    bindir = Path(run("pg_config", "--bindir").strip())
    if " 18." not in run(bindir / "postgres", "--version"):
        raise RuntimeError("PostgreSQL 18 is required")
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="teal-pg-") as tmp:
        data = Path(tmp) / "db"
        run(bindir / "initdb", "-D", data, "--no-locale", "-E", "UTF8", "-U", "teal",
            "--auth-host=reject", "--auth-local=trust")
        control = [bindir / "pg_ctl", "-D", data, "-w"]
        run(*control, "-l", Path(tmp) / "server.log", "-o",
            f"-c listen_addresses='' -c unix_socket_directories={tmp}", "start")
        try:
            cmd = [bindir / "psql", "-X", "-qAt", "-h", tmp, "-U", "teal", "-d", "postgres",
                   "-F", ",", "-P", "null=NULL", "-v", "ON_ERROR_STOP=1"]
            yield cmd
        finally:
            run(*control, "-m", "immediate", "stop")


def teal(sql, params, left, right=None, dialect="native", unordered=False, error=False, pushdown=False):
    args = [EXE, "--dialect", dialect, "query", "--input", str(left), "--sql", sql]
    if pushdown:
        args.append("--parquet-pushdown")
    if right:
        args += ["--lookup", str(right)]
    for v in params:
        args += ["--bind", str(v)]
    for flags in ([], ["--no-prune"]):
        p = subprocess.run(args + flags, capture_output=True, timeout=30)
        if error:
            if p.returncode <= 0 or p.stdout or not p.stderr:
                raise AssertionError((sql, p))
            yield p.stderr
        else:
            if p.returncode or p.stderr:
                raise AssertionError((sql, p.stderr))
            yield sorted(p.stdout.splitlines()) if unordered else p.stdout


def fixtures():
    for name, rows in (("events", ROWS), ("lookup", DIM)):
        yield f"CREATE TABLE {name}(event_id BIGINT, amount BIGINT)"
        values = ",".join(f"({i if i is not None else 'NULL'},"
                          f"{v if v is not None else 'NULL'})" for i, v in rows)
        yield f"INSERT INTO {name} VALUES {values}"


def check_profiles(db, pg, tmp):
    left, right = tmp / "left.csv", tmp / "right.csv"
    left.write_text(encode(ROWS))
    right.write_text(encode(DIM))
    for statement in fixtures():
        db.execute(statement)
        run(*pg, "-c", statement)
    checked = 0
    for dialect in ["duckdb", "postgres"]:
        for sql, params in CASES:
            if dialect == "duckdb":
                cursor = db.execute(sql, list(params))
                if not all(str(col[1]) == "BIGINT" for col in cursor.description):
                    raise AssertionError(cursor.description)
                expected = render(cursor.fetchall())
            else:
                types = "(" + ",".join(["BIGINT"] * len(params)) + ")" if params else ""
                args = "(" + ",".join(map(str, params)) + ")" if params else ""
                result = run(*pg, "-c", f"PREPARE stmt {types} AS {sql}; "
                             "SELECT array_to_string(result_types, ',') FROM pg_prepared_statements "
                             f"WHERE name='stmt'; EXECUTE stmt{args};")
                columns, _, output = result.partition("\n")
                if set(columns.split(",")) != {"bigint"}:
                    raise AssertionError((sql, columns))
                expected = output.encode()
            unordered = "JOIN" in sql and "ORDER BY" not in sql
            if unordered:
                expected = sorted(expected.splitlines())
            for actual in teal(sql, params, left, right if "JOIN" in sql else None, dialect, unordered):
                if expected != actual:
                    raise AssertionError((dialect, sql, expected, actual))
                checked += 1
    print(f"Verified {checked} typed profile comparisons across both pruning modes.")


def check_typed(db, pg, tmp):
    """Compare exact type names and normalized values, including typed NULLs."""
    from datetime import date, datetime, timezone
    kinds = {
        "text": [(1, "é"), (2, None), (3, "東京"), (4, "tea"), (5, "é")],
        "date": [(1, "2000-02-29"), (2, None), (3, "1969-12-31"), (4, "2020-01-15")],
        "timestamp": [(1, "1999-12-31T23:59:59Z"), (2, "2024-03-01T03:30:00+08:00"), (3, None)],
        "bigint": [(0, -7), (1, None), (2, 0), (3, 9), (4, 1)],
        "double": [(0, -7.5), (1, None), (2, 0.0), (3, 9.25), (4, 1.5)],
        "boolean": [(0, True), (1, None), (2, False), (3, True), (4, False)],
    }
    cases = [
        ("text", "SELECT event_id,COALESCE(amount,'missing'),amount='東京' FROM events",
         ("bigint","text","boolean")),
        ("text", "SELECT amount,COUNT(*) FROM events GROUP BY amount ORDER BY amount", ("text","bigint")),
        ("text", "SELECT MIN(amount),MAX(amount) FROM events", ("text","text")),
        ("date", "SELECT event_id,amount FROM events WHERE amount>=DATE '2000-02-29'", ("bigint","date")),
        ("date", "SELECT MIN(amount),MAX(amount) FROM events", ("date","date")),
        ("timestamp", "SELECT event_id,amount FROM events ORDER BY amount DESC NULLS LAST LIMIT 3",
         ("bigint","timestamp")),
        ("bigint", "SELECT event_id,amount*2+1,amount>0,amount IS NULL FROM events",
         ("bigint","bigint","boolean","boolean")),
        ("bigint", "SELECT COALESCE(amount,0),CASE WHEN amount>0 THEN amount ELSE 0 END "
         "FROM events WHERE amount IS NULL OR NOT (amount<0)", ("bigint","bigint")),
        ("bigint", "SELECT amount/2 FROM events WHERE amount IS NOT NULL", ("division",)),
        ("bigint", "SELECT COUNT(*),COUNT(amount) FROM events WHERE amount%2<>0", ("bigint","bigint")),
        ("bigint", "SELECT event_id,CAST(amount AS DOUBLE PRECISION)/2 FROM events", ("bigint","double")),
        ("double", "SELECT event_id,amount>0,COALESCE(amount,0)*2 FROM events", ("bigint","boolean","double")),
        ("double", "SELECT AVG(amount),SUM(amount),MIN(amount),MAX(amount) FROM events", ("double",)*4),
        ("double", "SELECT event_id%2,AVG(amount),SUM(amount) FROM events "
         "GROUP BY event_id%2 ORDER BY event_id%2", ("bigint","double","double")),
        ("double", "SELECT event_id,amount FROM events ORDER BY amount DESC NULLS LAST,event_id LIMIT 5",
         ("bigint","double")),
        ("boolean", "SELECT event_id,NOT amount,amount OR TRUE,amount AND NULL FROM events",
         ("bigint","boolean","boolean","boolean")),
        ("boolean", "SELECT COUNT(*) FROM events WHERE amount OR amount IS NULL", ("bigint",)),
        ("boolean", "SELECT amount, COUNT(*) FROM events GROUP BY amount ORDER BY amount",
         ("boolean","bigint")),
    ]

    def normalize(text, types):
        rows = []
        for line in text.splitlines():
            cells = line.split(",")
            if len(cells) != len(types):
                raise AssertionError((line, types))
            row = []
            for cell, kind in zip(cells, types):
                if cell == "NULL":
                    row.append(None)
                elif kind == "boolean":
                    row.append({"t": True, "true": True, "f": False, "false": False}[cell])
                elif kind == "double":
                    row.append(float(cell))
                elif kind == "text":
                    row.append(cell)
                elif kind == "date":
                    row.append(date.fromisoformat(cell))
                elif kind == "timestamp":
                    t = cell.replace("Z", "+00:00")
                    if t[-3:-2] in ("+", "-"):
                        t += ":00"
                    row.append(datetime.fromisoformat(t).astimezone(timezone.utc))
                else:
                    row.append(int(cell))
            rows.append(tuple(row))
        return rows

    checked = 0
    for name, sql, columns in cases:
        data = kinds[name]
        path = tmp / (name + ".csv")
        path.write_text(encode(data))
        dbtype = {"double": "double precision", "timestamp": "timestamp with time zone"}.get(name, name)
        ddl = "CREATE TEMP TABLE events(event_id bigint, amount " + dbtype + ")"
        insert = "INSERT INTO events VALUES " + ",".join(
            f"({i},{repr(a) if a is not None else 'NULL'})" for i, a in data)
        for dialect in (["duckdb", "postgres"] if pg else ["duckdb"]):
            types = tuple(("bigint" if dialect == "postgres" else "double")
                          if c == "division" else c for c in columns)
            if dialect == "duckdb":
                db.execute(ddl)
                db.execute(insert)
                cursor = db.execute(sql)
                actual_types = tuple(str(c[1]).lower() for c in cursor.description)
                expected = cursor.fetchall()
                db.execute("DROP TABLE temp.events")
            else:
                result = run(*pg, "-c", f"{ddl}; {insert}; PREPARE test AS {sql}; "
                             "SELECT array_to_string(result_types,',') FROM pg_prepared_statements "
                             "WHERE name='test'; EXECUTE test;")
                schema, _, output = result.partition("\n")
                actual_types = tuple(schema.replace("double precision","double").split(","))
                expected = normalize(output, types)
            actual_types = tuple({"timestamp with time zone": "timestamp", "varchar": "text"}.get(t,t)
                                 for t in actual_types)
            if actual_types != types:
                raise AssertionError((dialect, sql, actual_types, types))
            for flags in ([], ["--no-prune"]):
                cmd = [EXE, "query","--input",str(path),"--dialect",dialect,
                       "--amount-type",name,"--sql",sql,*flags]
                actual = normalize(run(*cmd), types)
                if "ORDER BY" not in sql:
                    actual.sort(key=repr)
                    expected.sort(key=repr)
                if actual != expected:
                    raise AssertionError((dialect, sql, actual, expected))
                checked += 1
    print(f"Verified {checked} expression and input-type comparisons.")


def check_errors(db, pg, tmp):
    path = tmp / "overflow.csv"
    path.write_text(encode([(77, MAX), (77, 1)]))
    insert = f"INSERT INTO events VALUES (77,{MAX}),(77,1)"
    db.execute(insert)
    run(*pg, "-c", insert)
    cases = [
        ("SELECT SUM(amount)::BIGINT FROM events WHERE event_id>=77 AND event_id<78",
         duckdb.ConversionException, "22003", b"BIGINT result out of range"),
        ("SELECT COUNT(missing) FROM events WHERE event_id>=0 AND event_id<1",
         duckdb.BinderException, "42703", b"binding error"),
        ("SELECT COUNT(*) FROM events WHERE event_id>=0 AND event_id<",
         duckdb.ParserException, "42601", b"syntax error"),
        ("SELECT event_id, amount FROM events ORDER BY amount LIMIT -1",
         duckdb.BinderException, "2201W", b"LIMIT must be a nonnegative BIGINT"),
    ]
    checked = 0
    for sql, exception, sqlstate, message in cases:
        try:
            db.execute(sql).fetchall()
        except exception:
            pass
        else:
            raise AssertionError(("DuckDB accepted", sql))
        proc = subprocess.run([*pg, "-v", "VERBOSITY=verbose", "-c", sql],
                              capture_output=True, text=True, timeout=10)
        if not proc.returncode or sqlstate not in proc.stderr:
            raise AssertionError((sql, sqlstate, proc.stderr))
        for dialect in ("duckdb", "postgres"):
            for diagnostic in teal(sql, (), path, dialect=dialect, error=True):
                if message not in diagnostic:
                    raise AssertionError((sql, diagnostic))
                checked += 1
    print(f"Verified {checked} profile error comparisons.")


def check_writers(db, tmp):
    path = tmp / "source.parquet"
    query = "SELECT event_id, amount FROM events ORDER BY amount DESC NULLS LAST, event_id LIMIT 50000"
    checked = 0

    def compare():
        nonlocal checked
        expected = render(db.execute(query.replace("FROM events", "FROM read_parquet(?)"),
                                     [str(path)]).fetchall())
        for actual in teal(query, (), path):
            if actual != expected:
                raise AssertionError((actual[:100], expected[:100]))
            checked += 1
        filtered = query.replace("ORDER BY", "WHERE event_id >= $1 AND event_id < $2 ORDER BY")
        params = (7, 8015)
        expected = render(db.execute(filtered.replace("FROM events", "FROM read_parquet($3)"),
                                     [*params, str(path)]).fetchall())
        for actual in teal(filtered, params, path, dialect="postgres", pushdown=True):
            if actual != expected:
                raise AssertionError((actual[:100], expected[:100]))
            checked += 1

    for n in [0, 1, 3, 7, 8, 256, 301, 5000, 17000]:
        table = pa.table({"amount": pa.array([None if i % 5 == 0 else 1 - i % 17 for i in range(n)],
                                             type=pa.int64()),
                          "note": ["ignored"] * n,
                          "event_id": pa.array([None if i % 7 == 1 else n - i for i in range(n)],
                                               type=pa.int64())})
        for dictionary, codec, version in product((False, True), ("snappy", "none"), ("1.0", "2.0")):
            parquet.write_table(table, path, use_dictionary=dictionary, compression=codec,
                                data_page_version=version, row_group_size=3123,
                                data_page_size=256, write_page_checksum=True)
            compare()
        for codec in ("snappy", "uncompressed"):
            db.execute(f"COPY (SELECT i AS event_id, CASE WHEN i%7=0 THEN NULL ELSE i%9 END "
                       f"AS amount FROM range({n}) t(i)) TO '{path}' (FORMAT parquet, "
                       f"COMPRESSION {codec}, ROW_GROUP_SIZE 2048)")
            compare()
    required = pa.schema([pa.field("amount", pa.int64(), nullable=False),
                          pa.field("event_id", pa.int64(), nullable=False)])
    parquet.write_table(pa.table({"amount": [MAX, -7], "event_id": [-1, 0]}, schema=required), path)
    compare()
    for dtype in (pa.uint64(), pa.timestamp("us"), pa.int32()):
        parquet.write_table(pa.table({"event_id": pa.array([1], type=dtype), "amount": [42]}), path)
        list(teal(query, (), path, error=True))
        checked += 2
    # A first group outside the BIGINT range may cancel in the next. The
    # unfiltered query includes NULL IDs, while the range excludes them.
    table = pa.table({"event_id": [0, 0, 0, None, 5, 5],
                      "amount": [MAX, 1, -1, -7, None, 0]})
    parquet.write_table(table, path, row_group_size=2, write_page_checksum=True)
    for sql in ("SELECT SUM(amount)::BIGINT,MIN(amount),MAX(amount),COUNT(*) FROM events",
                "SELECT event_id,SUM(amount)::BIGINT,COUNT(*) FROM events GROUP BY event_id "
                "HAVING COUNT(*)>=2 ORDER BY event_id",
                "SELECT event_id,amount FROM events ORDER BY amount DESC,event_id LIMIT 4"):
        expected = render(db.execute(sql.replace("FROM events", "FROM read_parquet(?)"),
                                     [str(path)]).fetchall())
        for actual in teal(sql, (), path, dialect="duckdb"):
            if actual != expected:
                raise AssertionError((sql, actual, expected))
            checked += 1
    data = bytearray(path.read_bytes())
    last = parquet.ParquetFile(path).metadata.row_group(2).column(1)
    data[last.dictionary_page_offset + last.total_compressed_size - 1] ^= 1
    path.write_bytes(data)
    sql = "SELECT COUNT(*) FROM events WHERE event_id>=0 AND event_id<1"
    list(teal(sql, (), path, error=True))
    checked += 2
    for actual in teal(sql, (), path, pushdown=True):
        if actual != b"3\n":
            raise AssertionError(actual)
        checked += 1
    print(f"Verified {checked} independent Parquet checks with DuckDB and PyArrow.")


def main():
    if duckdb.__version__ != "2.0.1":
        raise RuntimeError("DuckDB 2.0.1 required")
    with tempfile.TemporaryDirectory() as tmp, duckdb.connect() as db:
        with postgres() as pg:
            print("DuckDB", duckdb.__version__, "PyArrow", pa.__version__, "PostgreSQL",
                  run(*pg, "-c", "SHOW server_version").strip(), flush=True)
            check_profiles(db, pg, Path(tmp))
            check_typed(db, pg, Path(tmp))
            check_errors(db, pg, Path(tmp))
        check_writers(db, Path(tmp))


if __name__ == "__main__":
    main()
