import { open, rows, toArrow, AukError } from './index.mjs';

let count = 0, remote;
function check(test, message) {
    if (!test) throw new Error(message);
    count++;
}
async function rejects(fn, code) {
    try { await fn(); }
    catch (e) {
        check(!code || (e instanceof AukError && e.code === code), 'Unexpected error ' + e + ' (' + e.code + ')');
        return e;
    }
    throw new Error('Expected failure');
}
const scalar = async (db, sql) => (await db.query(sql)).rows[0][0];

export async function run() {
    await rejects(() => open({ threads: 2 }));
    const db = await open();
    const snapshot = await (await fetch('/v69.duckdb')).blob();
    const tables = await db.attachDuckDB('sales', snapshot);
    check(tables.includes('sales.events') && tables.includes('sales.stores'), 'DuckDB catalog');
    check(await scalar(db, 'select sum(amount) from sales.events where event_id>=3 and event_id<7') === 117n,
        'DuckDB file range');
    await rejects(() => db.save('sales.events'));
    await rejects(() => db.attachDuckDB('sales', snapshot));
    const broken = new Uint8Array(await snapshot.arrayBuffer());
    broken[100] ^= 1;
    await rejects(() => db.attachDuckDB('invalid', broken), 12);
    const input = await (await fetch('/events.csv')).text();
    const sql = await (await fetch('/range.sql')).text();
    const raw = new TextEncoder().encode(input);
    await db.registerCSV('events', raw, ['bigint', 'bigint']);
    raw.fill(0);
    await rejects(() => db.registerCSV('events', input, 'bigint,bigint'), 5);
    await rejects(() => db.registerCSV('wrong', input, 'bigint'));
    const stmt = await db.prepare(sql, ['bigint', 'bigint']);
    for (const prune of [true, false]) {
        const r = await stmt.query([3, 7n], { prune });
        check(r.rows[0][0] === 117n && r.stats.scanned === 8, 'Prepared range');
        check((await stmt.query([5, 6])).rows[0][0] === null, 'NULL sum');
        check((await stmt.query([null, 7])).rows[0][0] === null, 'NULL argument');
    }
    await rejects(() => stmt.query([3]), 6);
    await rejects(() => stmt.query([Number.MAX_SAFE_INTEGER + 1, 1]));
    await rejects(() => stmt.query([1, 2], { batchRows: 0 }));
    check((await stmt.query([1, 3])).rows[0][0] === 62n, 'Reuse after failure');
    await stmt.close();
    await rejects(() => stmt.query([1, 2]));
    await rejects(() => db.query('SELECT 1\0garbage'));
    await rejects(() => db.query('select x from events'), 5);
    await rejects(() => db.query('select 9223372036854775807 + 1'), 3);
    check(await scalar(db, 'select -9223372036854775808') === -(1n << 63n), 'INT64_MIN');
    const empty = await db.query('select event_id as id from events where event_id < 0');
    check(!empty.rows.length && empty.fields[0].name === 'id', 'Empty result schema');
    await db.registerCSV('bad', 'i\nnot_an_int\n', 'bigint');
    const bad = await rejects(() => db.query('select * from bad'), 7);
    check(bad.row === 2 && bad.field === 1, 'CSV row and field');
    const csv = 'id,city,paid,price,day,stamp,ratio\n9223372036854775807,"猫,巴",true,-1.50,1970-01-02,1970-01-01 00:00:01,1.25\n2,"",false,0.01,1970-01-01,1970-01-01 00:00:00,-2\n3,,,,,,\n';
    await db.registerCSV('special', new Blob([csv]), 'bigint,text,boolean,decimal(8,2),date,timestamp,double');
    const r = await db.query('select * from special');
    const a = r.rows[0], b = r.rows[1];
    check(a[0] === (1n << 63n) - 1n && a[1] === '猫,巴' && a[2] && a[3] === '-1.50' &&
        a[4] === 1 && a[5] === 1000000n && a[6] === 1.25, 'Typed result ' + a);
    check(b[1] === '' && !b[2] && b[3] === '0.01' && r.rows[2].slice(1).every(v => v === null), 'Validity');
    const text = await db.prepare('select id from special where city=?', ['text']);
    check((await text.query(['猫,巴'])).rows[0][0] === a[0], 'UTF-8 binding');
    await text.close();
    await db.cache('special');
    const cached = await db.query('select * from special');
    check(cached.stats.cachedBytes > 0 && cached.rows.every((row, i) => row.every((x,j) => x === r.rows[i][j])),
        'Cached columns preserve all values');
    for await (const batch of db.stream('select * from special')) {
        const record = toArrow(batch, Arrow);
        const table = Arrow.tableFromIPC(Arrow.tableToIPC(new Arrow.Table(record)));
        check(table.numRows === 3 && table.getChild('city').get(0) === a[1] &&
            table.getChild('id').get(0) === a[0] && table.getChild('paid').get(1) === false &&
            table.getChild('city').get(2) === null && table.getChild('stamp').get(0) === 1000 &&
            table.getChild('price').get(0).toString() === '-150', 'Arrow IPC round trip');
    }
    const snappy = await (await fetch('/snappy.parquet')).arrayBuffer();
    await db.registerParquet('pairs', snappy);
    check(await scalar(db, 'select sum(amount) from pairs') === -3n, 'Snappy Parquet');
    check(await scalar(db, 'select count(*) from pairs p join events e on p.event_id=e.event_id') === 3n, 'Join');
    await rejects(() => db.registerURL('badurl', '/snappy.parquet'));
    await db.registerURL('remote', '/data.parquet');
    let expected = 0n;
    for (let i = 0; i < 20000; i++) expected += BigInt(i % 7);
    check(await scalar(db, 'select sum(amount) from remote') === expected, 'HTTP range read');
    await db.save('events');
    await db.save('pairs');
    await rejects(() => db.save('remote'));
    remote = db;
    const other = await open({ scratch: 'opfs' });
    await other.registerCSV('events', input, 'bigint,bigint');
    const sort = 'select event_id,amount from events order by event_id desc';
    for (const connection of [db, other]) {
        await rejects(() => connection.query(sort, { maxBytes: 256 }), 8);
        const sorted = await connection.query(sort, { maxBytes: 256, spill: true, batchRows: 3 });
        check(sorted.stats.runs > 0 && sorted.stats.written > 0 && sorted.rows[3][1] === null &&
            sorted.rows.every(([v], i) => v === BigInt(8 - i)), 'Spill correctness');
    }
    let large = 'n\n';
    for (let i = 0; i < 100000; i++) large += i + '\n';
    await other.registerCSV('many', large, 'bigint');
    await other.cache('many');
    let total = 0n, n = 0, batches = 0, first;
    for await (const batch of other.stream('select n from many')) {
        first ??= batch;
        for (const [v] of rows(batch)) { total += v; n++; }
        batches++;
    }
    check(total === 4999950000n && n === 100000 && batches === 49, '100k rows in 49 batches');
    check(first.columns[0].data[1000] === 1000n, 'Batch retained after release');
    for (let i = 0; i < 10; i++) {
        for await (const batch of other.stream(sort, { batchRows: 1, maxBytes: 256, spill: true })) {
            check(batch.length === 1, 'Early iterator return');
            break;
        }
    }
    const pair = await Promise.all([scalar(db, 'select count(*) from events'), scalar(other, 'select sum(n) from many')]);
    check(pair[0] === 8n && pair[1] === 4999950000n, 'Independent parallel workers');
    await other.close();
    await rejects(() => other.query('select 1'));
    return count + ' browser checks passed';
}

export async function changed() {
    const error = await rejects(() => remote.query('select sum(amount) from remote'));
    check(error.message.includes('source changed'), 'Expected changed ETag failure, got ' + error.message);
    check(await scalar(remote, 'select 42') === 42n, 'Recovery after HTTP error');
    await remote.close();
    return 'Changed remote source rejected';
}

export async function reopen() {
    const db = await open({ cacheBytes: 16 });
    await db.restore('events');
    await db.restore('pairs');
    await rejects(() => db.cache('events'), 8);
    check(await scalar(db, 'select count(*) from events') === 8n, 'Persistent CSV');
    check(await scalar(db, 'select sum(amount) from pairs') === -3n, 'Persistent Parquet');
    await db.removeSaved('events');
    await db.removeSaved('pairs');
    await rejects(() => db.restore('pairs'));
    await db.close();
    return 'OPFS reload and removal passed';
}

export async function parallel() {
    const db = await open({ threads: 4 });
    const snapshot = await (await fetch('/v64.duckdb')).arrayBuffer();
    await db.attachDuckDB('data', snapshot);
    await db.cache('data.events');
    check(await scalar(db, "select sum(amount) from data.events where city='東京'") === 124n,
        'Cached DuckDB input in threaded module');
    let data = 'n,city\n';
    const expected = [0n, 0n];
    for (let i = 0; i < 150000; i++) {
        data += i + ',' + (i % 2 ? 'York' : 'Lima') + '\n';
        expected[i % 2] += BigInt(i);
    }
    await db.registerCSV('places', data, 'bigint,text');
    const sql = 'select city,sum(n) as total from places group by city order by city';
    const stmt = await db.prepare(sql);
    const before = await stmt.query();
    await db.cache('places');
    const single = await stmt.query([], { prune: false });
    const result = await stmt.query();
    for (const { rows } of [before, single, result]) {
        check(rows.length === 2 && rows[0][0] === 'Lima' && rows[0][1] === expected[0] &&
            rows[1][0] === 'York' && rows[1][1] === expected[1], 'Grouped sums');
    }
    check(single.stats.partitions === 1 && result.stats.partitions === 4, 'Partition count ' + JSON.stringify(result.stats));
    const pruned = await db.query('select count(*) from places where n >= 4 and n < 8');
    check(pruned.rows[0][0] === 4n && pruned.stats.skipped > 0, 'Cached pruning');
    await stmt.close();
    await db.close();
    return 'Four partition scan matched file and unpruned scans';
}
