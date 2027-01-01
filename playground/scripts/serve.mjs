#!/usr/bin/env node
// Static server for previews and browser tests. It mirrors the production
// headers: application/wasm, strong ETags with byte ranges, the site CSP and
// optional cross-origin isolation for the threaded engine.
//
//   node scripts/serve.mjs [--dir dist] [--base /playground/] [--port 4173]
//                          [--host 127.0.0.1] [--isolate] [--fixtures DIR]
import { createServer } from 'node:http';
import { createReadStream, promises as fs } from 'node:fs';
import { createHash } from 'node:crypto';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));

export const CSP = [
    "default-src 'self'",
    "script-src 'self' 'wasm-unsafe-eval'",
    "worker-src 'self'",
    "style-src 'self'",
    "img-src 'self' data: blob:",
    "font-src 'self'",
    "connect-src 'self' https: http://127.0.0.1:* http://localhost:*",
    "object-src 'none'",
    "base-uri 'none'",
    "frame-ancestors 'none'",
].join('; ');

const TYPES = {
    '.html': 'text/html; charset=utf-8', '.js': 'text/javascript; charset=utf-8',
    '.mjs': 'text/javascript; charset=utf-8', '.css': 'text/css; charset=utf-8',
    '.json': 'application/json', '.wasm': 'application/wasm', '.svg': 'image/svg+xml',
    '.ico': 'image/x-icon', '.png': 'image/png', '.woff2': 'font/woff2', '.csv': 'text/csv; charset=utf-8',
    '.parquet': 'application/vnd.apache.parquet', '.txt': 'text/plain; charset=utf-8', '.map': 'application/json',
};

function args(argv) {
    const o = { dir: process.env.AUK_PLAYGROUND_OUT ?? path.join(here, '../../build/playground'), base: '/playground/', port: 4173,
        host: '127.0.0.1', isolate: false, fixtures: null, csp: true };
    for (let i = 0; i < argv.length; i++) {
        const a = argv[i];
        if (a === '--isolate') o.isolate = true;
        else if (a === '--no-csp') o.csp = false;
        else if (a.startsWith('--')) o[a.slice(2)] = argv[++i];
    }
    o.port = Number(o.port);
    if (!o.base.endsWith('/')) o.base += '/';
    return o;
}

async function resolve(root, rel) {
    const file = path.resolve(root, '.' + path.posix.normalize('/' + rel));
    if (!file.startsWith(path.resolve(root))) return null;
    try {
        const st = await fs.stat(file);
        if (st.isDirectory()) return resolve(root, rel.replace(/\/?$/, '/index.html'));
        return { file, st };
    } catch { return null; }
}

export function start(options = {}) {
    const o = { ...args([]), ...options };
    const server = createServer(async (req, res) => {
        try {
            const url = new URL(req.url, 'http://x');
            const pathname = decodeURIComponent(url.pathname);
            res.setHeader('X-Content-Type-Options', 'nosniff');
            if (o.csp) res.setHeader('Content-Security-Policy', o.csp === true ? CSP : o.csp);
            if (o.isolate) {
                res.setHeader('Cross-Origin-Opener-Policy', 'same-origin');
                res.setHeader('Cross-Origin-Embedder-Policy', 'require-corp');
            }
            let found = null, cors = false;
            if (o.fixtures && pathname.startsWith('/fixtures/')) {
                found = await resolve(o.fixtures, pathname.slice('/fixtures/'.length));
                cors = true;
            } else if (pathname === '/' || pathname + '/' === o.base) {
                res.writeHead(302, { Location: o.base });
                return res.end();
            } else if (pathname.startsWith(o.base)) {
                found = await resolve(o.dir, pathname.slice(o.base.length) || 'index.html');
            }
            if (cors) {
                res.setHeader('Access-Control-Allow-Origin', '*');
                res.setHeader('Access-Control-Allow-Headers', 'Range, If-Match');
                res.setHeader('Access-Control-Expose-Headers', 'Content-Range, ETag, Content-Length');
                res.setHeader('Cross-Origin-Resource-Policy', 'cross-origin');
                if (req.method === 'OPTIONS') { res.writeHead(204); return res.end(); }
            }
            if (!found) { res.writeHead(404, { 'Content-Type': 'text/plain' }); return res.end('Not found'); }
            const { file, st } = found;
            const etag = '"' + createHash('sha1').update(file + st.size + st.mtimeMs).digest('hex').slice(0, 16) + '"';
            const type = TYPES[path.extname(file)] ?? 'application/octet-stream';
            res.setHeader('Content-Type', type);
            res.setHeader('ETag', etag);
            res.setHeader('Accept-Ranges', 'bytes');
            res.setHeader('Cache-Control', 'no-cache');
            const match = req.headers['if-match'];
            if (match && match !== etag && match !== '*') { res.writeHead(412); return res.end(); }
            const range = /^bytes=(\d*)-(\d*)$/.exec(req.headers.range ?? '');
            if (range) {
                let lo = range[1] === '' ? st.size - Number(range[2]) : Number(range[1]);
                let hi = range[1] === '' || range[2] === '' ? st.size - 1 : Math.min(Number(range[2]), st.size - 1);
                if (!(lo >= 0 && lo <= hi)) {
                    res.writeHead(416, { 'Content-Range': 'bytes */' + st.size });
                    return res.end();
                }
                res.writeHead(206, { 'Content-Range': `bytes ${lo}-${hi}/${st.size}`, 'Content-Length': hi - lo + 1 });
                if (req.method === 'HEAD') return res.end();
                return createReadStream(file, { start: lo, end: hi }).pipe(res);
            }
            res.writeHead(200, { 'Content-Length': st.size });
            if (req.method === 'HEAD') return res.end();
            createReadStream(file).pipe(res);
        } catch (err) {
            res.writeHead(500);
            res.end(String(err));
        }
    });
    return new Promise(ok => server.listen(o.port, o.host, () => ok(server)));
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
    const o = args(process.argv.slice(2));
    if (o.fixtures) o.fixtures = path.resolve(o.fixtures);
    o.dir = path.resolve(o.dir);
    const server = await start(o);
    const { port } = server.address();
    console.log(`Serving ${o.dir} at http://${o.host}:${port}${o.base}` +
        (o.isolate ? ' (cross-origin isolated)' : ''));
}
