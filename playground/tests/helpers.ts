import { expect, type Page } from '@playwright/test';

export type ResultText = {
    status: string;
    fields?: { name: string; type: string; format: string }[];
    rows?: (string | null)[][];
    truncated?: boolean;
    stats?: Record<string, number>;
    error?: { message: string; category?: string };
};

// Fail on uncaught errors and CSP violations. Expected query errors are
// rendered by the app and never reach the console.
export function watch(page: Page) {
    const problems: string[] = [];
    page.on('pageerror', e => problems.push('pageerror: ' + e.message));
    page.on('console', m => {
        if (m.type() === 'error' && !/Failed to load resource: the server responded with a status of 404/.test(m.text()))
            problems.push('console: ' + m.text());
    });
    return problems;
}

export async function open(page: Page, { path = '', settings, demo = true }: { path?: string; settings?: object; demo?: boolean } = {}) {
    if (settings) {
        await page.addInitScript(s => {
            if (!sessionStorage.getItem('seeded')) {
                localStorage.setItem('auk.playground.v1.settings', JSON.stringify(s));
                sessionStorage.setItem('seeded', '1');
            }
        }, settings);
    }
    await page.goto(path);
    await page.waitForFunction(() => (window as any).__auk?.status.value === 'ready', null, { timeout: 30000 });
    if (demo) await page.waitForFunction(() => (window as any).__auk.tables.value.length >= 4, null, { timeout: 30000 });
}

export async function waitDone(page: Page, tab?: string): Promise<ResultText> {
    await page.waitForFunction(t => {
        const r = (window as any).__auk.result(t);
        return r && r.status !== 'running';
    }, tab, { timeout: 60000 });
    return page.evaluate(t => (window as any).__auk.result(t), tab);
}

export async function run(page: Page, sql: string): Promise<ResultText> {
    await page.evaluate(s => (window as any).__auk.setSql(s), sql);
    await page.locator('.cm-content').waitFor();
    await page.getByRole('button', { name: 'Run', exact: true }).click();
    return waitDone(page);
}

export const counters = (page: Page) => page.evaluate(() => (window as any).__auk.counters());
