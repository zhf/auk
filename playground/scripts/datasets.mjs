// Deterministic demo data for the playground. The same seed always produces
// the same bytes, so tests can compute independent expected answers from the
// generated CSV files.
export const SEED = 20260101;

export function prng(seed) {
    let a = seed >>> 0;
    return () => {
        a = (a + 0x6d2b79f5) >>> 0;
        let t = a;
        t = Math.imul(t ^ (t >>> 15), t | 1);
        t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
        return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
}

export function csvField(v) {
    if (v === null || v === undefined) return '';
    const s = String(v);
    return /[",\n\r]/.test(s) || s === '' ? '"' + s.replace(/"/g, '""') + '"' : s;
}

const csv = (header, rows) => header.join(',') + '\n' + rows.map(r => r.map(csvField).join(',')).join('\n') + '\n';
const iso = days => new Date(days * 86400000).toISOString().slice(0, 10);
const day = s => Math.round(Date.parse(s + 'T00:00:00Z') / 86400000);
const cents = c => (c < 0 ? '-' : '') + Math.floor(Math.abs(c) / 100) + '.' + String(Math.abs(c) % 100).padStart(2, '0');

const STORES = [
    ['Tokyo Ginza', '東京', 'Japan', 'APAC', '2019-04-01', 410],
    ['Osaka Umeda', '大阪', 'Japan', 'APAC', '2021-09-15', 280],
    ['Singapore Marina', 'Singapore', 'Singapore', 'APAC', '2018-11-20', 350],
    ['Sydney George St', 'Sydney', 'Australia', 'APAC', '2020-02-10', 300],
    ['Seoul Gangnam', '서울', 'South Korea', 'APAC', '2022-05-02', 260],
    ['Mumbai Bandra', 'Mumbai', 'India', 'APAC', '2023-01-16', 220],
    ['Paris Marais', 'Paris', 'France', 'EMEA', '2017-06-01', 390],
    ['Berlin Mitte', 'Berlin', 'Germany', 'EMEA', '2018-03-12', 340],
    ['München Maxvorstadt', 'München', 'Germany', 'EMEA', '2021-10-04', 240],
    ['Zürich Altstadt', 'Zürich', 'Switzerland', 'EMEA', '2020-08-24', 180],
    ['London Soho', 'London', 'United Kingdom', 'EMEA', '2016-09-09', 450],
    ['Kraków Old Town', 'Kraków', 'Poland', 'EMEA', '2023-04-21', 160],
    ['İstanbul Kadıköy', 'İstanbul', 'Türkiye', 'EMEA', '2022-11-11', 210],
    ['Reykjavík Laugavegur', 'Reykjavík', 'Iceland', 'EMEA', '2024-03-01', 120],
    ['Lagos Victoria Island', 'Lagos', 'Nigeria', 'EMEA', '2024-06-17', 200],
    ['New York SoHo', 'New York', 'United States', 'Americas', '2015-05-05', 480],
    ['San Francisco Mission', 'San Francisco', 'United States', 'Americas', '2017-01-23', 320],
    ['Toronto Queen West', 'Toronto', 'Canada', 'Americas', '2019-07-08', 290],
    ['Montréal Plateau', 'Montréal', 'Canada', 'Americas', '2022-02-14', 190],
    ['Ciudad de México Roma', 'Ciudad de México', 'Mexico', 'Americas', '2021-03-29', 270],
    ['São Paulo Jardins', 'São Paulo', 'Brazil', 'Americas', '2020-10-19', 310],
    ['Buenos Aires Palermo', 'Buenos Aires', 'Argentina', 'Americas', '2023-08-07', 230],
];

// name, category, price cents, cost cents, launched
const PRODUCTS = [
    ['Aurora 14" Laptop', 'Computers', 129900, 91000, '2023-09-12'],
    ['Aurora 16" Laptop Pro', 'Computers', 219900, 152000, '2024-10-01'],
    ['Fjord Mini Desktop', 'Computers', 74900, 51000, '2022-04-18'],
    ['Tern 11" Tablet', 'Computers', 44900, 29800, '2023-03-07'],
    ['Tern 13" Tablet Pro', 'Computers', 89900, 60500, '2024-05-14'],
    ['Puffin Phone', 'Phones', 69900, 45200, '2023-09-20'],
    ['Puffin Phone Max', 'Phones', 109900, 70100, '2024-09-20'],
    ['Puffin Phone Lite', 'Phones', 39900, 27100, '2025-02-28'],
    ['Murre Earbuds', 'Audio', 14900, 6100, '2022-10-26'],
    ['Murre Earbuds Pro', 'Audio', 24900, 10900, '2024-09-09'],
    ['Skua Over-Ear Headphones', 'Audio', 34900, 16400, '2023-06-05'],
    ['Gannet Smart Speaker', 'Audio', 9900, 4300, '2021-11-15'],
    ['Gannet Soundbar', 'Audio', 49900, 26500, '2024-02-01'],
    ['Kittiwake Watch', 'Wearables', 39900, 21800, '2023-09-20'],
    ['Kittiwake Watch Ultra', 'Wearables', 79900, 42100, '2024-09-20'],
    ['Guillemot Fitness Band', 'Wearables', 7900, 3200, '2022-01-10'],
    ['Petrel 27" 4K Monitor', 'Displays', 54900, 37800, '2023-01-30'],
    ['Petrel 32" 6K Monitor', 'Displays', 149900, 101200, '2024-06-10'],
    ['Shearwater Portable Display', 'Displays', 27900, 17600, '2025-04-22'],
    ['Tern Keyboard, Compact', 'Accessories', 9900, 3900, '2022-08-08'],
    ['Tern Keyboard "Full Size"', 'Accessories', 12900, 5200, '2022-08-08'],
    ['Tern Mouse', 'Accessories', 7900, 2800, '2022-08-08'],
    ['Trackpad Pro', 'Accessories', 14900, 6000, '2023-11-02'],
    ['USB-C Cable, 2 m', 'Accessories', 1900, 400, '2021-01-04'],
    ['65 W Charger', 'Accessories', 3900, 1300, '2022-03-21'],
    ['MagSafe-style Power Bank', 'Accessories', 5900, 2300, '2024-01-15'],
    ['Laptop Sleeve — Felt', 'Accessories', 4900, 1500, '2023-02-13'],
    ['Phone Case, Recycled', 'Accessories', 2900, 700, '2023-09-20'],
    ['Cloud Storage 2 TB (1 yr)', 'Services', 11988, 3600, '2021-06-01'],
    ['AppleCare-style Protection', 'Services', 19900, 5900, '2021-06-01'],
    ['Setup & Data Transfer', 'Services', 4900, 2500, '2022-01-03'],
    ['Auk Studio Subscription (1 yr)', 'Software', 29900, 4500, '2024-11-18'],
    ['Plover Photo Editor', 'Software', 7900, 1100, '2023-05-30'],
    ['Plover Video Editor', 'Software', 19900, 2900, '2024-07-09'],
];

const FIRST = ['Emma', 'Liam', 'Sofía', 'Mateo', 'Zoë', 'Noah', 'Chloé', 'Lukas', 'Anaïs', 'Søren',
    'Ingrid', 'Björn', 'Łukasz', 'Zofia', 'Ayşe', 'Mehmet', 'Chidi', 'Amara', 'Priya', 'Arjun',
    'Mei', 'Wei', 'Yuki', 'Haruto', 'Min-jun', 'Seo-yeon', 'Olivia', 'Ethan', 'João', 'Beatriz',
    'Camila', 'Santiago', 'Élodie', 'François', 'Giulia', 'Matteo', 'Freya', 'Aroha', 'Kai', 'Nadia'];
const LAST = ['Müller', 'García', 'Smith', 'Rossi', 'Dubois', 'Nowak', 'Yılmaz', 'Okafor', 'Sharma',
    'Tanaka', 'Kim', 'Chen', 'Silva', 'Fernández', 'Jensen', 'Andersson', "O'Brien", 'Kowalski',
    'Lefèvre', 'Sato', 'Nguyen', 'Haddad', 'Novák', 'Ivanova', 'Martínez', 'Brown', 'Schmidt', 'Costa'];
const NATIVE = ['佐藤 健', '高橋 結衣', '陈静', '王伟', '김민준', '이서연', 'Αλέξανδρος Παππάς', 'Анна Смирнова',
    'محمد العلي', 'Nguyễn Thị Lan', 'Đặng Quốc Bảo', 'Ólafur Jónsson'];
const SEGMENTS = [['Consumer', 0.62], ['Business', 0.26], ['Education', 0.12]];
const CHANNELS = [['store', 0.55], ['online', 0.32], ['mobile', 0.13]];

function pick(rand, weighted) {
    let r = rand();
    for (const [v, w] of weighted) { if ((r -= w) < 0) return v; }
    return weighted[weighted.length - 1][0];
}

export function demo(seed = SEED) {
    const rand = prng(seed);
    const int = (lo, hi) => lo + Math.floor(rand() * (hi - lo + 1));

    const stores = STORES.map((s, i) => [101 + i, s[0], s[1], s[2], s[3], s[4], s[5]]);
    const products = PRODUCTS.map((p, i) => [1001 + i, p[0], p[1], cents(p[2]), cents(p[3]), p[4]]);
    // A small, deliberate gap: an unreleased product has no cost yet.
    products.push([1001 + products.length, 'Razorbill AR Glasses (preview)', 'Wearables', cents(349900), null, '2026-03-01']);

    const customers = [];
    for (let i = 0; i < 1500; i++) {
        const store = stores[Math.floor(Math.pow(rand(), 1.15) * stores.length)];
        const name = rand() < 0.08 ? NATIVE[int(0, NATIVE.length - 1)]
            : FIRST[int(0, FIRST.length - 1)] + ' ' + LAST[int(0, LAST.length - 1)];
        const joined = day('2019-01-01') + int(0, 6 * 365 + 300);
        customers.push([
            50001 + i, name,
            rand() < 0.04 ? null : store[2],     // some customers never gave a city
            store[3],
            pick(rand, SEGMENTS),
            iso(joined),
            rand() < 0.37 ? 'true' : 'false',
        ]);
    }

    // Popularity, seasonality and store size shape the sales lines.
    const weightP = products.map(p => (p[2] === 'Accessories' ? 3.2 : p[2] === 'Services' ? 1.4 : 1) *
        (Number(p[3]) > 1000 ? 0.55 : 1));
    const totalP = weightP.reduce((a, b) => a + b, 0);
    const weightS = stores.map(s => s[6]);
    const totalS = weightS.reduce((a, b) => a + b, 0);
    const choose = (weights, total) => {
        let r = rand() * total;
        for (let i = 0; i < weights.length; i++) if ((r -= weights[i]) < 0) return i;
        return weights.length - 1;
    };
    const start = day('2024-01-01'), end = day('2025-12-31');
    const sales = [];
    let id = 1;
    while (sales.length < 6000) {
        const d = start + int(0, end - start);
        const date = new Date(d * 86400000);
        const month = date.getUTCMonth();
        const season = [0.8, 0.7, 0.85, 0.9, 0.95, 0.9, 0.95, 1.0, 1.1, 1.0, 1.35, 1.9][month];
        if (rand() * 1.9 > season) continue;
        const s = stores[choose(weightS, totalS)];
        if (d < day(s[5])) continue;                       // store not open yet
        const p = products[choose(weightP, totalP)];
        if (d < day(p[5])) continue;                       // product not launched
        const qty = p[2] === 'Accessories' ? int(1, 4) : rand() < 0.88 ? 1 : int(2, 3);
        const discount = month === 10 && date.getUTCDate() >= 24 ? '0.20'
            : rand() < 0.12 ? ['0.05', '0.10', '0.15'][int(0, 2)] : '0.00';
        const channel = pick(rand, CHANNELS);
        const guest = channel === 'store' && rand() < 0.14;
        const customer = guest ? null : customers[int(0, customers.length - 1)][0];
        const seconds = int(9 * 3600, 21 * 3600);
        const ts = new Date(d * 86400000 + seconds * 1000).toISOString().replace('T', ' ').slice(0, 19);
        sales.push([id++, ts, iso(d), s[0], customer, p[0], channel, qty, p[3], discount]);
    }
    sales.sort((a, b) => a[1] < b[1] ? -1 : a[1] > b[1] ? 1 : a[0] - b[0]);
    sales.forEach((r, i) => { r[0] = 900001 + i; });

    return {
        stores: {
            description: 'Retail locations across three regions',
            types: ['bigint', 'text', 'text', 'text', 'text', 'date', 'integer'],
            csv: csv(['store_id', 'name', 'city', 'country', 'region', 'opened', 'sqm'],
                stores.map(s => s.slice(0, 7))),
        },
        products: {
            description: 'Catalog with exact DECIMAL prices and costs',
            types: ['bigint', 'text', 'text', 'decimal(10,2)', 'decimal(10,2)', 'date'],
            csv: csv(['product_id', 'name', 'category', 'price', 'cost', 'launched'], products),
        },
        customers: {
            description: 'Customers with UTF-8 names and optional cities',
            types: ['bigint', 'text', 'text', 'text', 'text', 'date', 'boolean'],
            csv: csv(['customer_id', 'name', 'city', 'country', 'segment', 'joined', 'member'], customers),
        },
        sales: {
            description: 'Order lines from 2024 and 2025. Guest checkouts have no customer.',
            types: ['bigint', 'timestamp', 'date', 'bigint', 'bigint', 'bigint', 'text', 'integer',
                'decimal(10,2)', 'decimal(3,2)'],
            csv: csv(['sale_id', 'sold_at', 'sale_date', 'store_id', 'customer_id', 'product_id', 'channel',
                'quantity', 'unit_price', 'discount'], sales),
        },
    };
}
