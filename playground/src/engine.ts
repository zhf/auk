// Application wrapper around one Auk-Wasm database. It owns the worker's
// lifetime, keeps the registrations needed to rebuild the catalog after a
// hard cancel, and streams results in bounded batches.
import type { Batch, Database, Field, Stats, Value } from 'aukdb-wasm';
import { quoteIdent } from './sql';
import { ResultSet } from './values';

type AukModule = typeof import('aukdb-wasm');

export const MAX_TABLES = 16;

export interface EngineOptions {
    threads: 1 | 2 | 3 | 4;
    scratch: 'memory' | 'opfs';
    cacheBytes: number;
}

export type SourceKind = 'csv' | 'parquet' | 'url' | 'saved';
export type Origin = 'demo' | 'import' | 'generated' | 'saved';

export interface Source {
    name: string;
    kind: SourceKind;
    origin: Origin;
    input?: Blob | string;
    url?: string;
    types?: string[];
    savedKind?: 'csv' | 'parquet';
    description?: string;
    cached: boolean;
    persisted: boolean;
    fields: Field[];
    rows: number | null;
    bytes: number | null;
    cachedBytes?: number;
}

export interface RunOptions {
    maxBytes: number;
    prune: boolean;
    spill: boolean;
    batchRows?: number;
}

export interface RunResult {
    sql: string;
    fields: Field[];
    set: ResultSet;
    stats: Stats | null;
    truncated: boolean;
    limit: number;
    batches: number;
    timing: { prepare: number; first: number; fetch: number; total: number };
    options: RunOptions & { threads: number; scratch: string };
}

export class Cancelled extends Error {
    constructor() { super('Query cancelled'); this.name = 'Cancelled'; }
}

const dead = (e: unknown) => e instanceof Error && !('code' in e) &&
    /Database closed|worker terminated|Cannot load Auk worker|Cannot read Auk worker/.test(e.message);

export class Engine {
    private mod: AukModule | null = null;
    private db: Database | null = null;
    private chain: Promise<unknown> = Promise.resolve();
    private running: { cancelled: boolean } | null = null;
    readonly sources = new Map<string, Source>();
    options: EngineOptions;
    version = 'dev';
    readyMs: number | null = null;
    // Lifetime counters exposed to the UI and the browser tests.
    counters = { opened: 0, closed: 0, statements: 0, streams: 0, restarts: 0 };
    onChange: () => void = () => {};

    constructor(readonly base: string, options: EngineOptions) {
        this.options = options;
    }

    get live() { return this.counters.opened - this.counters.closed; }
    get busy() { return this.running !== null; }

    // Serialize every catalog operation. Cancel bypasses the queue.
    private exclusive<T>(fn: () => Promise<T>): Promise<T> {
        const next = this.chain.then(fn, fn);
        this.chain = next.catch(() => {});
        return next;
    }

    private async module(): Promise<AukModule> {
        if (!this.mod) {
            const url = new URL(this.base + 'aukdb/index.mjs', location.href).href;
            this.mod = await import(/* @vite-ignore */ url) as AukModule;
        }
        return this.mod;
    }

    private async openDb(): Promise<Database> {
        const mod = await this.module();
        const t0 = performance.now();
        const db = await mod.open({ ...this.options });
        this.counters.opened++;
        this.readyMs = performance.now() - t0;
        return db;
    }

    private dispose(db: Database | null, hard = false) {
        if (!db) return Promise.resolve();
        this.counters.closed++;
        if (hard) { db.terminate(); return Promise.resolve(); }
        // close() releases cursors and statements in the worker, then terminates it.
        return Promise.race([db.close(), new Promise(r => setTimeout(r, 2000))])
            .catch(() => {}).finally(() => db.terminate());
    }

    start(): Promise<void> {
        return this.exclusive(async () => {
            if (!this.db) this.db = await this.openDb();
            this.onChange();
        });
    }

    // Recreate the worker, then restore every registration and cache.
    restart(options?: Partial<EngineOptions>, hard = false): Promise<string[]> {
        return this.exclusive(() => this.rebuild(options, hard));
    }

    restarting = false;

    private async rebuild(options?: Partial<EngineOptions>, hard = false): Promise<string[]> {
        this.restarting = true;
        this.onChange();
        try { return await this.rebuildInner(options, hard); }
        finally { this.restarting = false; this.onChange(); }
    }

    private async rebuildInner(options?: Partial<EngineOptions>, hard = false): Promise<string[]> {
        const old = this.db;
        this.db = null;
        await this.dispose(old, hard);
        if (options) this.options = { ...this.options, ...options };
        this.counters.restarts++;
        let db: Database;
        try {
            db = await this.openDb();
        } catch (err) {
            this.onChange();
            throw err;
        }
        this.db = db;
        const failed: string[] = [];
        for (const s of [...this.sources.values()]) {
            try {
                await this.registerInto(db, s);
                if (s.cached) await db.cache(s.name);
            } catch {
                failed.push(s.name);
                this.sources.delete(s.name);
            }
        }
        if (failed.length) {
            // A failed registration may still occupy a slot. Rebuild without it.
            await this.dispose(db);
            this.db = await this.openDb();
            for (const s of this.sources.values()) {
                await this.registerInto(this.db, s);
                if (s.cached) await this.db.cache(s.name);
            }
        }
        this.onChange();
        return failed;
    }

    private registerInto(db: Database, s: Source): Promise<void> {
        switch (s.kind) {
            case 'csv': return db.registerCSV(s.name, s.input!, s.types!);
            case 'parquet': return db.registerParquet(s.name, s.input as Blob);
            case 'url': return db.registerURL(s.name, s.url!);
            case 'saved': return db.restore(s.name);
        }
    }

    private requireDb(): Database {
        if (!this.db) throw new Error('The database is not running');
        return this.db;
    }

    // Single-statement helper for metadata queries.
    private async simple(db: Database, sql: string): Promise<{ fields: Field[]; rows: Value[][]; stats: Stats }> {
        const stmt = await db.prepare(sql);
        this.counters.statements++;
        try { return await stmt.query(); }
        finally { await stmt.close().catch(() => {}); this.counters.statements--; }
    }

    // Register a table, read its schema and, optionally, validate and cache it.
    // Any failure removes the table again so the catalog stays consistent.
    add(source: Omit<Source, 'fields' | 'rows' | 'cached' | 'cachedBytes'> & Partial<Source>,
        { count = true, cache = false }: { count?: boolean; cache?: boolean } = {},
        progress: (step: string) => void = () => {}): Promise<Source> {
        return this.exclusive(async () => {
            const db = this.requireDb();
            if (this.sources.has(source.name)) throw new Error(`A table named ${source.name} already exists`);
            if (this.sources.size >= MAX_TABLES) throw new Error(`Auk-Wasm holds up to ${MAX_TABLES} tables. Remove one first.`);
            const s: Source = { fields: [], rows: null, cached: false, ...source };
            progress('Registering');
            try {
                await this.registerInto(db, s);
            } catch (err) {
                // Registration failures can leave a reserved slot. Rebuild to be safe.
                await this.rebuild();
                throw err;
            }
            this.sources.set(s.name, s);
            try {
                progress('Reading schema');
                s.fields = (await this.simple(db, `SELECT * FROM ${quoteIdent(s.name)} LIMIT 0`)).fields;
                if (count) {
                    progress('Validating rows');
                    const r = await this.simple(db, `SELECT COUNT(*) AS n FROM ${quoteIdent(s.name)}`);
                    s.rows = Number(r.rows[0][0]);
                }
                if (cache) {
                    progress('Caching columns');
                    await db.cache(s.name);
                    s.cached = true;
                    s.cachedBytes = (await this.simple(db, 'SELECT 1')).stats.cachedBytes;
                }
            } catch (err) {
                this.sources.delete(s.name);
                await this.rebuild();
                throw err;
            }
            this.onChange();
            return s;
        });
    }

    drop(name: string): Promise<string[]> {
        return this.exclusive(async () => {
            this.sources.delete(name);
            return this.rebuild();
        });
    }

    cache(name: string): Promise<void> {
        return this.exclusive(async () => {
            const db = this.requireDb();
            const s = this.sources.get(name);
            if (!s) throw new Error('Unknown table ' + name);
            const before = (await this.simple(db, 'SELECT 1')).stats.cachedBytes;
            await db.cache(name);
            s.cached = true;
            s.cachedBytes = (await this.simple(db, 'SELECT 1')).stats.cachedBytes - before;
            if (s.rows === null) {
                const r = await this.simple(db, `SELECT COUNT(*) FROM ${quoteIdent(name)}`);
                s.rows = Number(r.rows[0][0]);
            }
            this.onChange();
        });
    }

    save(name: string): Promise<void> {
        return this.exclusive(async () => {
            await this.requireDb().save(name);
            const s = this.sources.get(name);
            if (s) s.persisted = true;
            this.onChange();
        });
    }

    removeSaved(name: string): Promise<void> {
        return this.exclusive(async () => {
            const db = this.requireDb();
            await db.removeSaved(name);
            const s = this.sources.get(name);
            if (s) s.persisted = false;
            this.onChange();
        });
    }

    // Execute one statement. Rows beyond `limit` are not fetched: leaving the
    // loop releases the cursor in the worker.
    run(sql: string, params: { types: string[]; values: Value[] } | null, options: RunOptions, limit: number,
        onBatch?: (set: ResultSet) => void): { promise: Promise<RunResult>; cancel: () => void } {
        const token = { cancelled: false };
        const promise = this.exclusive(async () => {
            const db = this.requireDb();
            this.running = token;
            this.onChange();
            const t0 = performance.now();
            let tPrepared = t0, tFirst = 0;
            let set: ResultSet | null = null, stats: Stats | null = null, fields: Field[] = [];
            let truncated = false, batches = 0;
            const opts = { maxBytes: options.maxBytes, prune: options.prune, spill: options.spill,
                batchRows: options.batchRows ?? 2048 };
            try {
                const stmt = await db.prepare(sql, params?.types ?? []);
                this.counters.statements++;
                tPrepared = performance.now();
                try {
                    this.counters.streams++;
                    try {
                        let full = false;
                        for await (const batch of stmt.stream(params?.values ?? [], opts)) {
                            if (full) {
                                // One batch past the limit proves the result was cut off.
                                truncated = batch.length > 0;
                                break;
                            }
                            if (!set) {
                                tFirst = performance.now();
                                fields = batch.fields;
                                stats = batch.stats;
                                set = new ResultSet(fields);
                            }
                            batches++;
                            const room = limit - set.length;
                            set.push(batch, limit);
                            onBatch?.(set);
                            if (batch.length > room) { truncated = true; break; }
                            if (set.length >= limit) full = true;
                        }
                    } finally { this.counters.streams--; }
                    if (!set) {
                        // A stream without batches carries no schema. Execute once
                        // more through query() to obtain the fields and statistics.
                        const r = await stmt.query(params?.values ?? [], opts);
                        tFirst = performance.now();
                        fields = r.fields;
                        stats = r.stats;
                        set = new ResultSet(fields);
                    }
                } finally {
                    await stmt.close().catch(() => {});
                    this.counters.statements--;
                }
            } catch (err) {
                if (token.cancelled) throw new Cancelled();
                if (dead(err)) await this.rebuild(undefined, true).catch(() => {});
                throw err;
            } finally {
                this.running = null;
                this.onChange();
            }
            const t1 = performance.now();
            return {
                sql, fields, set: set!, stats, truncated, limit, batches,
                timing: { prepare: tPrepared - t0, first: tFirst - tPrepared, fetch: t1 - tFirst, total: t1 - t0 },
                options: { ...opts, threads: this.options.threads, scratch: this.options.scratch },
            };
        });
        const cancel = () => {
            if (this.running !== token) return;
            token.cancelled = true;
            // Hard cancellation: stop the worker, then rebuild the catalog.
            const db = this.db;
            this.db = null;
            if (db) { db.terminate(); this.counters.closed++; }
            this.restarting = true;
            this.onChange();
            this.restart().catch(() => {});
        };
        return { promise, cancel };
    }

    // Stream a complete result to a sink, one batch at a time.
    export(sql: string, params: { types: string[]; values: Value[] } | null, options: RunOptions,
        sink: (batch: Batch, set: ResultSet) => void): { promise: Promise<number>; cancel: () => void } {
        const token = { cancelled: false };
        const promise = this.exclusive(async () => {
            const db = this.requireDb();
            this.running = token;
            this.onChange();
            let rows = 0;
            try {
                const stmt = await db.prepare(sql, params?.types ?? []);
                this.counters.statements++;
                try {
                    this.counters.streams++;
                    try {
                        for await (const batch of stmt.stream(params?.values ?? [],
                            { ...options, batchRows: 8192 })) {
                            const set = new ResultSet(batch.fields);
                            set.push(batch);
                            sink(batch, set);
                            rows += batch.length;
                        }
                    } finally { this.counters.streams--; }
                } finally {
                    await stmt.close().catch(() => {});
                    this.counters.statements--;
                }
            } catch (err) {
                if (token.cancelled) throw new Cancelled();
                if (dead(err)) await this.rebuild(undefined, true).catch(() => {});
                throw err;
            } finally {
                this.running = null;
                this.onChange();
            }
            return rows;
        });
        const cancel = () => {
            if (this.running !== token) return;
            token.cancelled = true;
            const db = this.db;
            this.db = null;
            if (db) { db.terminate(); this.counters.closed++; }
            this.restarting = true;
            this.onChange();
            this.restart().catch(() => {});
        };
        return { promise, cancel };
    }

    explain(sql: string, types: string[]): Promise<string[]> {
        return this.exclusive(async () => {
            const db = this.requireDb();
            const stmt = await db.prepare('EXPLAIN ' + sql, types);
            this.counters.statements++;
            try {
                const values = types.map(() => null);
                return (await stmt.query(values)).rows.map(r => String(r[0]));
            } finally {
                await stmt.close().catch(() => {});
                this.counters.statements--;
            }
        });
    }

    async shutdown(): Promise<void> {
        await this.exclusive(async () => {
            const db = this.db;
            this.db = null;
            await this.dispose(db);
        });
    }
}
