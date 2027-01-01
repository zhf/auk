// Time the public asynchronous browser API. Each trial owns a new worker.
import { open } from './index.mjs';

const n = 262144;
const groups = 16;
const trials = 6, repeats = 5;
const expected = Array(groups).fill(0n);
const lines = ['id,k'];
for (let i = 0; i < n; i++) {
    const k = i % groups;
    lines.push(i + ',' + k);
    expected[k] += BigInt(i);
}
const input = new TextEncoder().encode(lines.join('\n') + '\n');
const sql = 'select k, sum(id) as total from events group by k order by k';

function verify(result) {
    if (result.rows.length !== groups ||
        result.rows.some(([k, total], i) => k !== BigInt(i) || total !== expected[i]))
        throw new Error('Invalid grouped result');
}

async function trial(threads) {
    let start = performance.now();
    const db = await open({ threads });
    const openMs = performance.now() - start;
    try {
        start = performance.now();
        await db.registerCSV('events', input, 'bigint,bigint');
        const registerMs = performance.now() - start;
        start = performance.now();
        const stmt = await db.prepare(sql);
        const prepareMs = performance.now() - start;
        start = performance.now();
        const first = await stmt.query();
        const fileMs = performance.now() - start;
        verify(first);
        start = performance.now();
        await db.cache('events');
        const cacheMs = performance.now() - start;
        const warmup = await stmt.query();
        verify(warmup);
        if (warmup.stats.partitions !== threads) throw new Error('Unexpected partition count');
        let elapsed = 0;
        for (let j = 0; j < repeats; j++) {
            start = performance.now();
            const result = await stmt.query();
            elapsed += performance.now() - start;
            verify(result);
        }
        await stmt.close();
        return { openMs, registerMs, prepareMs, fileMs, cacheMs, cachedMs: elapsed / repeats,
            cachedBytes: warmup.stats.cachedBytes };
    } finally { await db.close(); }
}

export async function run() {
    const results = { 1: [], 4: [] };
    for (let i = 0; i < trials; i++) {
        for (const threads of i % 2 ? [4, 1] : [1, 4])
            results[threads].push(await trial(threads));
    }
    const medians = {};
    for (const [threads, rows] of Object.entries(results)) {
        medians[threads] = {};
        for (const key of Object.keys(rows[0])) {
            const values = rows.map(row => row[key]).sort((a, b) => a - b);
            medians[threads][key] = Number(((values[trials / 2 - 1] + values[trials / 2]) / 2).toFixed(3));
        }
    }
    return { n, groups, trials, repeats, bytes: input.length, medians, results };
}
