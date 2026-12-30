# Auk for Node.js

[aukdb.com](https://aukdb.com)

Install the local npm tarball with Node 18 or later, Node headers and a C17 compiler. The install script builds the bundled engine offline. Set AUK_NODE_INCLUDE if the headers are outside the Node installation.

```js
const {connect} = require('aukdb');
async function main() {
  const db = await connect();
  try {
    await db.run('CREATE TABLE samples(k INTEGER, v BIGINT)');
    await db.transaction(async tx => {
      await tx.run('INSERT INTO samples VALUES (?, ?)', [1, 3n]);
      await tx.run('UPDATE samples SET v=v+1 WHERE k=$key', {key: 1});
    });
    const result = await db.run('SELECT SUM(v) FROM samples');
    console.log(result.getRows());
    await result.close();
  } finally {
    await db.close();
  }
}
main().catch(console.error);
```

Use `Database.create()` and repeated `connect()` calls for shared tables. Native work runs on the worker pool and is serialized per connection. Always await work inside the transaction callback. The callback commits on success and rolls back on rejection. Manual begin, commit and rollback are also available. A path ending in `.aukdb` opens a Auk catalog directory. Keep backups during the preview. DuckDB database files are unsupported.

Use arrays or objects for positional or named parameters. BIGINT and HUGEINT results are bigint. Pass unsafe integers as bigint. Decimal, date, time and timestamp results are strings to preserve precision. Use `decimal`, `date`, `timestamp` and `timestampTZ` for exact inputs. A JavaScript Date binds as a UTC instant. Embedded NULs in bindings are rejected. Row arrays retain duplicate column names through separate metadata. Results are materialized in the engine. Iterate `result.batches(size)` asynchronously to bound JavaScript conversion work. SQL errors have a numeric code.
