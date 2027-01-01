// A fresh browser profile and a loopback-only origin for module workers and OPFS.
const { execFileSync } = require('node:child_process');
const { createRequire } = require('node:module');
const fs = require('node:fs');
const http = require('node:http');
const path = require('node:path');
const { gzipSync, inflateSync } = require('node:zlib');
const dir = path.resolve(process.argv[2]);
const deps = createRequire(path.resolve(dir, '../wasm-test/package.json'));
const { chromium } = deps('playwright-core');
const bench = process.argv.includes('--bench');
const files = new Map();
for (const name of ['index.mjs', 'files.mjs', 'worker.mjs', 'batch.mjs', 'engine.mjs', 'engine.wasm',
                    'threads.mjs', 'threads.wasm'])
    files.set('/' + name, fs.readFileSync(path.join(dir, name)));
if (bench) {
    for (const variant of ['engine', 'threads']) {
        const sizes = [...files].filter(([name]) => !name.startsWith(variant === 'engine' ? '/threads.' : '/engine.'))
            .reduce(([raw, gz], [, b]) => [raw + b.length, gz + gzipSync(b, { level: 6 }).length], [0, 0]);
        console.log(variant, 'browser bytes (raw, gzip -6)', ...sizes);
    }
}
files.set('/suite.mjs', fs.readFileSync(bench ? 'bench/wasm.mjs' : 'tests/wasm/suite.mjs'));
files.set('/events.csv', fs.readFileSync('examples/events.csv'));
files.set('/range.sql', fs.readFileSync('examples/range.sql'));
const log = [];
if (!bench) {
    const snapshots = JSON.parse(fs.readFileSync('tests/duckfile/checkpoints.json', 'utf8'));
    for (const v of [64, 69]) files.set('/v' + v + '.duckdb', inflateSync(Buffer.from(snapshots[v], 'base64')));
    const arrow = path.join(path.dirname(deps.resolve('apache-arrow')), 'Arrow.esnext.min.js');
    files.set('/arrow.js', fs.readFileSync(arrow));
    const fixture = code => execFileSync(process.env.PYTHON || 'python3',
        ['-B', '-c', 'import sys; from m3_test import parquet; sys.stdout.buffer.write(' + code + ')'],
        { cwd: 'tests' });
    files.set('/data.parquet', fixture('parquet([(i, i % 7) for i in range(20000)])'));
    files.set('/snappy.parquet', fixture('parquet([(1, 4), (2, None), (3, -7)], True)'));
}

function serve(req, res) {
    const url = req.url;
    if (url === '/favicon.ico') { res.writeHead(204); return res.end(); }
    if (bench || serve.isolated) {
        res.setHeader('Cross-Origin-Opener-Policy', 'same-origin');
        res.setHeader('Cross-Origin-Embedder-Policy', 'require-corp');
    }
    if (url === '/') {
        res.setHeader('Content-Type', 'text/html');
        return res.end('<!doctype html><title>Auk tests</title>' + (bench ? '' : '<script src="/arrow.js"></script>'));
    }
    const data = files.get(url);
    if (!data) {
        res.writeHead(404);
        return res.end();
    }
    res.setHeader('Content-Type', url.endsWith('.wasm') ? 'application/wasm'
        : url.endsWith('.js') || url.endsWith('.mjs') ? 'text/javascript' : 'application/octet-stream');
    if (url === '/data.parquet') {
        const range = /^bytes=(\d+)-(\d+)$/.exec(req.headers.range);
        if (!range) throw new Error('Unexpected full read');
        const lo = Number(range[1]), hi = Number(range[2]);
        if (lo > hi || hi >= data.length) throw new Error('Invalid byte range');
        if (log.length && req.headers['if-match'] !== '"one"') throw new Error('Missing snapshot validator');
        log.push([lo, hi]);
        res.writeHead(206, { ETag: serve.changed ? '"two"' : '"one"',
            'Content-Range': 'bytes ' + lo + '-' + hi + '/' + data.length });
        return res.end(data.subarray(lo, hi + 1));
    }
    res.end(data);
}

async function run() {
    const server = http.createServer(serve);
    await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
    let browser;
    try {
        browser = await chromium.launch(process.env.AUK_CHROME
            ? { executablePath: process.env.AUK_CHROME } : { channel: 'chrome' });
        console.log('Chrome', browser.version());
        const page = await browser.newPage();
        page.on('pageerror', error => console.error(error));
        page.on('console', msg => { if (msg.type() === 'error') console.error(msg.text()); });
        await page.goto('http://127.0.0.1:' + server.address().port);
        const invoke = method => page.evaluate(async fn => (await import('/suite.mjs'))[fn](), method);
        const result = await invoke('run');
        if (bench) fs.writeFileSync(path.join(dir, 'bench.json'), JSON.stringify(result, null, 2) + '\n');
        console.log(bench ? result.medians : result);
        if (!bench) {
            if (!log.length || log.some(([lo, hi]) => hi - lo + 1 >= files.get('/data.parquet').length))
                throw new Error('Expected partial reads');
            serve.changed = true;
            console.log(await invoke('changed'));
            await page.reload();
            console.log(await invoke('reopen'));
            serve.isolated = true;
            await page.reload();
            console.log(await invoke('parallel'));
        }
    } finally {
        await browser?.close();
        server.close();
    }
}
run().catch(error => { console.error(error); process.exitCode = 1; });
