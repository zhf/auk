// Independent answers for the bundled examples. They parse the generated CSV
// files and compute each result with plain JavaScript and BigInt fixed-point
// arithmetic. Nothing here calls Auk.
import { demo } from '../scripts/datasets.mjs';
import { eventRows } from '../src/gen/events';

export type Cell = string | number | null;   // number = DOUBLE compared with tolerance
export type Rows = Cell[][];

function parseCsv(text: string): (string | null)[][] {
    const out: (string | null)[][] = [];
    let row: (string | null)[] = [], field = '', quoted = false, i = 0, wasQuoted = false;
    while (i < text.length) {
        const c = text[i];
        if (quoted) {
            if (c === '"') { if (text[i + 1] === '"') { field += '"'; i += 2; continue; } quoted = false; i++; continue; }
            field += c; i++; continue;
        }
        if (c === '"') { quoted = true; wasQuoted = true; i++; continue; }
        if (c === ',' || c === '\n') {
            row.push(field === '' && !wasQuoted ? null : field);
            field = ''; wasQuoted = false; i++;
            if (c === '\n') { out.push(row); row = []; }
            continue;
        }
        field += c; i++;
    }
    return out;
}

function table(csv: string) {
    const [header, ...rows] = parseCsv(csv);
    return rows.map(r => Object.fromEntries(header.map((h, i) => [h!, r[i]])) as Record<string, string | null>);
}

// Fixed-point helpers: a decimal string with `scale` places as a BigInt.
const fx = (s: string, scale: number) => {
    const neg = s.startsWith('-');
    const [i, f = ''] = s.replace('-', '').split('.');
    const v = BigInt(i + f.padEnd(scale, '0').slice(0, scale));
    return neg ? -v : v;
};
const show = (v: bigint, scale: number) => {
    const neg = v < 0n;
    const d = String(neg ? -v : v).padStart(scale + 1, '0');
    return (neg ? '-' : '') + (scale ? d.slice(0, -scale) + '.' + d.slice(-scale) : d);
};
const cmp = (a: string | number | bigint, b: string | number | bigint) => a < b ? -1 : a > b ? 1 : 0;

const data = demo();
const sales = table(data.sales.csv);
const stores = new Map(table(data.stores.csv).map(s => [s.store_id!, s]));
const productList = table(data.products.csv);
const products = new Map(productList.map(p => [p.product_id!, p]));
const customers = new Map(table(data.customers.csv).map(c => [c.customer_id!, c]));

const qty = (s: Record<string, string | null>) => BigInt(s.quantity!);
const gross = (s: Record<string, string | null>) => qty(s) * fx(s.unit_price!, 2);                       // scale 2
const net = (s: Record<string, string | null>) => qty(s) * fx(s.unit_price!, 2) * (100n - fx(s.discount!, 2)); // scale 4

function group<T>(items: T[], key: (t: T) => string) {
    const m = new Map<string, T[]>();
    for (const it of items) { const k = key(it); (m.get(k) ?? m.set(k, []).get(k)!).push(it); }
    return m;
}
const sum = (xs: bigint[]) => xs.reduce((a, b) => a + b, 0n);
const avg = (xs: number[]) => xs.reduce((a, b) => a + b, 0) / xs.length;

export const expected: Record<string, () => Rows> = {
    'city-revenue': () => {
        const g = group(sales.filter(s => s.sale_date! >= '2025-01-01'), s => s.store_id!);
        const rows = [...g].map(([id, list]) => ({ city: stores.get(id)!.city!, country: stores.get(id)!.country!,
            n: list.length, units: sum(list.map(qty)), net: sum(list.map(net)) }));
        // Several stores could share a city; merge by city and country.
        const merged = new Map<string, typeof rows[0]>();
        for (const r of rows) {
            const k = r.city + '\u0000' + r.country, m = merged.get(k);
            if (m) { m.n += r.n; m.units += r.units; m.net += r.net; } else merged.set(k, { ...r });
        }
        return [...merged.values()].sort((a, b) => cmp(b.net, a.net)).slice(0, 10)
            .map(r => [r.city, r.country, String(r.n), String(r.units), show(r.net, 4)]);
    },
    'largest-orders': () => sales.filter(s => s.channel === 'online' && qty(s) >= 2n)
        .sort((a, b) => cmp(gross(b), gross(a)) || cmp(BigInt(a.sale_id!), BigInt(b.sale_id!))).slice(0, 20)
        .map(s => [s.sale_id, s.sold_at, s.quantity, s.unit_price, show(gross(s), 2)]),
    'category-summary': () => [...group(sales, s => products.get(s.product_id!)!.category!)]
        .map(([cat, list]) => ({ cat, n: list.length, units: sum(list.map(qty)), gross: sum(list.map(gross)),
            avg: avg(list.map(s => Number(s.unit_price))) }))
        .sort((a, b) => cmp(b.gross, a.gross))
        .map(r => [r.cat, String(r.n), String(r.units), show(r.gross, 2), r.avg]),
    'monthly-running': () => {
        const months = [...group(sales, s => s.sale_date!.slice(0, 7))].map(([m, list]) => [m, sum(list.map(gross))] as const)
            .sort((a, b) => cmp(a[0], b[0]));
        let run = 0n;
        return months.map(([m, rev], i) => { run += rev; return [m, show(rev, 2), show(run, 2), i ? show(months[i - 1][1], 2) : null]; });
    },
    'top-products': () => {
        const units = [...group(sales, s => s.product_id!)].map(([id, list]) => ({
            cat: products.get(id)!.category!, name: products.get(id)!.name!, units: sum(list.map(qty)) }));
        const out: Rows = [];
        for (const [cat, list] of [...group(units, u => u.cat)].sort((a, b) => cmp(a[0], b[0]))) {
            const sorted = [...list].sort((a, b) => cmp(b.units, a.units));
            const ranked = sorted.map(u => ({ ...u, rank: 1 + sorted.filter(v => v.units > u.units).length }));
            ranked.filter(u => u.rank <= 2).sort((a, b) => a.rank - b.rank || cmp(a.name, b.name))
                .forEach(u => out.push([cat, u.name, String(u.units), String(u.rank)]));
        }
        return out;
    },
    'year-over-year': () => [...group(sales, s => s.sale_date!.slice(5, 7))].sort((a, b) => cmp(a[0], b[0]))
        .map(([m, list]) => [m, String(list.filter(s => s.sale_date!.startsWith('2024')).length),
            String(list.filter(s => s.sale_date!.startsWith('2025')).length)]),
    'holiday-window': () => [...group(sales.filter(s => s.sale_date! >= '2025-11-24' && s.sale_date! <= '2025-11-30' &&
        s.sold_at! < '2025-12-01 00:00:00'), s => s.sale_date!)].sort((a, b) => cmp(a[0], b[0]))
        .map(([d, list]) => [d, String(list.length), show(sum(list.map(net)), 4)]),
    'distinct-reach': () => [...group(sales, s => stores.get(s.store_id!)!.country!)]
        .map(([c, list]) => ({ c, n: list.length, cust: new Set(list.map(s => s.customer_id).filter(x => x !== null)).size,
            prod: new Set(list.map(s => s.product_id)).size }))
        .sort((a, b) => b.cust - a.cust || cmp(a.c, b.c))
        .map(r => [r.c, String(r.n), String(r.cust), String(r.prod)]),
    'price-tiers': () => [...productList].sort((a, b) => cmp(fx(b.price!, 2), fx(a.price!, 2)) || cmp(a.name!, b.name!))
        .map(p => {
            const price = fx(p.price!, 2);
            const tier = price >= 100000n ? 'premium' : price >= 10000n ? 'core' : 'accessory';
            return [p.name, p.price, tier, p.cost ?? '0.00', p.cost === null ? null : show(price - fx(p.cost, 2), 2)];
        }),
    'segments': () => {
        const joined = sales.filter(s => s.customer_id !== null && customers.has(s.customer_id));
        return [...group(joined, s => { const c = customers.get(s.customer_id!)!; return c.segment + '|' + c.member; })]
            .map(([k, list]) => { const [seg, member] = k.split('|'); return { seg, member, list }; })
            .sort((a, b) => cmp(a.seg, b.seg) || cmp(a.member === 'true' ? 1 : 0, b.member === 'true' ? 1 : 0))
            .map(({ seg, member, list }) => [seg, member, String(new Set(list.map(s => s.customer_id)).size), String(list.length),
                avg(list.map(s => Number(s.quantity)))]);
    },
    'never-sold': () => {
        const sold = new Set(sales.map(s => s.product_id));
        return productList.filter(p => !sold.has(p.product_id)).sort((a, b) => cmp(BigInt(a.product_id!), BigInt(b.product_id!)))
            .map(p => [p.product_id, p.name, p.launched]);
    },
    'guests': () => [...group(sales, s => s.channel!)]
        .map(([ch, list]) => { const w = list.filter(s => s.customer_id !== null).length; return [ch, list.length, w] as const; })
        .sort((a, b) => b[1] - a[1]).map(([ch, n, w]) => [ch, String(n), String(w), String(n - w)]),
    'exact': () => [[String(2n ** 63n - 1n + 1n - 5n), String(2n ** 63n - 1n), '0.3', 0.1 + 0.2]],
};

// Events table answers, generated with the same deterministic generator.
export function eventsExpected(count: number) {
    const byDevice = new Map<string, { n: number; p: number; rev: bigint; lat: number }>();
    let rangeN = 0, rangeRev = 0n;
    const byCountry = new Map<string, { users: Set<string>; rev: bigint }>();
    for (const line of eventRows(count)) {
        const [id, user, , type, country, device, amount, latency] = line.split(',');
        const d = byDevice.get(device) ?? byDevice.set(device, { n: 0, p: 0, rev: 0n, lat: 0 }).get(device)!;
        d.n++; d.lat += Number(latency);
        if (type === 'purchase') d.p++;
        if (amount) d.rev += fx(amount, 2);
        const n = Number(id);
        if (n >= 200000 && n < 210000) { rangeN++; if (amount) rangeRev += fx(amount, 2); }
        if (type === 'purchase') {
            const c = byCountry.get(country) ?? byCountry.set(country, { users: new Set(), rev: 0n }).get(country)!;
            c.users.add(user); c.rev += fx(amount, 2);
        }
    }
    return {
        'events-pruning': [[String(rangeN), rangeN ? show(rangeRev, 2) : null]] as Rows,
        'events-funnel': [...byDevice].sort((a, b) => b[1].n - a[1].n)
            .map(([dev, d]) => [dev, String(d.n), String(d.p), show(d.rev, 2), d.lat / d.n]) as Rows,
        'events-top': [...byCountry].sort((a, b) => cmp(b[1].rev, a[1].rev)).slice(0, 10)
            .map(([c, v]) => [c, String(v.users.size), show(v.rev, 2)]) as Rows,
    };
}

export function same(actual: (string | null)[][], want: Rows): string | null {
    if (actual.length !== want.length) return `row count ${actual.length}, expected ${want.length}`;
    for (let r = 0; r < want.length; r++) {
        if (actual[r].length !== want[r].length) return `row ${r + 1}: ${actual[r].length} columns, expected ${want[r].length}`;
        for (let c = 0; c < want[r].length; c++) {
            const a = actual[r][c], w = want[r][c];
            if (typeof w === 'number') {
                if (a === null || Math.abs(Number(a) - w) > 1e-9 * Math.max(1, Math.abs(w)))
                    return `row ${r + 1}, column ${c + 1}: ${a}, expected ≈${w}`;
            } else if (a !== w) return `row ${r + 1}, column ${c + 1}: ${JSON.stringify(a)}, expected ${JSON.stringify(w)}`;
        }
    }
    return null;
}
