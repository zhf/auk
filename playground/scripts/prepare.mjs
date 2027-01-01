// Copy the Auk-Wasm distribution and write the bundled demo datasets into
// public/. Both directories are generated and ignored by Git.
import { promises as fs } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { demo } from './datasets.mjs';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const wasm = path.resolve(process.env.AUK_WASM_DIR ?? path.join(root, '../build/wasm'));
const FILES = ['index.mjs', 'batch.mjs', 'files.mjs', 'worker.mjs', 'engine.mjs', 'engine.wasm',
    'threads.mjs', 'threads.wasm', 'NOTICE.txt'];

const out = path.join(root, 'public/aukdb');
await fs.rm(out, { recursive: true, force: true });
await fs.mkdir(out, { recursive: true });
for (const name of FILES) {
    try {
        await fs.copyFile(path.join(wasm, name), path.join(out, name));
    } catch (err) {
        if (name === 'NOTICE.txt') continue;
        if (name.startsWith('threads.')) {
            console.warn(`prepare: ${name} missing. Run "make wasm-threads" for parallel execution.`);
            continue;
        }
        console.error(`prepare: cannot read ${path.join(wasm, name)}. Run "make wasm" first.`);
        process.exit(1);
    }
}
// Brand assets come from the repository's logo directory.
const logo = path.join(root, 'public/logo');
await fs.rm(logo, { recursive: true, force: true });
await fs.mkdir(logo, { recursive: true });
for (const name of ['auk.svg', 'favicon.ico'])
    await fs.copyFile(path.join(root, '../assets/logo', name), path.join(logo, name));

const pkg = JSON.parse(await fs.readFile(path.join(wasm, 'package.json'), 'utf8').catch(() => '{}'));

const data = path.join(root, 'public/data');
await fs.rm(data, { recursive: true, force: true });
await fs.mkdir(data, { recursive: true });
const tables = demo();
const manifest = { version: pkg.version ?? 'dev', tables: [] };
for (const [name, t] of Object.entries(tables)) {
    await fs.writeFile(path.join(data, name + '.csv'), t.csv);
    manifest.tables.push({ name, file: name + '.csv', types: t.types, description: t.description,
        bytes: Buffer.byteLength(t.csv), rows: t.csv.trimEnd().split('\n').length - 1 });
}
await fs.writeFile(path.join(data, 'demo.json'), JSON.stringify(manifest, null, 1) + '\n');
console.log('prepare: engine', manifest.version, 'and', manifest.tables.map(t => `${t.name} (${t.rows})`).join(', '));
