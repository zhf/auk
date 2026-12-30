"""Time Python and Node.js row conversion separately from Teal execution."""

import csv
import json
import statistics
import subprocess
import sys
import time

SQL = (
    "SELECT i, i%19 AS category, CASE WHEN i%7=0 THEN NULL ELSE 'sample' END AS label "
    "FROM range(65536) r(i)"
)


def python():
    import tealdb

    with tealdb.connect() as c, c.prepare(SQL) as s:
        for trial in range(11):
            start = time.perf_counter_ns()
            cur = s.execute()
            materialized = time.perf_counter_ns()
            rows = cur.fetchall()
            done = time.perf_counter_ns()
            assert all(row == (i, i % 19, "sample" if i % 7 else None) for i, row in enumerate(rows))
            assert len(rows) == 65536
            cur.close()
            del rows
            if trial:
                yield (materialized - start, done - materialized)


NODE = """
const {connect} = require('tealdb');
(async () => {
  const c = await connect();
  const s = await c.prepare(process.argv[1]);
  const runs = [];
  for (let trial = 0; trial <= 10; ++trial) {
    const start = process.hrtime.bigint();
    const result = await s.execute();
    const ready = process.hrtime.bigint();
    const rows = result.getRows();
    const end = process.hrtime.bigint();
    if (rows.length !== 65536 || !rows.every(([id,k,v],i) =>
        id === BigInt(i) && k === BigInt(i%19) && v === (i%7 ? 'sample' : null)))
      throw new Error("unexpected result");
    await result.close();
    if (trial) runs.push([Number(ready-start),Number(end-ready)]);
  }
  await s.close(); await c.close();
  console.log(JSON.stringify(runs));
})().catch(e => { console.error(e); process.exitCode = 1; });
"""


if __name__ == "__main__":
    out = csv.writer(sys.stdout)
    out.writerow(["client", "trial", "execute_ns", "convert_ns"])
    for client, runs in (
        ("python", list(python())),
        ("node", json.loads(subprocess.check_output(["node", "-e", NODE, SQL], text=True))),
    ):
        for i, (execution, convert) in enumerate(runs, 1):
            out.writerow([client, i, execution, convert])
        print(client, *(statistics.median(x) / 1e6 for x in zip(*runs)), file=sys.stderr)
