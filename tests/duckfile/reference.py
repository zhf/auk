"""Live, development-only DuckDB writer and independent result oracle."""
import csv
import hashlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile

import duckdb

exe = Path(sys.argv[1]).resolve(strict=True)
assert duckdb.__version__ == '2.0.1'


def run(path, sql, *args, bad=False):
    result = subprocess.run([exe, 'query', '--duckdb', path, '--sql', sql, *args],
                            capture_output=True, text=True, timeout=60)
    if bad:
        assert result.returncode == 1 and not result.stdout, result
    else:
        assert result.returncode == 0, (sql, result.stderr)
    return result


def digest(p):
    return hashlib.sha256(p.read_bytes()).digest()


def verify(folder, version):
    file = folder / ('sample-' + version + '.duckdb')
    with duckdb.connect(str(file), config={'storage_compatibility_version': version, 'threads': 1}) as db:
        db.execute('CREATE SCHEMA sales')
        db.execute('CREATE TABLE sales.region(id INTEGER PRIMARY KEY, city VARCHAR NOT NULL)')
        db.execute("INSERT INTO sales.region VALUES (0,'Berlin'),(1,'Paris'),(2,'東京')")
        db.execute("""CREATE TABLE events AS SELECT i AS id,
            CASE WHEN i%7=0 THEN NULL ELSE 3*i-5799 END AS amount,
            (i%3)::INTEGER AS region, i%5=1 AS active,
            ('a-long-repeated-string-' || (i%4000)::VARCHAR || '-suffix') AS description,
            CASE WHEN i%2000=1999 THEN NULL ELSE i END AS rare,
            (i*1.25)::DECIMAL(14,2) AS price, (i/10)::DOUBLE AS x, (i/10)::FLOAT AS y,
            sin(i) AS z, DATE '2026-01-01'+(i%28)::INTEGER AS day
            FROM range(250000) t(i)""")
        db.execute("CREATE TABLE other AS SELECT i AS k, CASE WHEN i%100=0 THEN NULL ELSE 1 END AS v, "
                   "'key-'||i::VARCHAR AS name FROM range(8193) t(i)")
        db.execute("CREATE TABLE empty(i BIGINT)")
        db.execute('CHECKPOINT')
        assert 'writer' in run(file, 'SELECT COUNT(*) FROM events', bad=True).stderr
    before = digest(file)
    with duckdb.connect(str(file), read_only=True) as db:
        for sql in (
            'SELECT COUNT(*) FROM empty',
            'SELECT id,amount,region,active,description,rare,price,day FROM events WHERE id>=122875 AND id<122886 ORDER BY id',
            'SELECT region,SUM(amount),COUNT(rare),SUM(price) FROM events GROUP BY region ORDER BY region',
            'SELECT city,COUNT(*),SUM(amount) FROM events e JOIN sales.region r ON e.region=r.id '
            'WHERE active GROUP BY city ORDER BY city',
            'SELECT COUNT(v),SUM(v),MIN(name),MAX(name) FROM other',
            'SELECT COUNT(*) FROM other a WHERE EXISTS (SELECT * FROM other b WHERE b.k=a.k AND b.v>0)',
            'SELECT COUNT(*) FROM events WHERE id>=245700 AND id<245850',
        ):
            expected = [['NULL' if v is None else str(v).lower() if type(v) is bool else str(v)
                         for v in row] for row in db.execute(sql).fetchall()]
            for mode in ([], ['--no-prune'], ['--workers', '3']):
                result = run(file, sql, '--stats', *mode)
                got = list(csv.reader(io.StringIO(result.stdout)))
                assert got == expected, (version, sql, mode, expected[:10], got[:10])
                if '245700' in sql:
                    assert ('skipped=0 ' in result.stderr) == ('--no-prune' in mode), result.stderr
        sql = 'SELECT id,x,y,z FROM events WHERE id%997=23 ORDER BY id'
        expected = db.execute(sql).fetchall()
        got = list(csv.reader(io.StringIO(run(file, sql).stdout)))
        assert len(got) == len(expected)
        for row, (i, x, y, z) in zip(got, expected):
            assert int(row[0]) == i and float(row[1]) == x and float(row[3]) == z, (row, i, x, y, z)
            assert abs(float(row[2])-y) < 0.001, (row, y)
    assert digest(file) == before
    print(version, 'checkpoint, projection, pruning, parallel groups, joins and scalar types matched')


with tempfile.TemporaryDirectory() as d:
    folder = Path(d)
    for v in ('v1.0.0', 'v2.0.0'):
        verify(folder, v)
    nested = folder / 'nested.duckdb'
    with duckdb.connect(str(nested)) as db:
        db.execute('CREATE TABLE t AS SELECT [1,2] AS x')
        db.execute('CHECKPOINT')
    before = digest(nested)
    run(nested, 'SELECT * FROM t', bad=True)
    assert before == digest(nested)
    for version in ('v1.0.0', 'v2.0.0'):
        file = folder / ('deletes-' + version + '.duckdb')
        with duckdb.connect(str(file), config={'storage_compatibility_version': version}) as db:
            db.execute('CREATE TABLE t AS SELECT i FROM range(250000) s(i)')
            db.execute('CHECKPOINT')
            db.execute('DELETE FROM t WHERE i=1 OR (i>=2048 AND i<4096) OR '
                       '(i>=4096 AND i<6144 AND i%2=1) OR (i>8192 AND i<10240) OR i=249999')
            db.execute('CHECKPOINT')
            expected = db.execute('SELECT COUNT(*),SUM(i) FROM t').fetchone()
        before = digest(file)
        for opt in ([], ['--no-prune'], ['--workers', '4']):
            result = run(file, 'SELECT COUNT(*),SUM(i) FROM t', *opt)
            assert result.stdout.strip() == f'{expected[0]},{expected[1]}', (expected, result)
        assert before == digest(file)
    # Adapted from DuckDB test/sql/storage/rowid_gaps/leading_gap_lookup.test.
    # Keep enough surviving groups for Auk's parallel scan partitioner.
    file = folder / 'gaps.duckdb'
    with duckdb.connect(str(file), config={'storage_compatibility_version': 'v2.0.0'}) as db:
        db.execute('CREATE TABLE gaps AS SELECT i FROM range(737280) t(i)')
        db.execute('DELETE FROM gaps WHERE rowid<122880 OR (rowid>=368640 AND rowid<491520)')
        db.execute('CHECKPOINT')
        assert db.execute('SELECT min(rowid), max(rowid) FROM gaps').fetchone() == (122880, 737279)
        sql = 'SELECT COUNT(*), MIN(i), MAX(i), SUM(i) FROM gaps'
        expected = db.execute(sql).fetchone()
    before = digest(file)
    for opt in ([], ['--no-prune'], ['--workers', '4']):
        result = run(file, sql, *opt)
        assert result.stdout.strip() == ','.join(map(str, expected)), (expected, result)
    assert before == digest(file)
print('Unsupported nested data rejected and checkpointed deletes matched')
