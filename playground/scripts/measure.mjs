#!/usr/bin/env node
// Measure the production build in headless Chrome: startup, first result,
// warm latency, a 100,000-row result, repeated runs and the events dataset.
// Writes build/playground-perf.json next to the build output.
import { chromium } from '@playwright/test';
import { promises as fs } from 'node:fs';
import path from 'node:path';
import { start } from './serve.mjs';

const dist = path.resolve(process.env.AUK_PLAYGROUND_OUT ?? new URL('../../build/playground', import.meta.url).pathname);
const median = xs => { const s = [...xs].sort((a, b) => a - b); return s.length % 2 ? s[s.length >> 1] : (s[s.length / 2 - 1] + s[s.length / 2]) / 2; };
const r1 = x => Math.round(x * 10) / 10;

const plain = await start({ dir: dist, port: 0 });
const isolated = await start({ dir: dist, port: 0, isolate: true });
const browser = await chromium.launch(process.env.AUK_CHROME ? { executablePath: process.env.AUK_CHROME } : { channel: 'chrome' });
const out = { browser: browser.version(), date: new Date().toISOString(), cold: [], };

async function fresh(server, settings) {
    const ctx = await browser.newContext({ viewport: { width: 1440, height: 900 } });
    const page = await ctx.newPage();
    if (settings) await page.addInitScript(s => localStorage.setItem('auk.playground.v1.settings', JSON.stringify(s)), settings);
    let bytes = 0;
    page.on('response', async res => { try { bytes += (await res.body()).length; } catch { /* redirects */ } });
    await page.goto(`http://127.0.0.1:${server.address().port}/playground/`);
    await page.waitForFunction(() => window.__auk?.result()?.status === 'done', null, { timeout: 60000 });
    const m = await page.evaluate(() => {
        const nav = performance.getEntriesByType('navigation')[0];
        return { ...window.__auk.metrics.value, domContentLoaded: nav.domContentLoadedEventEnd,
            editor: performance.getEntriesByType('resource').find(e => /editor-.*\.js$/.test(e.name))?.responseEnd };
    });
    return { ctx, page, m, bytes };
}

async function runSql(page, sql) {
    await page.evaluate(s => window.__auk.setSql(s), sql);
    await page.getByRole('button', { name: 'Run', exact: true }).click();
    await page.waitForFunction(() => { const r = window.__auk.result(); return r && r.status !== 'running'; }, null, { timeout: 120000 });
    return page.evaluate(() => { const r = window.__auk.runs.value[window.__auk.activeTab.value]; return { status: r.status, timing: r.result?.timing, rows: r.result?.set.length, stats: r.result?.stats }; });
}

// Cold loads: a new browser context each time, so no HTTP cache or storage.
for (let i = 0; i < 5; i++) {
    const { ctx, m, bytes } = await fresh(plain);
    out.cold.push({ ready: r1(m.ready), firstResult: r1(m.firstResult), dataLoad: r1(m.dataLoad), domContentLoaded: r1(m.domContentLoaded), editorLoaded: r1(m.editor ?? NaN), bytes });
    await ctx.close();
}

const { ctx, page } = await fresh(plain, { previewLimit: 100000 });
const DEFAULT = await page.evaluate(() => window.__auk.tabs.value[0].sql);
const warm = [];
for (let i = 0; i < 25; i++) warm.push((await runSql(page, DEFAULT)).timing.total);
out.warmDefault = { medianMs: r1(median(warm.slice(5))), minMs: r1(Math.min(...warm.slice(5))), maxMs: r1(Math.max(...warm.slice(5))), runs: 20 };

// 100,000 rows: engine call (prepare, stream, decode setup) and time until the grid shows the last row.
const big = [];
for (let i = 0; i < 5; i++) {
    const t0 = Date.now();
    const r = await runSql(page, 'SELECT i, i * i AS square, i % 7 = 0 AS divisible_by_7 FROM generate_series(1, 100000) t(i)');
    await page.locator('.grid-scroll').evaluate(el => { el.scrollTop = el.scrollHeight; });
    await page.locator('.grid .rn', { hasText: /^100000$/ }).waitFor();
    big.push({ engine: r.timing.total, wall: Date.now() - t0, rows: r.rows });
}
out.rows100k = { engineMedianMs: r1(median(big.map(b => b.engine))), wallMedianMs: r1(median(big.map(b => b.wall))),
    note: 'wall includes Playwright click, polling and scroll-to-end' };

// Repeated execution: JS heap after forced GC.
const cdp = await ctx.newCDPSession(page);
const heap = async () => { await cdp.send('HeapProfiler.collectGarbage'); return page.evaluate(() => performance.memory.usedJSHeapSize); };
const heapSeries = [await heap()];
for (let round = 0; round < 4; round++) {
    for (let i = 0; i < 25; i++) await runSql(page, i % 2 ? DEFAULT : 'SELECT * FROM sales LIMIT 5000');
    heapSeries.push(await heap());
}
out.repeated = { runs: 100, jsHeapMiB: heapSeries.map(b => r1(b / 1048576)), counters: await page.evaluate(() => window.__auk.counters()) };
await ctx.close();

// Events dataset, single-threaded and four threads on an isolated page.
out.events = [];
for (const [server, threads] of [[plain, 1], [isolated, 4]]) {
    const { ctx: c, page: p } = await fresh(server, { threads });
    const t0 = Date.now();
    await p.getByLabel('Event rows').selectOption('1000000');
    await p.getByRole('button', { name: 'Generate', exact: true }).click();
    await p.locator('[data-table="events"]').waitFor({ timeout: 180000 });
    const loadMs = Date.now() - t0;
    const funnel = 'SELECT device, COUNT(*) AS events, COUNT(*) FILTER (WHERE event_type = \'purchase\') AS purchases, SUM(amount) AS revenue, AVG(latency_ms) AS avg_latency_ms FROM events GROUP BY device ORDER BY events DESC';
    const range = 'SELECT COUNT(*) AS events, SUM(amount) AS revenue FROM events WHERE event_id >= 200000 AND event_id < 210000';
    const times = { funnel: [], range: [] };
    let stats = {};
    for (let i = 0; i < 12; i++) {
        const a = await runSql(p, funnel); times.funnel.push(a.timing.total); stats.funnel = a.stats;
        const b = await runSql(p, range); times.range.push(b.timing.total); stats.range = b.stats;
    }
    out.events.push({ threads, isolated: server === isolated, generateAndCacheMs: loadMs,
        funnelMedianMs: r1(median(times.funnel.slice(2))), rangeMedianMs: r1(median(times.range.slice(2))),
        funnelPartitions: stats.funnel.partitions, rangeScanned: stats.range.scanned, rangeSkipped: stats.range.skipped,
        cachedMiB: r1(stats.funnel.cachedBytes / 1048576) });
    await c.close();
}

await browser.close();
plain.close(); isolated.close();
const sizes = JSON.parse(await fs.readFile(path.join(dist, '../playground-size.json'), 'utf8').catch(() => '{}'));
out.sizes = { initialGzipKiB: r1((sizes.initialGzip ?? 0) / 1024), withDataGzipKiB: r1((sizes.withDataGzip ?? 0) / 1024) };
out.coldMedian = Object.fromEntries(['ready', 'firstResult', 'dataLoad', 'domContentLoaded', 'editorLoaded'].map(k => [k, r1(median(out.cold.map(c => c[k])))]));
await fs.writeFile(path.join(dist, '../playground-perf.json'), JSON.stringify(out, null, 1) + '\n');
console.log(JSON.stringify(out, null, 1));
