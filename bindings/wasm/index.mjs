import { rows } from './batch.mjs';
export { rows, toArrow } from './batch.mjs';

export class AukError extends Error {
    constructor(details) {
        super(details.message);
        Object.assign(this, details);
        this.name = 'AukError';
    }
}

// Allocate the statement in the worker. Each execution owns its cursor,
// including when the consumer stops after the first batch.
function statement(call, id) {
    let closed = false;
    async function* batches(values, options, result) {
        if (closed) throw new Error('Statement closed');
        const { cursor, fields, stats } = await call('run', id, values, options);
        try {
            if (result) Object.assign(result, { fields, stats });
            for (;;) {
                const batch = await call('next', cursor);
                if (!batch) return;
                yield { ...batch, fields, stats };
            }
        } finally {
            await call('release', cursor);
        }
    }
    return {
        stream: (values = [], options = {}) => batches(values, options),
        async query(values = [], options = {}) {
            const result = { rows: [] };
            for await (const batch of batches(values, options, result)) {
                for (const row of rows(batch)) result.rows.push(row);
            }
            return result;
        },
        async close() {
            if (closed) return;
            closed = true;
            await call('finalize', id);
        },
    };
}

export async function open({ scratch = 'memory', threads = 1, cacheBytes = 64 * 1024 * 1024 } = {}) {
    if (!Number.isInteger(threads) || threads < 1 || threads > 4)
        throw new RangeError('Expected 1 to 4 threads');
    if (threads > 1 && !globalThis.crossOriginIsolated)
        throw new Error('Parallel execution requires a cross-origin isolated page');
    if (!Number.isInteger(cacheBytes) || cacheBytes < 1 || cacheBytes > 0x7fffffff)
        throw new RangeError('Invalid cache budget');
    const worker = new Worker(new URL('./worker.mjs', import.meta.url), { type: 'module' });
    const pending = new Map();
    let seq = 0, stopped = false, closing;
    function terminate(reason = new Error('Auk worker terminated')) {
        stopped = true;
        worker.terminate();
        for (const { reject } of pending.values()) reject(reason);
        pending.clear();
    }
    worker.onerror = event => terminate(new Error(event.message || 'Cannot load Auk worker'));
    worker.onmessageerror = () => terminate(new Error('Cannot read Auk worker response'));
    worker.onmessage = ({ data: { id, result, error, fatal } }) => {
        const request = pending.get(id);
        if (!request) return;
        pending.delete(id);
        if (error) request.reject(new AukError(error));
        else request.resolve(result);
        if (fatal) terminate(new AukError(error));
    };
    function call(method, ...args) {
        if (stopped || closing) return Promise.reject(new Error('Database closed'));
        return new Promise((resolve, reject) => {
            const id = ++seq;
            worker.postMessage({ id, method, args });
            pending.set(id, { resolve, reject });
        });
    }
    try {
        await call('init', scratch, threads, cacheBytes);
    } catch (err) {
        terminate(err);
        throw err;
    }
    async function prepare(sql, types = []) {
        return statement(call, await call('prepare', sql, types));
    }
    return {
        registerCSV: (name, input, types) => call('register', name, 'csv', input, types),
        registerParquet: (name, input) => call('register', name, 'parquet', input),
        attachDuckDB: (alias, snapshot) => call('register', alias, 'duckdb', snapshot),
        registerURL: (name, url) => call('register', name, 'url', new URL(url, location.href).href),
        cache: name => call('cache', name),
        save: name => call('save', name),
        restore: name => call('restore', name),
        removeSaved: name => call('removeSaved', name),
        prepare,
        async query(sql, options = {}) {
            const stmt = await prepare(sql);
            try { return await stmt.query([], options); }
            finally { await stmt.close(); }
        },
        async *stream(sql, options = {}) {
            const stmt = await prepare(sql);
            try { yield* stmt.stream([], options); }
            finally { await stmt.close(); }
        },
        close() {
            if (!closing) closing = call('close').finally(() => terminate());
            return closing;
        },
        terminate: () => terminate(),
    };
}
