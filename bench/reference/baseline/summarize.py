"""Validate a full three-trial default run and print median per-trial metrics."""
from collections import defaultdict
import csv
from pathlib import Path
from statistics import median
import sys

source = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1] / 'results' / 'duckdb.csv'
with source.open() as f:
    rows = list(csv.DictReader(f))
groups = defaultdict(list)
for row in rows:
    key = (row['layout'], row['mode'], int(row['readers']))
    if row['duckdb'] != 'v2.0.1' or int(row['checks']) != 200*key[2] or row['width']!='4096':
        raise ValueError('unexpected configuration')
    if int(row['rows']) != (16384 if key[0]=='small' else 1048576):
        raise ValueError('unexpected row count')
    if not 0 < float(row['p50_us']) <= float(row['p95_us']) <= float(row['p99_us']) or float(row['qps'])<=0:
        raise ValueError('invalid measurement')
    groups[key].append(row)
expected = {(case, mode, n) for case in ('small','ordered','scattered')
            for mode,n in [('adhoc',1),('prepared',1),('prepared',4),('prepared',16)]}
if set(groups)!=expected or any(sorted(int(r['trial']) for r in v)!=[1,2,3] for v in groups.values()):
    raise ValueError('expected three full trials with default arguments')
print('layout,mode,readers,p50_us,p95_us,p99_us,qps')
for key,values in sorted(groups.items()):
    print(*key, *(median(float(r[f]) for r in values) for f in ['p50_us','p95_us','p99_us','qps']),sep=',')
print(sum(int(row['checks']) for row in rows),'timed results checked', file=sys.stderr)
