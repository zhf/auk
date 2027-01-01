// Application actions. Components call these; the engine stays the single
// owner of the worker, and signals describe what the UI should show.
import { signal, batch } from '@preact/signals';
import type { Value } from 'aukdb-wasm';
import { Engine, Cancelled, MAX_TABLES, type RunResult, type Source } from './engine';
import { settings, saved, tabs, activeTab, addTab, updateTab, record, isFirstVisit, uid, type SavedTable } from './store';
import { DEMO_TABLES, EXAMPLES, type Example } from './examples';
import { decodeShare, encodeShare } from './share';
import { byteToIndex, errorRange, lineCol, placeholders, quoteIdent, statementAt } from './sql';
import { EVENTS_TYPES } from './gen/events';
import { csvCell, formatCount, json, type ResultSet } from './values';

export const BASE = import.meta.env.BASE_URL;

export interface ErrorInfo {
    message: string;
    category?: string;
    code?: number;
    detail?: string;
    hint?: string;
    from?: number;
    to?: number;
    line?: number;
    col?: number;
}

export interface RunState {
    status: 'running' | 'done' | 'error' | 'cancelled';
    sql: string;
    from: number;
    result?: RunResult;
    error?: ErrorInfo;
    rows?: number;
    started: number;
}

export type EngineStatus = 'loading' | 'ready' | 'busy' | 'restarting' | 'error';

export const isolated = typeof crossOriginIsolated !== 'undefined' && crossOriginIsolated;
export const status = signal<EngineStatus>('loading');
export const statusText = signal('Loading Auk-Wasm');
export const fatal = signal<string | null>(null);
export const tables = signal<Source[]>([]);
export const runs = signal<Record<string, RunState>>({});
export const toasts = signal<{ id: string; text: string; kind: 'info' | 'error' | 'ok' }[]>([]);
export const demoLoaded = signal(false);
export const eventsState = signal<{ rows: number; progress: number; phase: string } | null>(null);
export const version = signal('');
export const metrics = signal<{ ready?: number; firstResult?: number; dataLoad?: number }>({});
export const pendingInsert = signal<{ text: string; id: number } | null>(null);
export const focusTable = signal<string | null>(null);

const s0 = settings.value;
export const engine = new Engine(BASE, {
    threads: isolated ? s0.threads : 1,
    scratch: s0.scratch,
    cacheBytes: s0.cacheBytes,
});
engine.onChange = () => {
    tables.value = [...engine.sources.values()].map(s => ({ ...s }));
    if (status.value !== 'loading' && status.value !== 'error')
        status.value = engine.restarting ? 'restarting' : engine.busy ? 'busy' : 'ready';
};

export function toast(text: string, kind: 'info' | 'error' | 'ok' = 'info') {
    const id = uid();
    toasts.value = [...toasts.value, { id, text, kind }];
    setTimeout(() => { toasts.value = toasts.value.filter(t => t.id !== id); }, kind === 'error' ? 7000 : 3500);
}

const t0 = performance.now();

function describe(err: unknown, sql?: string, from = 0): ErrorInfo {
    const e = err as { message?: string; category?: string; code?: number; offset?: number; row?: number; field?: number };
    const info: ErrorInfo = { message: e?.message ?? String(err), category: e?.category, code: e?.code };
    if (e?.row) info.detail = `CSV row ${e.row}${e.field ? `, field ${e.field}` : ''}`;
    const positional = /Parser|Binder|Conversion/.test(e?.category ?? '');
    if (sql && typeof e?.offset === 'number' && (e.offset > 0 || positional)) {
        const index = byteToIndex(sql, e.offset);
        const r = errorRange(sql, index);
        const lc = lineCol(sql, r.from);
        Object.assign(info, { from: from + r.from, to: from + r.to, line: lc.line, col: lc.col });
    }
    if (/unsupported function/.test(info.message))
        info.hint = 'Auk-Wasm uses the native catalog dialect. Supported functions include COUNT, SUM, AVG, MIN, MAX, ' +
            'COALESCE, ABS, substr, YEAR and window functions. See the docs for the full list.';
    else if (/expected YEAR FROM/.test(info.message))
        info.hint = 'EXTRACT supports YEAR. For months, use substr(CAST(d AS VARCHAR), 6, 2).';
    else if (/unknown table/.test(info.message))
        info.hint = 'Tables in this session: ' + (tables.value.map(t => t.name).join(', ') || 'none');
    else if (/invalid operand/.test(info.message))
        info.hint = 'Operands need compatible types. Compare dates with DATE \'YYYY-MM-DD\' literals and cast explicitly.';
    else if (/resource limit/.test(info.message) && !e?.row)
        info.hint = 'The query exceeded the memory budget. Raise it or enable spilling in Settings.';
    else if (e?.row && /input error/.test(info.message))
        info.hint = 'A value does not match the declared column type. Check the type for this field.';
    return info;
}

function setRun(id: string, state: RunState | null) {
    const next = { ...runs.value };
    if (state) next[id] = state; else delete next[id];
    runs.value = next;
}

// ---- Startup -------------------------------------------------------------

async function fetchDemo() {
    const tStart = performance.now();
    const manifest = await (await fetch(BASE + 'data/demo.json')).json() as {
        version: string; tables: { name: string; file: string; types: string[]; description: string; bytes: number }[];
    };
    const files = await Promise.all(manifest.tables.map(async t => {
        const res = await fetch(BASE + 'data/' + t.file);
        if (!res.ok) throw new Error(`Cannot load ${t.file}: HTTP ${res.status}`);
        return { ...t, text: await res.text() };
    }));
    return { files, ms: performance.now() - tStart };
}

export async function loadDemo(demo?: Awaited<ReturnType<typeof fetchDemo>>) {
    const { files, ms } = demo ?? await fetchDemo();
    for (const f of files) {
        if (engine.sources.has(f.name)) continue;
        await engine.add({ name: f.name, kind: 'csv', origin: 'demo', input: f.text, types: f.types,
            description: f.description, persisted: false, bytes: f.bytes }, { cache: settings.value.autoCache });
    }
    demoLoaded.value = true;
    metrics.value = { ...metrics.value, dataLoad: ms };
}

export async function boot() {
    const shared = decodeShare(location.hash);
    try {
        statusText.value = 'Starting the Auk worker';
        const demo = shared && !shared.demo ? null : fetchDemo();
        await engine.start();
        metrics.value = { ready: performance.now() - t0 };
        performance.mark('auk-ready');
        try {
            const v = await (await fetch(BASE + 'data/demo.json')).json();
            version.value = v.version;
        } catch { /* optional */ }
        status.value = 'ready';
        if (demo) {
            statusText.value = 'Loading demo tables';
            await loadDemo(await demo);
        }
        statusText.value = '';
        if (shared) {
            history.replaceState(null, '', location.pathname + location.search);
            const tab = addTab(shared.sql, shared.title ?? 'Shared query');
            if (shared.events) await generateEvents(shared.events);
            await run(tab.id);
        } else if (isFirstVisit) {
            await run(activeTab.value);
        }
        performance.mark('auk-first-result');
    } catch (err) {
        status.value = 'error';
        fatal.value = (err as Error).message ?? String(err);
    }
}

// ---- Execution -----------------------------------------------------------

const active = new Map<string, () => void>();

export function parseParam(type: string, value: string, isNull?: boolean): Value {
    if (isNull) return null;
    const t = type.toLowerCase();
    if (t === 'bigint' || t === 'integer' || t === 'hugeint') {
        if (!/^-?\d+$/.test(value.trim())) throw new Error(`"${value}" is not an integer`);
        return BigInt(value.trim());
    }
    if (t === 'double') {
        const n = Number(value);
        if (!Number.isFinite(n) || value.trim() === '') throw new Error(`"${value}" is not a finite number`);
        return n;
    }
    if (t === 'boolean') {
        if (!/^(true|false)$/i.test(value.trim())) throw new Error('Use true or false');
        return value.trim().toLowerCase() === 'true';
    }
    return value;
}

export async function run(tabId: string, range?: { from: number; text: string }) {
    const tab = tabs.value.find(t => t.id === tabId);
    if (!tab) return;
    if (active.has(tabId)) return;
    const target = range ?? (() => {
        const s = statementAt(tab.sql, tab.sql.length);
        return s ? { from: s.start, text: s.text } : null;
    })();
    if (!target || !target.text.trim()) {
        setRun(tabId, { status: 'error', sql: '', from: 0, started: Date.now(), error: { message: 'Nothing to run. Write a SELECT statement first.' } });
        return;
    }
    const sql = target.text;
    const n = placeholders(sql);
    let params: { types: string[]; values: Value[] } | null = null;
    try {
        if (n) {
            const list = tab.params ?? [];
            if (list.length < n) throw new Error(`The statement has ${n} placeholder${n > 1 ? 's' : ''}. Fill in the parameters above the results.`);
            params = { types: list.slice(0, n).map(p => p.type), values: list.slice(0, n).map(p => parseParam(p.type, p.value, p.isNull)) };
        }
    } catch (err) {
        setRun(tabId, { status: 'error', sql, from: target.from, started: Date.now(), error: { message: (err as Error).message, category: 'Parameter' } });
        return;
    }
    const s = settings.value;
    const started = Date.now();
    setRun(tabId, { status: 'running', sql, from: target.from, started, rows: 0 });
    let lastPaint = 0;
    const job = engine.run(sql, params, { maxBytes: s.maxBytes, prune: s.prune, spill: s.spill }, s.previewLimit, set => {
        const now = performance.now();
        if (now - lastPaint > 120) {
            lastPaint = now;
            const cur = runs.value[tabId];
            if (cur?.status === 'running') setRun(tabId, { ...cur, rows: set.length });
        }
    });
    active.set(tabId, job.cancel);
    try {
        const result = await job.promise;
        setRun(tabId, { status: 'done', sql, from: target.from, started, result });
        record({ sql, ms: result.timing.total, rows: result.set.length });
        if (!metrics.value.firstResult) metrics.value = { ...metrics.value, firstResult: performance.now() - t0 };
    } catch (err) {
        if (err instanceof Cancelled) {
            setRun(tabId, { status: 'cancelled', sql, from: target.from, started });
        } else {
            const error = describe(err, sql, target.from);
            setRun(tabId, { status: 'error', sql, from: target.from, started, error });
            record({ sql, ms: null, rows: null, error: error.message });
        }
    } finally {
        active.delete(tabId);
    }
}

export function cancel(tabId: string) {
    active.get(tabId)?.();
}

export function isRunning(tabId: string) {
    return runs.value[tabId]?.status === 'running';
}

export async function explain(tabId: string): Promise<string[]> {
    const state = runs.value[tabId];
    const tab = tabs.value.find(t => t.id === tabId);
    if (!state?.sql) return [];
    const n = placeholders(state.sql);
    const types = (tab?.params ?? []).slice(0, n).map(p => p.type);
    return engine.explain(state.sql, types);
}

// ---- Tables --------------------------------------------------------------

export function insertText(text: string) {
    pendingInsert.value = { text, id: Math.random() };
}

export function openQuery(sql: string, title?: string, runNow = true) {
    const tab = addTab(sql, title);
    if (runNow) void run(tab.id);
    return tab;
}

export function selectFrom(name: string) {
    const s = engine.sources.get(name);
    const cols = s?.fields.length ? s.fields.map(f => quoteIdent(f.name)).join(',\n       ') : '*';
    return `SELECT ${cols}\nFROM ${quoteIdent(name)}\nLIMIT 100;\n`;
}

export function preview(name: string) {
    openQuery(`SELECT * FROM ${quoteIdent(name)} LIMIT 100;\n`, name);
}

export async function dropTable(name: string) {
    try {
        await engine.drop(name);
        toast(`Removed ${name} from this session`);
    } catch (err) { toast(describe(err).message, 'error'); }
}

export async function cacheTable(name: string) {
    try {
        await engine.cache(name);
        toast(`Cached ${name} in resident columns`, 'ok');
    } catch (err) {
        toast(`Cannot cache ${name}: ${describe(err).message}${describe(err).detail ? ' (' + describe(err).detail + ')' : ''}`, 'error');
    }
}

export async function saveTable(name: string) {
    const s = engine.sources.get(name);
    if (!s) return;
    if (s.kind === 'url') { toast('Remote URL tables cannot be saved. Their data stays on the server.', 'error'); return; }
    try {
        await engine.save(name);
        const meta: SavedTable = { name, kind: s.kind === 'parquet' || s.savedKind === 'parquet' ? 'parquet' : 'csv',
            types: s.types, bytes: s.bytes, rows: s.rows, fields: s.fields, savedAt: Date.now() };
        saved.value = [...saved.value.filter(x => x.name !== name), meta];
        toast(`Saved ${name} in this browser's private storage`, 'ok');
    } catch (err) { toast(`Cannot save ${name}: ${describe(err).message}`, 'error'); }
}

export async function restoreSaved(name: string) {
    const meta = saved.value.find(x => x.name === name);
    if (!meta) return;
    if (engine.sources.has(name)) { toast(`${name} is already loaded`); return; }
    try {
        await engine.add({ name, kind: 'saved', origin: 'saved', savedKind: meta.kind, types: meta.types,
            persisted: true, bytes: meta.bytes }, { cache: settings.value.autoCache });
        toast(`Restored ${name} from browser storage`, 'ok');
    } catch (err) {
        const e = describe(err);
        toast(`Cannot restore ${name}: ${e.message}`, 'error');
    }
}

export async function removeSaved(name: string) {
    try {
        // removeSaved needs a running worker but not a registration.
        await engine.removeSaved(name);
    } catch (err) {
        if (!/NotFound|not found|could not be found/i.test(String((err as Error).message ?? err)))
            toast(`Cannot delete ${name}: ${describe(err).message}`, 'error');
    }
    saved.value = saved.value.filter(x => x.name !== name);
}

export interface ImportRequest {
    name: string;
    kind: 'csv' | 'parquet' | 'url';
    input?: Blob | string;
    url?: string;
    types?: string[];
    cache: boolean;
    persist: boolean;
    bytes: number | null;
}

export async function importTable(req: ImportRequest, progress: (s: string) => void): Promise<Source> {
    const s = await engine.add({ name: req.name, kind: req.kind, origin: 'import', input: req.input, url: req.url,
        types: req.types, persisted: false, bytes: req.bytes }, { cache: req.cache, count: req.kind !== 'url' }, progress);
    if (req.persist && req.kind !== 'url') {
        progress('Saving in browser storage');
        await saveTable(req.name);
    }
    return s;
}

export const errorInfo = describe;

// ---- Generated events ----------------------------------------------------

let generator: Worker | null = null;

export async function generateEvents(rows: number) {
    if (eventsState.value) return;
    if (engine.sources.has('events')) await engine.drop('events');
    eventsState.value = { rows, progress: 0, phase: 'Generating' };
    const t = performance.now();
    try {
        const blob = await new Promise<Blob>((resolve, reject) => {
            const parts: BlobPart[] = [];
            generator = new Worker(new URL('./gen/worker.ts', import.meta.url), { type: 'module' });
            generator.onmessage = ({ data }) => {
                if (data.chunk) {
                    parts.push(data.chunk);
                    eventsState.value = { rows, progress: data.done / rows, phase: 'Generating' };
                }
                if (data.finished) resolve(new Blob(parts, { type: 'text/csv' }));
            };
            generator.onerror = e => reject(new Error(e.message || 'Generator failed'));
            generator.postMessage({ rows });
        }).finally(() => { generator?.terminate(); generator = null; });
        const genMs = performance.now() - t;
        eventsState.value = { rows, progress: 1, phase: 'Registering' };
        await engine.add({ name: 'events', kind: 'csv', origin: 'generated', input: blob, types: EVENTS_TYPES,
            description: `${formatCount(rows)} synthetic clickstream events generated in this browser`,
            persisted: false, bytes: blob.size }, { cache: true, count: true },
            step => { eventsState.value = { rows, progress: 1, phase: step }; });
        const total = performance.now() - t;
        toast(`Generated ${formatCount(rows)} events (${(blob.size / 1048576).toFixed(0)} MiB CSV) in ${(genMs / 1000).toFixed(1)} s, cached in ${((total - genMs) / 1000).toFixed(1)} s`, 'ok');
    } catch (err) {
        toast(`Cannot create events: ${describe(err).message}`, 'error');
    } finally {
        eventsState.value = null;
    }
}

// ---- Settings, sharing and storage --------------------------------------

export async function applyEngineSettings() {
    const s = settings.value;
    const want = { threads: (isolated ? s.threads : 1) as 1 | 2 | 3 | 4, scratch: s.scratch, cacheBytes: s.cacheBytes };
    const o = engine.options;
    if (o.threads === want.threads && o.scratch === want.scratch && o.cacheBytes === want.cacheBytes) return;
    status.value = 'restarting';
    statusText.value = 'Restarting the worker';
    try {
        const failed = await engine.restart(want);
        status.value = 'ready';
        statusText.value = '';
        toast(`Engine restarted: ${want.threads} thread${want.threads > 1 ? 's' : ''}, ${want.scratch} scratch` +
            (failed.length ? `. Could not restore ${failed.join(', ')}` : ''), failed.length ? 'error' : 'ok');
    } catch (err) {
        status.value = 'error';
        fatal.value = describe(err).message;
    }
}

export function shareLink(tabId: string): string {
    const tab = tabs.value.find(t => t.id === tabId)!;
    const ev = engine.sources.get('events');
    const hash = encodeShare({
        sql: tab.sql, title: tab.title,
        demo: DEMO_TABLES.some(t => engine.sources.has(t)) || !engine.sources.size,
        events: ev?.origin === 'generated' ? ev.rows : null,
    });
    return location.origin + location.pathname + hash;
}

export function privateTables(sql: string): string[] {
    const lower = sql.toLowerCase();
    return tables.value.filter(t => t.origin === 'import' || t.origin === 'saved')
        .map(t => t.name).filter(n => new RegExp('\\b' + n.toLowerCase().replace(/[^a-z0-9_]/g, '') + '\\b').test(lower));
}

export function openExample(ex: Example) {
    const existing = tabs.value.find(t => t.title === ex.title && t.sql === ex.sql);
    if (existing) {
        activeTab.value = existing.id;
        if (!runs.value[existing.id]) void run(existing.id);
        return;
    }
    const missing = ex.needs.filter(n => !engine.sources.has(n));
    const tab = addTab(ex.sql, ex.title);
    if (missing.length) {
        setRun(tab.id, { status: 'error', sql: ex.sql, from: 0, started: Date.now(), error: {
            message: `This example needs ${missing.join(', ')}.`,
            hint: missing.includes('events') ? 'Generate the events dataset in the sidebar first.' : 'Reload the demo dataset from the sidebar.' } });
        return;
    }
    void run(tab.id);
}

export { EXAMPLES, MAX_TABLES };

// ---- Export ----------------------------------------------------------------

function download(blob: Blob, name: string) {
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = name;
    document.body.append(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 30000);
}

function csvChunk(set: ResultSet, header: boolean): string {
    const lines: string[] = [];
    if (header) lines.push(set.fields.map(f => csvCell(f.name, 'text')).join(','));
    for (let r = 0; r < set.length; r++) {
        const row: string[] = [];
        for (let c = 0; c < set.fields.length; c++) row.push(csvCell(set.get(r, c), set.kinds[c]));
        lines.push(row.join(','));
    }
    return lines.join('\n') + '\n';
}

function jsonRows(set: ResultSet): string[] {
    const out: string[] = [];
    for (let r = 0; r < set.length; r++) {
        const row: unknown[] = [];
        for (let c = 0; c < set.fields.length; c++) row.push(json(set.get(r, c), set.kinds[c]));
        out.push(JSON.stringify(row));
    }
    return out;
}

export async function exportResult(tabId: string, format: 'csv' | 'json') {
    const state = runs.value[tabId];
    const result = state?.result;
    if (!result) return;
    const tab = tabs.value.find(t => t.id === tabId);
    const name = (tab?.title ?? 'result').toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/^-|-$/g, '') || 'result';
    const parts: BlobPart[] = [];
    const header = (fields: { name: string; type: string }[]) =>
        '{"format":"aukdb-playground/result-v1","fields":' + JSON.stringify(fields.map(f => ({ name: f.name, type: f.type }))) + ',\n"rows":[\n';
    let rows = 0;
    if (!result.truncated) {
        if (format === 'csv') parts.push(csvChunk(result.set, true));
        else {
            const lines = jsonRows(result.set);
            parts.push(header(result.fields), lines.join(',\n'), '\n]}\n');
        }
        rows = result.set.length;
    } else {
        // Re-execute and stream every batch into Blob parts.
        toast('Exporting the complete result. This re-runs the query.');
        const s = settings.value;
        let first = true;
        const n = placeholders(state.sql);
        const params = n ? { types: (tab?.params ?? []).slice(0, n).map(p => p.type),
            values: (tab?.params ?? []).slice(0, n).map(p => parseParam(p.type, p.value, p.isNull)) } : null;
        if (format === 'json') parts.push(header(result.fields));
        const job = engine.export(state.sql, params, { maxBytes: s.maxBytes, prune: s.prune, spill: s.spill }, (_b, set) => {
            if (format === 'csv') parts.push(csvChunk(set, first));
            else {
                const lines = jsonRows(set);
                if (lines.length) parts.push((first ? '' : ',\n') + lines.join(',\n'));
            }
            first = false;
        });
        try {
            rows = await job.promise;
        } catch (err) {
            toast(`Export failed: ${describe(err).message}`, 'error');
            return;
        }
        if (format === 'json') parts.push('\n]}\n');
    }
    download(new Blob(parts, { type: format === 'csv' ? 'text/csv' : 'application/json' }), `${name}.${format}`);
    toast(`Exported ${formatCount(rows)} rows as ${format.toUpperCase()}`, 'ok');
}

export function resetTabs() {
    batch(() => {
        const tab = { id: uid(), title: 'Query 1', sql: EXAMPLES[0].sql };
        tabs.value = [tab];
        activeTab.value = tab.id;
        runs.value = {};
    });
}

export { updateTab };
