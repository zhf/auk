// CSV inspection for imports. Auk-Wasm requires explicit column types, so
// the playground samples the beginning of the input and proposes the widest
// type that accepts every sampled value. Users can correct each choice.
export const COLUMN_TYPES = ['bigint', 'integer', 'decimal', 'double', 'boolean', 'text', 'date', 'timestamp'] as const;
export type ColumnType = typeof COLUMN_TYPES[number];

export interface ColumnGuess {
    name: string;
    type: ColumnType;
    scale: number;
    precision: number;
    samples: string[];
    nulls: number;
    reason: string;
}

export interface Inspection {
    columns: ColumnGuess[];
    rows: (string | null)[][];
    sampled: number;
    complete: boolean;
    headerBytes: number;
    bom: boolean;
    warnings: string[];
}

const SAMPLE_BYTES = 1 << 20;
const SAMPLE_ROWS = 5000;

interface Cell { value: string; quoted: boolean }

// RFC 4180 records with quoted fields, doubled quotes, CRLF and embedded newlines.
// Returns parsed records and the character index after each record.
export function parseRecords(text: string, maxRecords: number, complete: boolean) {
    const records: Cell[][] = [];
    const ends: number[] = [];
    let i = 0;
    const n = text.length;
    while (i < n && records.length < maxRecords) {
        const record: Cell[] = [];
        let field = '', quoted = false, done = false;
        const startRecord = i;
        for (;;) {
            if (i >= n) {
                if (!complete) { done = false; i = startRecord; break; }
                record.push({ value: field, quoted });
                done = true;
                break;
            }
            const c = text[i];
            if (c === '"' && field === '' && !quoted) {
                quoted = true;
                i++;
                let closed = false;
                while (i < n) {
                    if (text[i] === '"') {
                        if (text[i + 1] === '"') { field += '"'; i += 2; continue; }
                        i++;
                        closed = true;
                        break;
                    }
                    field += text[i++];
                }
                if (!closed && !complete) { i = startRecord; break; }
                continue;
            }
            if (c === ',') { record.push({ value: field, quoted }); field = ''; quoted = false; i++; continue; }
            if (c === '\n' || c === '\r') {
                record.push({ value: field, quoted });
                i += c === '\r' && text[i + 1] === '\n' ? 2 : 1;
                done = true;
                break;
            }
            field += c;
            i++;
        }
        if (!done) break;
        records.push(record);
        ends.push(i);
    }
    return { records, ends };
}

const INT = /^-?[0-9]+$/;
const DEC = /^-?[0-9]+\.[0-9]+$/;
const DBL = /^-?[0-9]+(\.[0-9]+)?([eE][-+]?[0-9]+)?$/;
const DATE = /^(\d{4})-(\d{2})-(\d{2})$/;
const TS = /^(\d{4})-(\d{2})-(\d{2})[ T]([01]\d|2[0-3]):([0-5]\d):([0-5]\d)(\.\d{1,6})?(Z|[+-]\d{2}:\d{2})?$/;
const MIN64 = -(2n ** 63n), MAX64 = 2n ** 63n - 1n;

function validDate(y: number, m: number, d: number) {
    if (m < 1 || m > 12 || d < 1) return false;
    const days = [31, (y % 4 === 0 && y % 100 !== 0) || y % 400 === 0 ? 29 : 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];
    return d <= days[m - 1];
}

function guess(name: string, values: Cell[]): ColumnGuess {
    const present = values.filter(c => c.quoted || c.value !== '');
    const nulls = values.length - present.length;
    const samples = present.slice(0, 4).map(c => c.value);
    const base = { name, scale: 0, precision: 18, samples, nulls };
    if (!present.length) return { ...base, type: 'text', reason: 'No values in the sample' };
    if (present.some(c => c.quoted && c.value === ''))
        return { ...base, type: 'text', reason: 'Quoted empty strings are text' };
    const v = present.map(c => c.value);
    if (v.every(x => /^(true|false)$/i.test(x))) return { ...base, type: 'boolean', reason: 'true and false' };
    if (v.every(x => INT.test(x))) {
        const fits = v.every(x => { const b = BigInt(x); return b >= MIN64 && b <= MAX64; });
        if (fits) return { ...base, type: 'bigint', reason: 'Whole numbers, signed 64-bit' };
        return { ...base, type: 'text', reason: 'Integers outside signed 64-bit range' };
    }
    if (v.every(x => INT.test(x) || DEC.test(x))) {
        let scale = 0, whole = 0;
        for (const x of v) {
            const [i, f = ''] = x.replace('-', '').split('.');
            scale = Math.max(scale, f.length);
            whole = Math.max(whole, i.replace(/^0+(?=\d)/, '').length);
        }
        if (whole + scale <= 18)
            return { ...base, type: 'decimal', scale, precision: 18, reason: `Exact decimals, up to ${scale} places` };
    }
    if (v.every(x => DBL.test(x))) return { ...base, type: 'double', reason: 'Floating-point numbers' };
    if (v.every(x => { const m = DATE.exec(x); return m && validDate(+m[1], +m[2], +m[3]); }))
        return { ...base, type: 'date', reason: 'ISO dates' };
    if (v.every(x => { const m = TS.exec(x); return m && validDate(+m[1], +m[2], +m[3]); }))
        return { ...base, type: 'timestamp', reason: 'ISO timestamps' };
    return { ...base, type: 'text', reason: 'Text' };
}

async function head(input: Blob | string): Promise<{ text: string; complete: boolean; bom: boolean }> {
    if (typeof input === 'string') {
        const bom = input.charCodeAt(0) === 0xfeff;
        return { text: bom ? input.slice(1) : input, complete: true, bom };
    }
    const bytes = new Uint8Array(await input.slice(0, SAMPLE_BYTES).arrayBuffer());
    const bom = bytes[0] === 0xef && bytes[1] === 0xbb && bytes[2] === 0xbf;
    const complete = input.size <= SAMPLE_BYTES;
    let text: string;
    try {
        text = new TextDecoder('utf-8', { fatal: true }).decode(bytes.subarray(bom ? 3 : 0), { stream: !complete });
    } catch {
        throw new Error('The file is not valid UTF-8. Auk reads UTF-8 CSV.');
    }
    return { text, complete, bom };
}

export async function inspect(input: Blob | string): Promise<Inspection> {
    const { text, complete, bom } = await head(input);
    const { records, ends } = parseRecords(text, SAMPLE_ROWS + 1, complete);
    if (!records.length || !records[0].length) throw new Error('The input has no header row');
    const header = records[0].map(c => c.value);
    const warnings: string[] = [];
    if (header.length === 1 && /[;\t|]/.test(header[0]))
        warnings.push('The header has one column but contains ";", tab or "|". Auk reads comma-separated values only.');
    if (header.length > 32) throw new Error(`The file has ${header.length} columns. Auk tables have at most 32.`);
    const seen = new Set<string>();
    for (const h of header) {
        if (!h) throw new Error('Every header field needs a name');
        if (seen.has(h.toLowerCase())) throw new Error(`Duplicate column name "${h}"`);
        seen.add(h.toLowerCase());
    }
    const body = records.slice(1);
    const ragged = body.findIndex(r => r.length !== header.length && !(r.length === 1 && r[0].value === '' && header.length > 1));
    if (ragged >= 0) warnings.push(`Row ${ragged + 2} has ${body[ragged].length} fields; the header has ${header.length}.`);
    const columns = header.map((name, j) => guess(name, body.map(r => r[j] ?? { value: '', quoted: false })));
    const headerChars = ends[0];
    const headerBytes = new TextEncoder().encode(text.slice(0, headerChars)).length + (bom ? 3 : 0);
    if (!complete) warnings.push(`Types were inferred from the first ${body.length.toLocaleString('en-US')} rows. Auk validates every row when it scans the table.`);
    return {
        columns,
        rows: body.slice(0, 50).map(r => header.map((_, j) => {
            const c = r[j];
            return !c || (!c.quoted && c.value === '') ? null : c.value;
        })),
        sampled: body.length,
        complete: complete && body.length < SAMPLE_ROWS,
        headerBytes,
        bom,
        warnings,
    };
}

export function typeSpec(c: { type: ColumnType; precision: number; scale: number }): string {
    return c.type === 'decimal' ? `decimal(${c.precision},${c.scale})` : c.type;
}

const csvName = (s: string) => /[",\r\n]/.test(s) ? '"' + s.replace(/"/g, '""') + '"' : s;

// Replace the header record without reading the rest of a large file.
export function withHeader(input: Blob | string, names: string[], headerBytes: number): Blob | string {
    const header = names.map(csvName).join(',') + '\n';
    if (typeof input === 'string') {
        const body = new TextEncoder().encode(input).subarray(headerBytes);
        return header + new TextDecoder().decode(body);
    }
    return new Blob([header, input.slice(headerBytes)], { type: 'text/csv' });
}

export function suggestName(file: string, taken: Set<string>): string {
    let base = file.replace(/\.[^.]+$/, '').toLowerCase().replace(/[^a-z0-9_]+/g, '_').replace(/^_+|_+$/g, '');
    if (!base || /^[0-9]/.test(base)) base = 't_' + base;
    base = base.slice(0, 48) || 'data';
    let name = base, n = 2;
    while (taken.has(name)) name = `${base}_${n++}`;
    return name;
}

export function validName(name: string, taken: Set<string>): string | null {
    if (!name) return 'Enter a table name';
    if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(name)) return 'Use letters, digits and underscores, starting with a letter';
    if (name.length > 63) return 'Use at most 63 characters';
    if ([...taken].some(t => t.toLowerCase() === name.toLowerCase())) return 'A table with this name exists';
    return null;
}
