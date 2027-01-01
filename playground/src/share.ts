// Shareable links carry SQL and built-in dataset choices in the URL fragment.
// Fragments never reach a server, and imported data is never included.
export interface Shared {
    sql: string;
    title?: string;
    demo: boolean;
    events: number | null;
}

const b64 = (bytes: Uint8Array) => {
    let s = '';
    for (const b of bytes) s += String.fromCharCode(b);
    return btoa(s).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
};
const unb64 = (s: string) => {
    const bin = atob(s.replace(/-/g, '+').replace(/_/g, '/'));
    return Uint8Array.from(bin, c => c.charCodeAt(0));
};

export function encodeShare(s: Shared): string {
    const p = new URLSearchParams();
    p.set('sql', b64(new TextEncoder().encode(s.sql)));
    if (s.title) p.set('title', s.title);
    const data = [s.demo ? 'demo' : '', s.events ? 'events:' + s.events : ''].filter(Boolean).join(',');
    p.set('data', data || 'none');
    return '#' + p.toString();
}

export function decodeShare(hash: string): Shared | null {
    if (!hash.startsWith('#')) return null;
    const p = new URLSearchParams(hash.slice(1));
    const raw = p.get('sql');
    if (raw === null) return null;
    let sql: string;
    try {
        sql = new TextDecoder('utf-8', { fatal: true }).decode(unb64(raw));
    } catch { return null; }
    if (sql.length > 100000) return null;
    const data = (p.get('data') ?? 'demo').split(',');
    const ev = data.find(d => d.startsWith('events:'));
    const events = ev ? Number(ev.slice(7)) : null;
    return {
        sql,
        title: p.get('title')?.slice(0, 60) || undefined,
        demo: data.includes('demo'),
        events: events && EVENT_SIZES.includes(events) ? events : null,
    };
}

export const EVENT_SIZES = [250000, 1000000, 2000000];
