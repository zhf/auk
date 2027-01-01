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

Use `Database.create()` and repeated `connect()` calls for shared tables. Native work runs on the worker pool and is serialized per connection. Always await work inside the transaction callback. The callback commits on success and rolls back on rejection. Manual begin, commit and rollback are also available. A path ending in `.aukdb` opens an Auk catalog directory. Keep backups during the preview. Open an existing checkpointed DuckDB database with `await connect('analytics.duckdb', {access_mode: 'read_only'})`. Auk reads supported flat tables directly from unencrypted storage formats 64 and 69. Close the writer first. Auk refuses files with pending write-ahead logs and never writes to DuckDB files.

Use arrays or objects for positional or named parameters. BIGINT and HUGEINT results are bigint. Pass unsafe integers as bigint. Decimal, date, time and timestamp results are strings to preserve precision. Use `decimal`, `date`, `timestamp` and `timestampTZ` for exact inputs. A JavaScript Date binds as a UTC instant. Embedded NULs in bindings are rejected. Row arrays retain duplicate column names through separate metadata. Results are materialized in the engine. Iterate `result.batches(size)` asynchronously to bound JavaScript conversion work. SQL errors have a numeric code.

## Agent tools and Arrow

Use existing directories for the host grants. Each asynchronous call returns a bounded object with either data or structured errors.

```js
const {Agent} = require('aukdb');
async function totals() {
  const db = new Agent('data', {session: 'private', exportRoot: 'exports', previewRows: 5});
  const result = await db.sql('SELECT store, SUM(price) AS total FROM sales GROUP BY store',
                              {keepAs: 'totals'});
  if (result.errors) return result;
  await db.export('totals', 'totals.parquet');
  for await (const batch of db.batches('totals', {batchRows: 1024})) {
    console.log(batch.length, batch.columns.map(c => [c.name, c.format]));
  }
  return result;
}
```

Each column carries an Arrow C format string and owned binary buffers. The first buffer is a validity bitmap. The next holds values, or 32-bit offsets for UTF-8 strings followed by a third buffer for text. The binding copies the column buffers so that batches remain valid after closing the reader. It uses no row-by-row JSON conversion. Breaking out of the loop closes the stream.

Use `db.table('sales', {types: {price: 'decimal(12,2)'}, nullToken: 'N/A'})` to declare a CSV, `db.inspect()` for profiles and `db.forget('totals')` to remove a session result. SQL errors remain data. Opening an invalid stream rejects with an error.

## Check and reproduce a result

With the same agent and its retained table, run these calls before forgetting the result. Check each response for errors before continuing. Verification uses a private scratch directory and the original inputs. Receipts contain SQL literals, so review them before sharing.

```js
await db.assert('SELECT COUNT(*) > 0 FROM totals');
await db.receipt('totals', 'sales.receipt');
console.log(await db.verify('sales.receipt'));
```
