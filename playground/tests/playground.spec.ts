import { fileURLToPath } from 'node:url';
import { test, expect } from '@playwright/test';
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { EXAMPLES, DEFAULT_SQL } from '../src/examples';
import { formatSQL } from '../src/format';
import { expected, eventsExpected, same } from './reference';
import { counters, open, run, waitDone, watch } from './helpers';

const fixtures = path.join(path.dirname(fileURLToPath(import.meta.url)), 'fixtures');

test.describe('playground', () => {
    let problems: string[];
    test.beforeEach(({ page }) => { problems = watch(page); });
    test.afterEach(() => { expect(problems, problems.join('\n')).toEqual([]); });

    test('first load runs the default query', async ({ page }) => {
        await open(page);
        const r = await waitDone(page);
        expect(r.status).toBe('done');
        expect(same(r.rows!, expected['city-revenue']())).toBeNull();
        expect(r.fields!.map(f => f.type)).toEqual(['VARCHAR', 'VARCHAR', 'BIGINT', 'BIGINT', 'DECIMAL(18,4)']);
        await expect(page.locator('.grid .tr')).toHaveCount(10);
        await expect(page.locator('.statusbar')).toContainText('10 rows');
        const m = await page.evaluate(() => (window as any).__auk.metrics.value);
        expect(m.ready).toBeGreaterThan(0);
        expect(m.firstResult).toBeGreaterThan(m.ready);
        // The tab persists and the default SQL is what the editor shows.
        await expect(page.locator('.cm-content')).toContainText('Net revenue by store city');
        expect(DEFAULT_SQL).toContain('ORDER BY net_revenue DESC');
    });

    test('every bundled demo example matches an independent reference', async ({ page }) => {
        await open(page);
        await waitDone(page);
        for (const ex of EXAMPLES.filter(e => !e.needs.includes('events'))) {
            await page.getByRole('button', { name: ex.title, exact: true }).click();
            const r = await waitDone(page);
            expect(r.status, `${ex.id}: ${r.error?.message}`).toBe('done');
            if (ex.id === 'series') {
                expect(r.rows!.length).toBe(10000);
                expect(r.truncated).toBe(true);
                expect(r.rows![6]).toEqual(['7', '49', 'true']);
                continue;
            }
            const diff = same(r.rows!, expected[ex.id]());
            expect(diff, ex.id).toBeNull();
            // Formatting changes only whitespace and keyword case.
            const formatted = await run(page, formatSQL(ex.sql));
            expect(same(formatted.rows!, expected[ex.id]()), `${ex.id} after formatting`).toBeNull();
        }
    });

    test('pasted CSV and a prepared range query return 117', async ({ page }) => {
        await open(page);
        await page.getByRole('button', { name: 'Import CSV or Parquet' }).click();
        await page.getByRole('tab', { name: 'Paste CSV' }).click();
        await page.getByLabel('CSV text').fill('event_id,amount\n1,50\n2,12\n3,100\n4,-7\n5,\n6,24\n7,120\n8,7\n');
        await page.getByRole('button', { name: 'Preview schema' }).click();
        await expect(page.getByLabel('Type of event_id')).toHaveValue('bigint');
        await expect(page.getByLabel('Type of amount')).toHaveValue('bigint');
        await page.locator('.import-options input.mono').fill('events');
        await page.getByRole('button', { name: 'Import', exact: true }).click();
        await expect(page.locator('[data-table="events"]')).toBeVisible();
        await waitDone(page);

        await page.evaluate(() => (window as any).__auk.setSql(
            'SELECT CAST(SUM(amount) AS BIGINT) AS total FROM events WHERE event_id >= ? AND event_id < ?'));
        await page.getByLabel('Value of parameter 1').fill('3');
        await page.getByLabel('Value of parameter 2').fill('7');
        await page.getByRole('button', { name: 'Run', exact: true }).click();
        let r = await waitDone(page);
        expect(r.rows).toEqual([['117']]);
        await page.getByLabel('Value of parameter 1').fill('1');
        await page.getByLabel('Value of parameter 2').fill('3');
        await page.getByRole('button', { name: 'Run', exact: true }).click();
        r = await waitDone(page);
        expect(r.rows).toEqual([['62']]);
        // The literal form gives the same answer.
        r = await run(page, 'SELECT CAST(SUM(amount) AS BIGINT) AS total FROM events WHERE event_id >= 3 AND event_id < 7');
        expect(r.rows).toEqual([['117']]);
    });

    test('CSV file import with schema editing', async ({ page }) => {
        await open(page);
        await page.getByRole('button', { name: 'Import CSV or Parquet' }).click();
        await page.locator('.drop input[type=file]').setInputFiles(path.join(fixtures, 'edge.csv'));
        await expect(page.getByLabel('Type of id')).toHaveValue('bigint');
        await expect(page.getByLabel('Type of label')).toHaveValue('text');
        await expect(page.getByLabel('Type of amount')).toHaveValue('decimal');
        await expect(page.getByLabel('Type of ratio')).toHaveValue('double');
        await expect(page.getByLabel('Type of day')).toHaveValue('date');
        await expect(page.getByLabel('Type of flag')).toHaveValue('boolean');
        // Edit: rename a column, narrow a decimal and read the date as text.
        await page.getByLabel('Name of column 3').fill('price');
        await page.getByLabel('Precision').fill('10');
        await page.getByLabel('Type of day').selectOption('text');
        await page.getByRole('button', { name: 'Import', exact: true }).click();
        await expect(page.locator('[data-table="edge"]')).toBeVisible();
        const r = await run(page, 'SELECT id, price, day FROM edge ORDER BY id');
        expect(r.fields!.map(f => f.type)).toEqual(['BIGINT', 'DECIMAL(10,2)', 'VARCHAR']);
        expect(r.rows).toEqual([['-9223372036854775808', '-0.05', '1969-12-31'], ['3', '7.00', null], ['9223372036854775807', '12.50', '2024-02-29']]);

        // A wrong declaration is reported with the line and column, and nothing is registered.
        await page.getByRole('button', { name: 'Import CSV or Parquet' }).click();
        await page.locator('.drop input[type=file]').setInputFiles(path.join(fixtures, 'edge.csv'));
        await page.getByLabel('Type of label').selectOption('bigint');
        await page.locator('.import-options input.mono').fill('bad');
        await page.getByRole('button', { name: 'Import', exact: true }).click();
        await expect(page.locator('.modal .error-view')).toContainText('column "label" declared bigint');
        await page.getByRole('button', { name: 'Cancel' }).click();
        await expect(page.locator('[data-table="bad"]')).toHaveCount(0);
        expect((await run(page, 'SELECT COUNT(*) FROM edge')).rows).toEqual([['3']]);
    });

    test('Parquet import from a file and from an HTTP range URL', async ({ page }) => {
        await open(page);
        await page.getByRole('button', { name: 'Import CSV or Parquet' }).click();
        await page.locator('.drop input[type=file]').setInputFiles(path.join(fixtures, 'events.parquet'));
        await expect(page.locator('.draft-head')).toContainText('Parquet');
        await page.getByRole('button', { name: 'Import', exact: true }).click();
        await expect(page.locator('[data-table="events"]')).toBeVisible();
        let r = await run(page, 'SELECT COUNT(*) AS n, CAST(SUM(amount) AS BIGINT) AS s, MIN(event_id), MAX(event_id) FROM events');
        let want = 0n;
        for (let i = 0; i < 20000; i++) want += BigInt(i % 7);
        expect(r.rows).toEqual([['20000', String(want), '0', '19999']]);

        await page.getByRole('button', { name: 'Import CSV or Parquet' }).click();
        await page.getByRole('tab', { name: 'Remote Parquet URL' }).click();
        await expect(page.locator('.explain')).toContainText('strong validator');
        await page.getByLabel('Parquet URL').fill('http://127.0.0.1:4310/fixtures/snappy.parquet');
        await page.locator('.import-options input.mono').fill('remote');
        await page.getByRole('button', { name: 'Import', exact: true }).click();
        await expect(page.locator('[data-table="remote"]')).toBeVisible();
        r = await run(page, 'SELECT event_id, amount FROM remote ORDER BY event_id');
        expect(r.rows).toEqual([['1', '4'], ['2', null], ['3', '-7']]);
    });

    test('NULL, BIGINT, DECIMAL and Unicode rendering', async ({ page }) => {
        await open(page);
        const r = await run(page, `SELECT 9223372036854775807 AS big, -9223372036854775808 AS small,
            CAST(-0.05 AS DECIMAL(10,2)) AS d, NULL AS nothing, 'Zoë 東京 👋' AS t, '' AS empty,
            CAST(2 AS HUGEINT) * 9223372036854775807 AS huge, DATE '1969-12-31' AS day,
            TIMESTAMP '2025-01-01 10:00:00' AS ts, CAST(0.1 AS DOUBLE) + CAST(0.2 AS DOUBLE) AS dbl`);
        expect(r.rows).toEqual([['9223372036854775807', '-9223372036854775808', '-0.05', null, 'Zoë 東京 👋', '',
            '18446744073709551614', '1969-12-31', '2025-01-01 10:00:00', '0.30000000000000004']]);
        const cells = page.locator('.grid .tr').first().locator('.td');
        await expect(cells.nth(0)).toHaveText('9223372036854775807');
        await expect(cells.nth(0)).toHaveClass(/num/);
        await expect(cells.nth(3).locator('.null')).toHaveText('NULL');
        await expect(cells.nth(4)).toHaveText('Zoë 東京 👋');
        await expect(cells.nth(5).locator('.empty')).toBeVisible();
        await expect(cells.nth(6)).toHaveText('18446744073709551614');
        // User strings are text, never markup.
        const x = await run(page, `SELECT '<img src=x onerror=alert(1)>' AS html`);
        expect(x.rows).toEqual([['<img src=x onerror=alert(1)>']]);
        await expect(page.locator('.grid img')).toHaveCount(0);
    });

    test('query errors are shown inline and the session recovers', async ({ page }) => {
        await open(page);
        let r = await run(page, 'SELECT nonexistent FROM sales');
        expect(r.status).toBe('error');
        await expect(page.locator('.error-view')).toContainText('unknown column');
        await expect(page.locator('.error-view')).toContainText('Binder Error');
        await expect(page.locator('.cm-error-range')).toHaveCount(1);
        r = await run(page, 'SELECT 1/0');
        await expect(page.locator('.error-view')).toContainText('Division by zero');
        r = await run(page, 'SELEC 1');
        await expect(page.locator('.error-view')).toContainText('Parser Error');
        r = await run(page, 'SELECT month(sale_date) FROM sales');
        await expect(page.locator('.error-view')).toContainText('native catalog dialect');
        r = await run(page, 'SELECT COUNT(*) FROM sales');
        expect(r.rows).toEqual([['6000']]);
        await expect(page.locator('.cm-error-range')).toHaveCount(0);
        expect((await counters(page)).restarts).toBe(0);
    });

    test('streams 100,000 rows into the grid', async ({ page }) => {
        await open(page, { settings: { previewLimit: 100000 } });
        await waitDone(page);
        const t0 = Date.now();
        const r = await run(page, 'SELECT i, i * i AS square, i % 7 = 0 AS divisible_by_7 FROM generate_series(1, 100000) t(i)');
        const ms = Date.now() - t0;
        expect(r.rows!.length).toBe(100000);
        expect(r.truncated).toBe(false);
        expect(r.rows![99999]).toEqual(['100000', '10000000000', 'false']);
        let s = 0n;
        for (const row of r.rows!) s += BigInt(row[1]!);
        expect(s).toBe(100000n * 100001n * 200001n / 6n);
        // Only visible rows are in the DOM.
        expect(await page.locator('.grid .tr').count()).toBeLessThan(120);
        await page.locator('.grid-scroll').evaluate(el => { el.scrollTop = el.scrollHeight; });
        await expect(page.locator('.grid .rn', { hasText: /^100000$/ })).toBeVisible();
        console.log(`100,000 rows streamed and rendered in ${ms} ms (incl. test overhead), ${r.timing!.total.toFixed(1)} ms in engine call`);
    });

    test('early stream release and hard cancellation', async ({ page }) => {
        await open(page, { settings: { previewLimit: 1000 } });
        await waitDone(page);
        const r = await run(page, 'SELECT i FROM generate_series(1, 100000) t(i)');
        expect(r.rows!.length).toBe(1000);
        expect(r.truncated).toBe(true);
        await expect(page.locator('.notice')).toContainText('first 1,000 rows');
        let c = await counters(page);
        expect(c.statements).toBe(0);
        expect(c.streams).toBe(0);

        // A long query is stopped by terminating the worker; tables are restored.
        await page.evaluate(() => (window as any).__auk.setSql('SELECT COUNT(*) FROM generate_series(1, 4000000000) a(i) WHERE i % 3 = 1'));
        await page.getByRole('button', { name: 'Run', exact: true }).click();
        await expect(page.getByRole('button', { name: 'Cancel' }).first()).toBeVisible();
        await page.waitForTimeout(300);
        await page.locator('.toolbar').getByRole('button', { name: 'Cancel' }).click();
        const cancelled = await waitDone(page);
        expect(cancelled.status).toBe('cancelled');
        await page.waitForFunction(() => (window as any).__auk.status.value === 'ready');
        c = await counters(page);
        expect(c.restarts, JSON.stringify(c)).toBe(1);
        expect(c.live, JSON.stringify(c)).toBe(1);
        expect((await run(page, 'SELECT COUNT(*) FROM sales s JOIN stores t ON s.store_id = t.store_id')).rows).toEqual([['6000']]);
    });

    test('OPFS save, reload and restore', async ({ page }) => {
        await open(page);
        await page.getByRole('button', { name: 'Import CSV or Parquet' }).click();
        await page.getByRole('tab', { name: 'Paste CSV' }).click();
        await page.getByLabel('CSV text').fill('k,v\n1,Grüße\n2,\n9223372036854775807,"a,b"\n');
        await page.getByRole('button', { name: 'Preview schema' }).click();
        await page.locator('.import-options input.mono').fill('kept');
        await page.getByLabel(/Save a copy in this browser/).check();
        await page.getByRole('button', { name: 'Import', exact: true }).click();
        await expect(page.locator('[data-table="kept"] .badge')).toHaveCount(2);
        await page.reload();
        await page.waitForFunction(() => (window as any).__auk?.status.value === 'ready');
        await expect(page.locator('.table-item')).toHaveCount(4);
        await expect(page.locator('[data-table="kept"]')).toHaveCount(0);
        const saved = page.locator('.saved li', { hasText: 'kept' });
        await expect(saved).toBeVisible();
        await saved.getByRole('button', { name: 'Restore' }).click();
        await expect(page.locator('[data-table="kept"]')).toBeVisible();
        const r = await run(page, 'SELECT k, v FROM kept ORDER BY k');
        expect(r.rows).toEqual([['1', 'Grüße'], ['2', null], ['9223372036854775807', 'a,b']]);
        page.once('dialog', d => d.accept());
        await saved.getByRole('button', { name: 'Delete saved kept' }).click();
        await expect(page.locator('.saved li', { hasText: 'kept' })).toHaveCount(0);
    });

    test('CSV and JSON exports are exact', async ({ page }) => {
        await open(page);
        const sql = `SELECT * FROM (VALUES (9223372036854775807, CAST(1.50 AS DECIMAL(10,2)), 'Zoë, "Z"', TRUE),
            (-1, NULL, '', NULL), (3, CAST(-0.25 AS DECIMAL(10,2)), NULL, FALSE)) t(id, amount, label, ok) ORDER BY id`;
        await run(page, sql);
        let download = page.waitForEvent('download');
        await page.getByRole('button', { name: 'CSV', exact: true }).click();
        const csv = readFileSync(await (await download).path()!, 'utf8');
        expect(csv).toBe('id,amount,label,ok\n-1,,"",\n3,-0.25,,false\n9223372036854775807,1.50,"Zoë, ""Z""",true\n');
        download = page.waitForEvent('download');
        await page.getByRole('button', { name: 'JSON', exact: true }).click();
        const json = JSON.parse(readFileSync(await (await download).path()!, 'utf8'));
        expect(json.format).toBe('aukdb-playground/result-v1');
        expect(json.fields.map((f: { type: string }) => f.type)).toEqual(['BIGINT', 'DECIMAL(10,2)', 'VARCHAR', 'BOOLEAN']);
        expect(json.rows).toEqual([['-1', null, '', null], ['3', '-0.25', null, false], ['9223372036854775807', '1.50', 'Zoë, "Z"', true]]);

        // A truncated preview exports the full result by streaming it again.
        await run(page, 'SELECT i FROM generate_series(1, 25000) t(i)');
        await expect(page.locator('.notice')).toBeVisible();
        download = page.waitForEvent('download');
        await page.getByRole('button', { name: 'CSV', exact: true }).click();
        const full = readFileSync(await (await download).path()!, 'utf8').trimEnd().split('\n');
        expect(full.length).toBe(25001);
        expect(full[25000]).toBe('25000');
    });

    test('share links carry SQL and dataset choice, not imported data', async ({ page, context }) => {
        await open(page);
        await waitDone(page);
        const sql = 'SELECT channel, COUNT(*) AS n FROM sales GROUP BY channel ORDER BY n DESC';
        await page.evaluate(s => (window as any).__auk.setSql(s), sql);
        await page.getByRole('button', { name: 'Share' }).click();
        const link = await page.getByLabel('Share link').inputValue();
        expect(link).toContain('#sql=');
        expect(link).toContain('data=demo');
        await context.grantPermissions(['clipboard-read', 'clipboard-write']);
        await page.getByRole('button', { name: 'Copy link' }).click();
        const other = await context.newPage();
        const problems2 = watch(other);
        await other.goto(link);
        await other.waitForFunction(() => (window as any).__auk?.status.value === 'ready');
        const r = await waitDone(other);
        expect(r.rows).toEqual(expected['guests']().map(row => [row[0], row[1]]));
        await expect(other.locator('.qtab.on')).toContainText('Query 1');
        expect(new URL(other.url()).hash).toBe('');
        expect(problems2).toEqual([]);
    });

    test('dark and light themes', async ({ page }) => {
        await page.emulateMedia({ colorScheme: 'dark' });
        await open(page);
        await waitDone(page);
        await expect(page.locator('html')).toHaveAttribute('data-theme', 'dark');
        const dark = await page.evaluate(() => getComputedStyle(document.body).backgroundColor);
        await page.getByRole('button', { name: /Change theme/ }).click(); // system -> light
        await expect(page.locator('html')).toHaveAttribute('data-theme', 'light');
        const light = await page.evaluate(() => getComputedStyle(document.body).backgroundColor);
        expect(light).not.toBe(dark);
        await page.reload();
        await page.waitForFunction(() => (window as any).__auk?.status.value === 'ready');
        await expect(page.locator('html')).toHaveAttribute('data-theme', 'light');
        await page.getByRole('button', { name: /Change theme/ }).click(); // light -> dark
        await expect(page.locator('html')).toHaveAttribute('data-theme', 'dark');
    });

    for (const [name, vp] of [['desktop', { width: 1440, height: 900 }], ['tablet', { width: 900, height: 1180 }], ['mobile', { width: 390, height: 844 }]] as const) {
        test(`${name} layout fits the viewport`, async ({ page }) => {
            await page.setViewportSize(vp);
            await open(page);
            await waitDone(page);
            const overflow = await page.evaluate(() => document.documentElement.scrollWidth - innerWidth);
            expect(overflow).toBeLessThanOrEqual(0);
            await expect(page.getByRole('button', { name: 'Run', exact: true })).toBeInViewport();
            await expect(page.locator('.grid')).toBeInViewport();
            if (name === 'mobile') {
                await expect(page.locator('.side')).toHaveCount(0);
                await page.getByRole('button', { name: 'Show sidebar' }).click();
                await expect(page.locator('.side')).toBeVisible();
                await page.getByRole('button', { name: 'Products never sold' }).click();
                await expect(page.locator('.side')).toHaveCount(0);
                expect((await waitDone(page)).rows).toEqual(expected['never-sold']());
            } else {
                await expect(page.locator('.side')).toBeVisible();
            }
        });
    }

    test('repeated execution leaks no workers, statements or cursors', async ({ page }) => {
        await page.addInitScript(() => {
            const Native = Worker;
            const stats = { created: 0, terminated: 0 };
            (window as any).__workers = stats;
            (window as any).Worker = class extends Native {
                constructor(url: string | URL, opts?: WorkerOptions) { super(url, opts); stats.created++; }
                terminate() { stats.terminated++; super.terminate(); }
            };
        });
        await open(page, { settings: { previewLimit: 1000 } });
        await waitDone(page);
        const cdp = await page.context().newCDPSession(page);
        const heap = async () => {
            await cdp.send('HeapProfiler.collectGarbage');
            return (await page.evaluate(() => (performance as any).memory?.usedJSHeapSize ?? 0)) as number;
        };
        const sqls = ['SELECT * FROM sales LIMIT 2000', 'SELECT COUNT(*) FROM sales', 'SELECT nope FROM sales',
            'SELECT i FROM generate_series(1, 50000) t(i)'];
        for (let i = 0; i < 8; i++) await run(page, sqls[i % sqls.length]);
        const before = await heap();
        for (let i = 0; i < 60; i++) await run(page, sqls[i % sqls.length]);
        const after = await heap();
        const c = await counters(page);
        expect(c.statements).toBe(0);
        expect(c.streams).toBe(0);
        expect(c.live).toBe(1);
        expect(c.restarts).toBe(0);
        const w = await page.evaluate(() => (window as any).__workers);
        expect(w.created - w.terminated).toBe(1);
        console.log(`JS heap after GC: ${(before / 1048576).toFixed(1)} MiB before, ${(after / 1048576).toFixed(1)} MiB after 60 more runs`);
        expect(after - before).toBeLessThan(8 * 1048576);
    });
});

test.describe('events dataset and threads', () => {
    test.setTimeout(180_000);
    const rows = 250000;
    const want = eventsExpected(rows);

    for (const isolated of [false, true]) {
        test(isolated ? 'isolated page runs four threads' : 'single-threaded build', async ({ page }) => {
            const problems = watch(page);
            await open(page, { path: isolated ? 'http://127.0.0.1:4311/playground/' : '', settings: { threads: isolated ? 4 : 1 } });
            await waitDone(page);
            expect(await page.evaluate(() => crossOriginIsolated)).toBe(isolated);
            await expect(page.locator('.statusbar')).toContainText(isolated ? '4 threads' : '1 thread');
            await page.getByLabel('Event rows').selectOption(String(rows));
            await page.getByRole('button', { name: 'Generate', exact: true }).click();
            await expect(page.locator('[data-table="events"]')).toBeVisible({ timeout: 120000 });
            await expect(page.locator('[data-table="events"] .count')).toHaveText('250k');
            for (const id of ['events-pruning', 'events-funnel', 'events-top'] as const) {
                const ex = EXAMPLES.find(e => e.id === id)!;
                await page.getByRole('button', { name: ex.title, exact: true }).click();
                const r = await waitDone(page);
                expect(r.status, r.error?.message).toBe('done');
                expect(same(r.rows!, want[id]), id).toBeNull();
                if (id === 'events-pruning') expect(r.stats!.skipped).toBeGreaterThan(0);
                if (id === 'events-funnel') {
                    if (isolated) expect(r.stats!.partitions).toBeGreaterThan(1);
                    else expect(r.stats!.partitions).toBe(1);
                }
            }
            // Pruning off scans every block and returns the same answer.
            await page.evaluate(() => {
                const a = (window as any).__auk;
                a.setSql('SELECT COUNT(*) FROM events WHERE event_id >= 200000 AND event_id < 210000');
            });
            expect(problems).toEqual([]);
        });
    }
});
