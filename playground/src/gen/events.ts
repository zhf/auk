// Deterministic synthetic clickstream for performance exploration. The page
// generates it locally in a worker, so it costs no network transfer.
export const EVENT_TYPES = ['page_view', 'search', 'add_to_cart', 'checkout', 'purchase'] as const;
export const DEVICES = ['desktop', 'mobile', 'tablet'] as const;
export const COUNTRIES = ['US', 'JP', 'DE', 'GB', 'FR', 'BR', 'IN', 'CA', 'AU', 'KR', 'MX', 'SG', 'CH', 'PL', 'NG', 'TR'] as const;
export const EVENTS_HEADER = 'event_id,user_id,event_time,event_type,country,device,amount,latency_ms';
export const EVENTS_TYPES = ['bigint', 'bigint', 'timestamp', 'text', 'text', 'text', 'decimal(12,2)', 'integer'];

export function* eventRows(count: number, seed = 7): Generator<string> {
    let a = seed >>> 0;
    const rand = () => {
        a = (a + 0x6d2b79f5) >>> 0;
        let t = a;
        t = Math.imul(t ^ (t >>> 15), t | 1);
        t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
        return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
    const start = Date.UTC(2025, 0, 1) / 1000;
    const span = 365 * 86400;
    const pad = (n: number) => (n < 10 ? '0' : '') + n;
    for (let i = 1; i <= count; i++) {
        const t = new Date((start + Math.floor((i - 1) / count * span) + Math.floor(rand() * 60)) * 1000);
        const r = rand();
        const type = r < 0.62 ? 0 : r < 0.80 ? 1 : r < 0.91 ? 2 : r < 0.96 ? 3 : 4;
        const country = COUNTRIES[Math.floor(Math.pow(rand(), 1.6) * COUNTRIES.length)];
        const d = rand();
        const device = d < 0.48 ? 'mobile' : d < 0.9 ? 'desktop' : 'tablet';
        const user = 1 + Math.floor(rand() * Math.max(1000, count / 20));
        const amount = type === 4 ? (5 + Math.floor(rand() * 49500) / 100).toFixed(2) : '';
        const latency = 20 + Math.floor(rand() * rand() * 900) + (device === 'mobile' ? 35 : 0);
        const ts = `${t.getUTCFullYear()}-${pad(t.getUTCMonth() + 1)}-${pad(t.getUTCDate())} ` +
            `${pad(t.getUTCHours())}:${pad(t.getUTCMinutes())}:${pad(t.getUTCSeconds())}`;
        yield `${i},${user},${ts},${EVENT_TYPES[type]},${country},${device},${amount},${latency}`;
    }
}
