// Report raw and gzip sizes of the production build, split into what the
// first page view downloads and what loads later or on demand.
import { promises as fs } from 'node:fs';
import path from 'node:path';
import { gzipSync, brotliCompressSync, constants } from 'node:zlib';
import { fileURLToPath } from 'node:url';

const dist = path.resolve(process.env.AUK_PLAYGROUND_OUT ?? path.join(path.dirname(fileURLToPath(import.meta.url)), '../../build/playground'));

async function walk(dir) {
    const out = [];
    for (const e of await fs.readdir(dir, { withFileTypes: true })) {
        const p = path.join(dir, e.name);
        if (e.isDirectory()) out.push(...await walk(p)); else out.push(p);
    }
    return out;
}

const files = [];
for (const file of await walk(dist)) {
    const data = await fs.readFile(file);
    files.push({ file: path.relative(dist, file), raw: data.length, gzip: gzipSync(data, { level: 9 }).length,
        br: brotliCompressSync(data, { params: { [constants.BROTLI_PARAM_QUALITY]: 11 } }).length });
}
const html = await fs.readFile(path.join(dist, 'index.html'), 'utf8');
const cssFile = files.find(f => /^assets\/.*\.css$/.test(f.file));
const css = cssFile ? await fs.readFile(path.join(dist, cssFile.file), 'utf8') : '';
const fontRefs = new Set([...String(css).matchAll(/url\(([^)]+\.woff2)\)/g)].map(m => path.basename(m[1])));
const entry = new Set();
for (const m of html.matchAll(/(?:src|href)="([^"]+)"/g)) entry.add(path.basename(m[1]));
// The page loads the engine entry and worker modules, the single-threaded
// Wasm module and the demo dataset during startup.
const engine = ['aukdb/index.mjs', 'aukdb/batch.mjs', 'aukdb/worker.mjs', 'aukdb/files.mjs', 'aukdb/engine.mjs', 'aukdb/engine.wasm'];
const group = f => {
    if (f.file === 'logo/favicon.ico') return 'favicon';
    if (engine.includes(f.file)) return 'engine';
    if (f.file.startsWith('aukdb/')) return 'optional engine';
    if (f.file.startsWith('data/')) return 'demo data';
    if (f.file === 'index.html' || entry.has(path.basename(f.file))) return 'app (initial)';
    if (fontRefs.has(path.basename(f.file))) return 'fonts';
    if (f.file.startsWith('logo/')) return 'app (initial)';
    if (/^assets\/editor-/.test(f.file)) return 'editor (parallel)';
    return 'app (lazy)';
};
const groups = {};
for (const f of files) {
    const g = group(f);
    (groups[g] ??= { raw: 0, gzip: 0, br: 0, files: [] });
    groups[g].raw += f.raw; groups[g].gzip += f.gzip; groups[g].br += f.br; groups[g].files.push(f);
}
const kib = n => (n / 1024).toFixed(1).padStart(8) + ' KiB';
console.log('\nPlayground build: ' + dist);
for (const [g, v] of Object.entries(groups)) {
    console.log(`\n${g}`.padEnd(22) + kib(v.raw) + ' raw' + kib(v.gzip) + ' gzip' + kib(v.br) + ' brotli');
    for (const f of v.files.sort((a, b) => b.raw - a.raw))
        console.log('  ' + f.file.padEnd(40) + kib(f.raw) + kib(f.gzip) + kib(f.br));
}
const g = k => groups[k]?.gzip ?? 0;
const initial = g('app (initial)') + g('engine');
const withEditor = initial + g('editor (parallel)');
const withData = withEditor + g('demo data') + g('fonts') + g('favicon');
console.log(`\nApp shell + engine, gzip:                       ${kib(initial)}`);
console.log(`+ editor chunk, gzip:                           ${kib(withEditor)}`);
console.log(`+ fonts, favicon and demo data, gzip:           ${kib(withData)}`);
await fs.writeFile(path.join(dist, '../playground-size.json'), JSON.stringify({ groups, initialGzip: initial, withEditorGzip: withEditor, withDataGzip: withData }, null, 1));
