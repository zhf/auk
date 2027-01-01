# Auk for browsers

Auk runs its C17 SQL compiler and executor in a dedicated browser worker. The single-threaded build uses WebAssembly SIMD and has no JavaScript dependencies. The optional parallel build adds a pool of three worker threads. Both support the native Auk catalog SELECT dialect.

## Run a query

Serve the distributed files together over HTTPS or localhost. Use the JavaScript MIME type for `.mjs` and `application/wasm` for `.wasm`. In an application using a bundler, copy the package directory to your static assets and import its entry point directly. The worker resolves the other files relative to that module.

```js
import { open } from './index.mjs';

const db = await open();
try {
    const csv = 'event_id,amount\n1,50\n2,12\n3,100\n4,-7\n5,\n6,24\n7,120\n8,7\n';
    await db.registerCSV('events', csv, ['bigint', 'bigint']);
    const sum = await db.prepare(
        'SELECT CAST(SUM(amount) AS BIGINT) AS total FROM events WHERE event_id >= ? AND event_id < ?',
        ['bigint', 'bigint']
    );
    try {
        console.log((await sum.query([3n, 7n])).rows); // [[117n]]
        console.log((await sum.query([1n, 3n])).rows); // [[62n]]
    } finally {
        await sum.close();
    }
} finally {
    await db.close();
}
```

One database owns one worker and up to 16 named tables. Close statements and databases when finished. `db.terminate()` interrupts the whole worker and rejects outstanding calls. Reopen a fresh instance after termination. C errors carry a numeric `code`, a `category`, a message and, when available, a SQL byte offset or one-based CSV row and field. Browser errors have a message and may have a category.

## Inputs and exact values

- `registerCSV(name, input, types)` takes headered UTF-8 CSV and the ordered column types. Supply a type array or a string such as `'bigint,text,decimal(10,2)'`. CSV text, a File or Blob, ArrayBuffer and Uint8Array inputs work. Registration reads the header. Queries validate the data they scan.
- `registerParquet(name, input)` uses the built-in flat Parquet reader with plain and Snappy input. Supply bytes or a Blob. Files must fit the signed 32-bit seek range. The same size bound applies to CSV.
- `registerURL(name, url)` registers Parquet over HTTP(S). The worker uses synchronous range GETs with a one-range cache and checks the response length, Content-Range and a strong ETag. The server must return 206 and support If-Match. For cross-origin requests allow the origin and request headers and expose Content-Range and ETag. A server ignoring Range may transfer the entire file before rejection. The reader can still scan every column chunk.
- `query(sql, options)` returns column metadata, positional rows and execution statistics. Use `prepare(sql, types)` for parameters. Pass one value per placeholder to `statement.query(values, options)`. Use BigInt or decimal strings for exact integers and strings for decimal and temporal parameters. JavaScript integer numbers outside the safe range are rejected. SQL NULL maps to `null`.
- BIGINT and HUGEINT results use BigInt. DECIMAL uses a fixed-scale string. DATE uses signed days from 1970-01-01. Timestamps use BigInt microseconds since the Unix epoch, or nanoseconds for TIMESTAMP_NS. TIME uses BigInt microseconds since midnight. Inspect `fields` for SQL types and Arrow formats.

## Read a DuckDB snapshot

```js
const tables = await db.attachDuckDB('archive', file);
console.log(tables);
const result = await db.query('SELECT COUNT(*) FROM archive.sales');
```

Supply a local File, Blob, Uint8Array or ArrayBuffer from a closed, checkpointed database. The worker reads storage versions 64 and 69 and returns the registered table names. The browser cannot check for a companion WAL or lock the original database. A copied main file alone may be missing committed changes if it was taken while the writer was active. Use a clean snapshot. Attachments are read-only and cannot be saved with `db.save`. File scans execute in the calling worker. Use `await db.cache('archive.sales')` to enable parallel scans on eligible queries with the threaded build.

## Batches

```js
import { rows, toArrow } from './index.mjs';
import * as arrow from 'apache-arrow'; // optional, tested with version 17

for await (const batch of db.stream('SELECT * FROM events', { batchRows: 2048 })) {
    const record = toArrow(batch, arrow);
    console.log(record.numRows);
    for (const row of rows(batch)) console.log(row);
}
```

`stream()` requests one batch at a time. Each batch owns its transferred Arrow validity, offset and value buffers. It remains usable after the cursor closes. Breaking out of the loop releases the cursor. Batch size is 1–65,536 rows. Streaming bounds result transfer, while operators may materialize rows before the first batch.

## Budgets, spill and persistence

`maxBytes` limits operator workspace per query, default 64 MiB. It excludes input bytes, cached columns, the Wasm runtime and returned batches. `prune` defaults to true. Use `{ spill: true }` to allow eligible operators to spill. Default scratch files use JavaScript memory. With `open({ scratch: 'opfs' })`, each worker reserves eight exclusive sync handles for scratch files in the browser's Origin Private File System. A query that exhausts the slots or quota can fail. Handles are truncated on reuse and normal close. An interrupted worker can leave scratch bytes until reuse or site data removal.

`await db.save('events')` writes the original local input and schema to an origin-private file, replacing any previous save of that exact name. Use `await db.restore('events')` in a fresh worker to register the saved input. `removeSaved(name)` deletes the saved file. These operations use exact names. Close readers before replacing or removing their backing files. Each save is independent. SQL writes, multi-table transactions, writable database files and automatic crash recovery are outside this browser preview. Keep original inputs because the browser can evict site storage. URL registrations cannot be saved.

## Repeated queries and threads

`await db.cache('events')` scans and validates the complete input into Auk's resident columns. The default shared cache budget is 64 MiB per database. Set `cacheBytes` on open to change it. The input remains registered on a failed import. Cached tables support block pruning and eligible parallel scans.

Use `await open({ threads: 4 })` for parallel execution. Counts from 2 to 4 request the threaded module. The page must be cross-origin isolated, typically with the following headers.

```http
Cross-Origin-Opener-Policy: same-origin
Cross-Origin-Embedder-Policy: require-corp
```

Queries over files, small inputs and unsupported execution shapes run serially. Partitioned scans require at least 65,536 cached rows, pruning enabled and spill disabled. `stats.partitions` reports the largest requested partition count. It does not measure CPU utilization. Inspect `stats.scanned`, `skipped`, `runs`, `written`, `peakBytes` and `cachedBytes` to distinguish scan work, temporary writes and memory charges.
