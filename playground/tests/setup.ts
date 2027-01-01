import { fileURLToPath } from 'node:url';
// Fixtures: Parquet files written by the repository's own minimal writer
// (tests/m3_test.py) and a CSV with edge-case values.
import { execFileSync } from 'node:child_process';
import { mkdirSync, writeFileSync, existsSync } from 'node:fs';
import path from 'node:path';

export default function setup() {
    const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
    if (!existsSync(path.resolve(process.env.AUK_PLAYGROUND_OUT ?? path.resolve(root, '../build/playground'), 'index.html')))
        throw new Error('Build the playground first: make playground');
    const dir = path.join(root, 'tests/fixtures');
    mkdirSync(dir, { recursive: true });
    const py = process.env.PYTHON || 'python3';
    const write = (name: string, code: string) => writeFileSync(path.join(dir, name), execFileSync(py,
        ['-B', '-c', 'import sys; from m3_test import parquet; sys.stdout.buffer.write(' + code + ')'],
        { cwd: path.resolve(root, '../tests') }));
    write('events.parquet', 'parquet([(i, i % 7) for i in range(20000)])');
    write('snappy.parquet', 'parquet([(1, 4), (2, None), (3, -7)], True)');
    writeFileSync(path.join(dir, 'edge.csv'),
        'id,label,amount,ratio,day,flag\n' +
        '9223372036854775807,"Zoë, ""東京"" 👋",12.50,0.25,2024-02-29,true\n' +
        '-9223372036854775808,,-0.05,1e3,1969-12-31,false\n' +
        '3,"",7,,,\n');
}
