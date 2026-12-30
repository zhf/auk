"""Observe dialect differences and check one aggregate spelling per source profile."""
import json
import sqlite3
import sys
import duckdb
import sqlglot

probes = [
    ("int_divide", "SELECT 1 / 2"),
    ("negative_divide", "SELECT -7 / 3"),
    ("zero_divide", "SELECT 1 / 0"),
    ("comparison", "SELECT 1 = '1'"),
    ("integer_cast", "SELECT CAST(1.9 AS INTEGER)"),
    ("invalid_cast", "SELECT CAST('oops' AS INTEGER)"),
    ("predicate_type", "SELECT 1 IS TRUE"),
    ("remainder", "SELECT 2.5 % 2"),
    ("null_order", "SELECT x FROM (SELECT 1 AS x UNION ALL SELECT NULL) z ORDER BY x"),
    ("empty_aggregate", "SELECT COUNT(*), SUM(x) FROM (SELECT 1 AS x WHERE 1=0) e"),
    ("null_in", "SELECT 1 NOT IN (2,NULL)"),
    ("concat_null", "SELECT NULL || 2"),
]

def cell(x):
    # Keep host types visible. Decimal precision/scale and SQL integer widths need separate tests.
    return [type(x).__name__, repr(x)]

def observe(db, query):
    try:
        return {'rows': [[cell(x) for x in row] for row in db.execute(query).fetchall()]}
    except (duckdb.Error, sqlite3.Error) as exc:
        return {'error': type(exc).__name__}

def translate(sql, dialect, schema):
    statements = sqlglot.transpile(sql, read=dialect, write='duckdb',
                                  schema=schema, unsupported_level=sqlglot.ErrorLevel.RAISE)
    if len(statements) != 1:
        raise ValueError('expected one query from the fixture')
    return statements[0]

d = duckdb.connect(config={'threads':1})
s = sqlite3.connect(':memory:')
results = {'versions': {'duckdb':duckdb.__version__, 'sqlite':sqlite3.sqlite_version,
                        'sqlglot':sqlglot.__version__}, 'edge_cases': [], 'syntax_examples': []}
for name,sql in probes:
    row = {'name':name, 'source':sql, 'sqlite':observe(s,sql),'duckdb_raw':observe(d,sql)}
    try:
        row['generated'] = translate(sql, 'sqlite', {})
        row['duckdb_translated'] = observe(d,row['generated'])
    except sqlglot.errors.SqlglotError as exc:
        row['duckdb_translated'] = {'translation_error': type(exc).__name__}
    row['match'] = row['sqlite'] == row['duckdb_translated']
    results['edge_cases'].append(row)

# One question in several spellings. Run only the DuckDB target for this section.
schema = {'orders':{'customer_id':'INTEGER','amount':'INTEGER','paid':'INTEGER'}}
d.execute('CREATE TABLE orders(customer_id INTEGER, amount INTEGER, paid INTEGER)')
d.execute('INSERT INTO orders VALUES (1,100,1),(2,30,1),(2,70,1),(3,900,0),(4,120,1),(5,99,1)')
expected=[(4,120),(1,100)]
base = 'SELECT customer_id, SUM(amount) AS total FROM orders WHERE paid = 1 GROUP BY customer_id ORDER BY total DESC, customer_id'
limit = base + ' LIMIT 2'
fetch = base + ' FETCH FIRST 2 ROWS ONLY'
ticks = limit.replace('orders','`orders`')
sources = {
    'duckdb':limit.replace('GROUP BY customer_id','GROUP BY ALL'),
    'postgres':fetch,
    'sqlite':base+' LIMIT 0, 2',
    'mysql':ticks.replace('LIMIT 2','LIMIT 0, 2'),
    'tsql':base.replace('SELECT ','SELECT TOP (2) ').replace('orders','[orders]'),
    'oracle':fetch,
    'clickhouse':limit.replace('SUM(amount)','sumIf(amount, paid = 1)').replace(' WHERE paid = 1',''),
    'bigquery':ticks.replace('SUM(amount)','SUM(IF(paid = 1, amount, 0))').replace(' WHERE paid = 1',''),
    'snowflake':base.replace('SELECT ','SELECT TOP 2 '),
    'redshift':limit.replace('GROUP BY customer_id','GROUP BY 1'),
    'trino':limit.replace('SUM(amount)','SUM(amount) FILTER (WHERE paid = 1)').replace(' WHERE paid = 1',''),
    'presto':limit, 'spark':ticks, 'databricks':ticks, 'hive':ticks,
    'doris':ticks, 'starrocks':ticks, 'athena':limit,
}
for name,sql in sources.items():
    row = {'read': name, 'source': sql}
    try:
        row['generated'] = translate(sql, name, schema)
        rows = d.execute(row['generated']).fetchall()
        row['rows'] = rows
        row['target_fixture_ok'] = rows == expected
    except (sqlglot.errors.SqlglotError,duckdb.Error,ValueError) as exc:
        row['error'] = str(exc)
        row['target_fixture_ok'] = False
    results['syntax_examples'].append(row)

for name,key in [('edge_cases','match'),('syntax_examples','target_fixture_ok')]:
    cases = results[name]
    print(name, sum(r[key] for r in cases), '/', len(cases), file=sys.stderr)
print(json.dumps(results, indent=2, ensure_ascii=False))
s.close()
d.close()
