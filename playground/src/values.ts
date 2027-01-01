// Exact decoding and display of Auk-Wasm result values. Cells are read from
// the transferred Arrow buffers on demand, so a large preview stays compact.
import type { Batch, Field, Value } from 'aukdb-wasm';

export type Kind = 'int' | 'bigint' | 'hugeint' | 'decimal' | 'float' | 'double' | 'bool' | 'text'
    | 'date' | 'timestamp' | 'timestamptz' | 'timestamp_ns' | 'time' | 'other';

export function kindOf(field: Field): Kind {
    const f = field.format, t = field.type.toUpperCase();
    if (f === 'l') return 'bigint';
    if (f === 'i' || f === 's') return 'int';
    if (f.startsWith('d:')) return t === 'HUGEINT' ? 'hugeint' : 'decimal';
    if (f === 'g') return 'double';
    if (f === 'f') return 'float';
    if (f === 'b') return 'bool';
    if (f === 'u') return 'text';
    if (f === 'tdD') return 'date';
    if (f === 'ttu') return 'time';
    if (f.startsWith('tsn')) return 'timestamp_ns';
    if (f.startsWith('tsu')) return /TZ|TIME ZONE/.test(t) ? 'timestamptz' : 'timestamp';
    return 'other';
}

export const isNumeric = (k: Kind) =>
    k === 'int' || k === 'bigint' || k === 'hugeint' || k === 'decimal' || k === 'float' || k === 'double';

const pad = (n: number | bigint, w = 2) => String(n).padStart(w, '0');

// Proleptic Gregorian conversion from days since 1970-01-01 (H. Hinnant).
export function civil(days: number): string {
    const z = days + 719468;
    const era = Math.floor(z / 146097);
    const doe = z - era * 146097;
    const yoe = Math.floor((doe - Math.floor(doe / 1460) + Math.floor(doe / 36524) - Math.floor(doe / 146096)) / 365);
    const doy = doe - (365 * yoe + Math.floor(yoe / 4) - Math.floor(yoe / 100));
    const mp = Math.floor((5 * doy + 2) / 153);
    const d = doy - Math.floor((153 * mp + 2) / 5) + 1;
    const m = mp < 10 ? mp + 3 : mp - 9;
    const y = yoe + era * 400 + (m <= 2 ? 1 : 0);
    const year = y < 0 ? '-' + pad(-y, 4) : y > 9999 ? '+' + y : pad(y, 4);
    return `${year}-${pad(m)}-${pad(d)}`;
}

function clock(units: bigint, perSecond: bigint): string {
    const seconds = units / perSecond, frac = units % perSecond;
    const s = Number(seconds);
    let text = `${pad(Math.floor(s / 3600))}:${pad(Math.floor(s / 60) % 60)}:${pad(s % 60)}`;
    if (frac) text += '.' + String(frac).padStart(String(perSecond).length - 1, '0').replace(/0+$/, '');
    return text;
}

function instant(v: bigint, perSecond: bigint): string {
    const perDay = 86400n * perSecond;
    let days = v / perDay, rem = v % perDay;
    if (rem < 0n) { rem += perDay; days -= 1n; }
    return civil(Number(days)) + ' ' + clock(rem, perSecond);
}

function float32(v: number): string {
    if (!Number.isFinite(v) || Number.isInteger(v)) return String(v);
    for (let p = 1; p <= 9; p++) {
        const s = v.toPrecision(p);
        if (Math.fround(Number(s)) === v) return String(Number(s));
    }
    return String(v);
}

// Text form used by the grid, clipboard and CSV export. It matches Auk's own
// VARCHAR casts for temporal values and never rounds exact numbers.
export function text(v: Value, kind: Kind): string {
    if (v === null) return '';
    switch (kind) {
        case 'date': return civil(Number(v));
        case 'timestamp': return instant(BigInt(v as bigint), 1000000n);
        case 'timestamptz': return instant(BigInt(v as bigint), 1000000n) + '+00';
        case 'timestamp_ns': return instant(BigInt(v as bigint), 1000000000n);
        case 'time': return clock(BigInt(v as bigint), 1000000n);
        case 'float': return float32(v as number);
        default: return String(v);
    }
}

// JSON export representation. BIGINT, HUGEINT and DECIMAL values are JSON
// strings holding the exact base-10 value, so no JSON parser can round them.
export function json(v: Value, kind: Kind): unknown {
    if (v === null) return null;
    switch (kind) {
        case 'bigint': case 'hugeint': case 'decimal': return String(v);
        case 'int': case 'double': case 'bool': return v;
        case 'float': return Number(float32(v as number));
        case 'text': return v;
        default: return text(v, kind);
    }
}

export function csvCell(v: Value, kind: Kind): string {
    if (v === null) return '';
    const s = text(v, kind);
    if (kind !== 'text') return s;
    return s === '' || /[",\r\n]/.test(s) ? '"' + s.replace(/"/g, '""') + '"' : s;
}

// Lossless conversion for charts only. The grid keeps exact values.
export function toNumber(v: Value, kind: Kind): number | null {
    if (v === null) return null;
    if (kind === 'date') return Number(v) * 86400000;
    if (kind === 'timestamp' || kind === 'timestamptz') return Number(v as bigint) / 1000;
    if (kind === 'timestamp_ns') return Number(v as bigint) / 1e6;
    if (kind === 'bool') return v ? 1 : 0;
    const n = Number(v);
    return Number.isFinite(n) ? n : null;
}

const utf8 = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });

type Reader = (i: number) => Value;

function reader(batch: Batch, j: number): Reader {
    const field = batch.fields[j];
    const { validity, data, offsets } = batch.columns[j];
    const valid = (i: number) => (validity[i >> 3] & (1 << (i & 7))) !== 0;
    let read: Reader;
    if (offsets) {
        const bytes = data as Uint8Array;
        read = i => utf8.decode(bytes.subarray(offsets[i], offsets[i + 1]));
    } else if (field.format === 'b') {
        const bits = data as Uint8Array;
        read = i => (bits[i >> 3] & (1 << (i & 7))) !== 0;
    } else if (field.format.startsWith('d:')) {
        const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
        const scale = Number(field.format.split(',')[1] ?? 0);
        const huge = field.type === 'HUGEINT';
        read = i => {
            const value = (view.getBigInt64(i * 16 + 8, true) << 64n) + view.getBigUint64(i * 16, true);
            if (huge) return value;
            if (!scale) return String(value);
            const digits = String(value < 0n ? -value : value).padStart(scale + 1, '0');
            return (value < 0n ? '-' : '') + digits.slice(0, -scale) + '.' + digits.slice(-scale);
        };
    } else {
        const values = data as ArrayLike<number | bigint>;
        read = i => values[i] as Value;
    }
    return i => valid(i) ? read(i) : null;
}

export class ResultSet {
    readonly kinds: Kind[];
    readonly batches: Batch[] = [];
    private starts: number[] = [];
    private readers: Reader[][] = [];
    length = 0;

    constructor(readonly fields: Field[]) {
        this.kinds = fields.map(kindOf);
    }

    push(batch: Batch, limit = Infinity): number {
        const take = Math.min(batch.length, limit - this.length);
        if (take <= 0) return 0;
        const b = take < batch.length ? { ...batch, length: take } : batch;
        this.batches.push(b);
        this.starts.push(this.length);
        this.readers.push(b.fields.map((_, j) => reader(b, j)));
        this.length += take;
        return take;
    }

    private locate(row: number): number {
        let lo = 0, hi = this.starts.length - 1;
        while (lo < hi) {
            const mid = (lo + hi + 1) >> 1;
            if (this.starts[mid] <= row) lo = mid; else hi = mid - 1;
        }
        return lo;
    }

    get(row: number, col: number): Value {
        const b = this.locate(row);
        return this.readers[b][col](row - this.starts[b]);
    }

    text(row: number, col: number): string {
        return text(this.get(row, col), this.kinds[col]);
    }

    bytes(): number {
        let n = 0;
        for (const b of this.batches) for (const c of b.columns)
            n += c.validity.byteLength + c.data.byteLength + (c.offsets?.byteLength ?? 0);
        return n;
    }
}

export function formatBytes(n: number | null | undefined): string {
    if (n === null || n === undefined || !Number.isFinite(n)) return '—';
    if (n < 1024) return n + ' B';
    const units = ['KiB', 'MiB', 'GiB'];
    let v = n / 1024, u = 0;
    while (v >= 1024 && u < units.length - 1) { v /= 1024; u++; }
    return (v >= 100 ? v.toFixed(0) : v >= 10 ? v.toFixed(1) : v.toFixed(2)) + ' ' + units[u];
}

export function formatMs(ms: number | null | undefined): string {
    if (ms === null || ms === undefined || !Number.isFinite(ms)) return '—';
    if (ms < 10) return ms.toFixed(2) + ' ms';
    if (ms < 1000) return ms.toFixed(1) + ' ms';
    return (ms / 1000).toFixed(2) + ' s';
}

export const formatCount = (n: number) => n.toLocaleString('en-US');
