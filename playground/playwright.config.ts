import { defineConfig } from '@playwright/test';

// Two static servers: an ordinary origin, and one with COOP/COEP for the
// threaded engine. Both send the production Content-Security-Policy.
const channel = process.env.AUK_CHROME ? undefined : 'chrome';
export default defineConfig({
    testDir: 'tests',
    timeout: 90_000,
    expect: { timeout: 15_000 },
    fullyParallel: true,
    workers: process.env.CI ? 2 : 4,
    reporter: [['list']],
    globalSetup: './tests/setup.ts',
    use: {
        baseURL: 'http://127.0.0.1:4310/playground/',
        launchOptions: process.env.AUK_CHROME ? { executablePath: process.env.AUK_CHROME } : {},
        channel,
        acceptDownloads: true,
        trace: 'retain-on-failure',
    },
    webServer: [
        { command: 'node scripts/serve.mjs --port 4310 --fixtures tests/fixtures', url: 'http://127.0.0.1:4310/playground/', reuseExistingServer: false },
        { command: 'node scripts/serve.mjs --port 4311 --isolate --fixtures tests/fixtures', url: 'http://127.0.0.1:4311/playground/', reuseExistingServer: false },
    ],
});
