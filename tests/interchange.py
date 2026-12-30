"""Round-trip Arrow's public C ABI and compare typed Parquet to PyArrow and DuckDB."""
import csv
import ctypes as ct
from datetime import date, datetime, timezone
from decimal import Decimal
from io import StringIO
from itertools import product
from pathlib import Path
import subprocess
import sys
import tempfile
import duckdb
import pyarrow as pa
import pyarrow.parquet as pq

exe, libpath = (Path(x).resolve(strict=True) for x in sys.argv[1:])
lib = ct.CDLL(str(libpath))
ptr = ct.c_void_p
size = ct.c_size_t
cs = ct.c_char_p
checks = 0


def check(ok, message):
    global checks
    if not ok:
        raise AssertionError(message)
    checks += 1


def call(name, types, *args):
    func = getattr(lib, "teal_" + name)
    func.argtypes = types
    func.restype = None if name.endswith("destroy") else ct.c_int
    rc = func(*args)
    check(not rc, (name,rc))


def release(obj, offset):
    fn = ptr.from_buffer(obj, offset * ct.sizeof(ptr)).value
    check(bool(fn), "missing release callback")
    ct.CFUNCTYPE(None,ptr)(fn)(obj)


def arrow(batch, stream):
    # Arrays and schemas follow the Arrow C ABI on the two 64-bit targets.
    arr = (ct.c_int64 * 10)()
    desc = (ct.c_int64 * 9)()
    incoming = (ct.c_int64 * 5)()
    cat, plan, output = ptr(),ptr(),ptr()
    call("catalog_create",[ptr],ct.byref(cat))
    if stream:
        reader = pa.RecordBatchReader.from_batches(batch.schema,[batch,batch.slice(2,7)])
        reader._export_to_c(ct.addressof(incoming))
        call("catalog_stream",[ptr,cs,ptr],cat,b"items",incoming)
        release(incoming,3)
    else:
        batch._export_to_c(ct.addressof(arr),ct.addressof(desc))
        call("catalog_arrow",[ptr,cs,ptr,ptr],cat,b"items",desc,arr)
    call("compile",[ptr,cs,ptr,size,ptr,ptr],cat,b"SELECT * FROM items",None,0,ct.byref(plan),None)
    call("run",[ptr,ptr,ptr,size,ptr,ptr,ptr],cat,plan,None,0,None,ct.byref(output),None)
    call("program_destroy",[ptr],plan)
    call("catalog_destroy",[ptr],cat)
    if stream:
        outgoing = (ct.c_int64 * 5)()
        call("output_stream",[ptr,size,ptr],output,5,outgoing)
        reader = pa.RecordBatchReader._import_from_c(ct.addressof(outgoing))
        result = reader.read_all()
        expected = pa.Table.from_batches([batch,batch.slice(2,7)])
        check(result.equals(expected),"Arrow stream changed values or types")
    else:
        release(arr,8)
        release(desc,7)
        call("output_arrow",[ptr,ptr,ptr],output,desc,arr)
        call("output_destroy",[ptr],output)
        result = pa.RecordBatch._import_from_c(ct.addressof(arr),ct.addressof(desc))
        check(result.equals(batch),"Arrow batch changed values or types")


def render(x):
    if x is None:
        return "NULL"
    if isinstance(x, datetime):
        return x.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%fZ")
    if isinstance(x, bool):
        return str(x).lower()
    return str(x)


def query(path, sql, expected):
    for flags in ([],["--no-prune","--spill","--memory-limit","1024"]):
        p = subprocess.run([exe,"query","--table",f"items={path}","--sql",sql,*flags],
                           capture_output=True,text=True,timeout=30)
        check(not p.returncode,(sql,p.stderr))
        rows = list(csv.reader(StringIO(p.stdout)))
        check(rows==expected,(path,sql,rows[:4],expected[:4]))


def main(tmp):
    values = {
        "id": list(range(84)),
        "small": pa.array([-(2**31),None,2**31-1]*28,pa.int32()),
        "city": ["東京", None, "", 'A "quoted" value', "foo,bar", "London","é"]*12,
        "price": pa.array([Decimal("1.50"),Decimal("-4.01"),None]*28,pa.decimal128(12,2)),
        "stamp": [datetime(1969,12,31,23,59,59,999999,tzinfo=timezone.utc),None,
                  datetime(2026,12,27,0,5,2,3,tzinfo=timezone.utc)]*28,
        "day": [date(2000,2,29),None,date(1900,3,1)]*28,
        "active": [True,None,False,True]*21,
        "distance": [1.25,None,2.5,-0.75]*21,
    }
    batch = pa.record_batch(values).slice(3,76)
    for piece in (batch,batch.slice(0,0)):
        arrow(piece,False)
        arrow(piece,True)
    single = pa.record_batch({"single": pa.array([0.125, -1.25, None, 16777216], pa.float32())})
    arrow(single,False)
    arrow(single,True)
    # A signed 128-bit integral column crosses Arrow's decimal128(38,0) boundary.
    wide = pa.record_batch({"wide": pa.array([Decimal(10**38-1),None,Decimal(-(2**90)),Decimal(0)],
                                              pa.decimal128(38,0))})
    arrow(wide,False)
    arrow(wide,True)
    table=pa.Table.from_batches([batch])
    ref=[[render(row[k]) for k in table.column_names] for row in table.to_pylist()]
    path=tmp/"all.parquet"
    for version,dictionary,codec,integer in product(["1.0","2.0"], [False,True], ["NONE","snappy"],[True,False]):
        pq.write_table(table,path,compression=codec,use_dictionary=dictionary,data_page_version=version,
                       store_decimal_as_integer=integer,row_group_size=19,write_page_checksum=True)
        query(path,"SELECT * FROM items",ref)
    duck=duckdb.connect()
    duck.register("items",table)
    duck.execute("SET timezone='UTC'")
    for sql in [
        "SELECT DISTINCT city FROM items ORDER BY city NULLS FIRST",
        "SELECT id,ROW_NUMBER() OVER (PARTITION BY city ORDER BY id DESC),"
        "RANK() OVER (ORDER BY price NULLS FIRST),DENSE_RANK() OVER (ORDER BY price DESC) "
        "FROM items ORDER BY id",
        "SELECT id,LAG(city,2) OVER(ORDER BY id),LEAD(day) OVER(ORDER BY id),"
        "COUNT(price) OVER(PARTITION BY active),MAX(stamp) OVER() FROM items ORDER BY id",
        "SELECT id,SUM(price) OVER(ORDER BY price),SUM(price) OVER (ORDER BY id ROWS BETWEEN "
        "2 PRECEDING AND 1 FOLLOWING), MIN(city) OVER (ORDER BY id ROWS 3 PRECEDING) FROM items ORDER BY id",
        "SELECT id%7 AS key_col,COUNT(DISTINCT city), SUM(DISTINCT price),COUNT(DISTINCT day) "
        "FROM items GROUP BY key_col ORDER BY 1",
        "SELECT city,COUNT(*) AS n,RANK() OVER (ORDER BY COUNT(*) DESC) AS pos "
        "FROM items GROUP BY city HAVING COUNT(*)>3 QUALIFY pos<=4 ORDER BY city",
        "SELECT id FROM items i WHERE EXISTS (SELECT 1 FROM items j WHERE i.id=j.id AND j.active) ORDER BY id",
        "SELECT id,(SELECT MIN(b.city) FROM items b WHERE b.active=a.active) FROM items a ORDER BY id LIMIT 9",
        "SELECT id,city NOT IN (SELECT city FROM items WHERE id<9) FROM items ORDER BY id",
        "SELECT * FROM (SELECT city,COUNT(*) AS n FROM items GROUP BY city) d WHERE n>2 ORDER BY n,city",
        "SELECT id FROM items WHERE id>(SELECT AVG(id) FROM items) ORDER BY id LIMIT (SELECT 3) OFFSET 1",
        "SELECT city, COUNT(*), SUM(price), MIN(stamp), MAX(day) FROM items GROUP BY city ORDER BY city",
        "WITH x AS (SELECT city,price FROM items WHERE active) SELECT city, SUM(price*2) AS total FROM x "
        "GROUP BY city HAVING COUNT(*)>=2 ORDER BY total DESC, city",
        "SELECT price, day FROM items WHERE active UNION ALL SELECT price, day FROM items WHERE id<8 "
        "ORDER BY price, day DESC",
        "SELECT a.id, b.city FROM items a JOIN items b ON a.id=b.id WHERE a.id<40 ORDER BY b.id DESC",
        "SELECT id, city FROM items WHERE active IS NULL ORDER BY day DESC, price, id LIMIT 12",
        "SELECT id, COALESCE(price,1.25) FROM items WHERE id>60 ORDER BY id",
    ]:
        expected=[[render(v) for v in row] for row in duck.execute(sql).fetchall()]
        query(path,sql,expected)
    duck.close()
    print(f"Passed {checks} Arrow C, typed Parquet and SQL checks with PyArrow {pa.__version__} and DuckDB {duckdb.__version__}.")


if __name__=="__main__":
    with tempfile.TemporaryDirectory() as folder:
        main(Path(folder))
