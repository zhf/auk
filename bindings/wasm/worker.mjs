import { mount, scratchFiles, save, restore, removeSaved } from './files.mjs';

const encoder = new TextEncoder();
const programs = new Map(), cursors = new Map(), sources = new Map();
let engine, scratch, nextId = 1;

function requireHandle(map, id) {
    if (!map.has(id)) throw new Error('Unknown or closed handle');
    return map.get(id);
}

function check(result) {
    if (engine.failure) throw engine.failure;
    if (!result) throw new Error('Wasm allocation failed');
    return result;
}

function checkedText(value, limit) {
    if (typeof value !== 'string' || value.includes('\0') || value.length > limit ||
        (value.isWellFormed && !value.isWellFormed())) throw new TypeError('Invalid string');
    return value;
}

// Allocate one block per call, with nullable char* slots before UTF-8 data.
// No borrowed string survives a compile, registration or execution call.
function strings(values, fn) {
    const data = values.map(v => v === null ? null : encoder.encode(checkedText(v, 1048576)));
    const bytes = data.reduce((n, b) => n + (b ? b.length + 1 : 0), data.length * 4);
    const ptr = check(engine._malloc(bytes || 1));
    try {
        const heap = engine.HEAPU8;
        const slots = new Uint32Array(heap.buffer, ptr, data.length);
        let offset = ptr + slots.byteLength;
        for (let i = 0; i < data.length; ++i) {
            const b = data[i];
            slots[i] = b ? offset : 0;
            if (!b) continue;
            heap.set(b, offset);
            offset += b.length;
            heap[offset++] = 0;
        }
        return fn(slots, ptr);
    } finally { engine._free(ptr); }
}

function parameter(v) {
    if (v === null || typeof v === 'string') return v;
    if (typeof v === 'number') {
        if (!Number.isFinite(v) || (Number.isInteger(v) && !Number.isSafeInteger(v)))
            throw new RangeError('Use BigInt or a string for exact integers');
    } else if (typeof v !== 'bigint' && typeof v !== 'boolean') {
        throw new TypeError('Expected a scalar or null');
    }
    return String(v);
}

function column(cursor, j, format, n) {
    const copy = (i, size) => {
        const at = engine._web_buffer(cursor, j, i);
        // slice() on a shared Wasm heap would produce another shared buffer.
        return new Uint8Array(engine.HEAPU8.subarray(at, at + size));
    };
    const bits = Math.ceil(n / 8);
    const validity = copy(0, bits);
    const nullCount = engine._web_nulls(cursor, j);
    if (format === 'u') {
        const offsets = new Int32Array(copy(1, (n + 1) * 4).buffer);
        return { validity, nullCount, offsets, data: copy(2, offsets[n]) };
    }
    if (format === 'b') return { validity, nullCount, data: copy(1, bits) };
    const ArrayType = { s: Int16Array, i: Int32Array, tdD: Int32Array, f: Float32Array, g: Float64Array }[format]
        ?? (format.startsWith('d:') ? Uint32Array : BigInt64Array);
    const width = format.startsWith('d:') ? 16 : ArrayType.BYTES_PER_ELEMENT;
    return { validity, nullCount, data: new ArrayType(copy(1, n * width).buffer) };
}

const api = {
    async init(scratchMode, threads, cacheBytes) {
        const { default: createModule } = await import(threads === 1 ? './engine.mjs' : './threads.mjs');
        engine = await createModule();
        check(engine._web_init(threads, cacheBytes));
        scratch = await scratchFiles(engine.FS, scratchMode);
    },
    register(name, kind, input, types) {
        checkedText(name, 63);
        if (Array.isArray(types)) types = types.map(t => checkedText(t, 64)).join(',');
        if (kind === 'csv') checkedText(types, 2048);
        const path = '/source-' + nextId++ + '.' + (kind === 'url' ? 'parquet' : kind);
        const source = mount(engine.FS, path, kind, input);
        try {
            if (kind === 'duckdb') {
                engine.attached = [];
                strings([name, path], p => check(engine._web_attach(p[0], p[1])));
                source.kind = kind;
                for (const table of engine.attached) sources.set(table, source);
                if (!engine.attached.length) engine.FS.unlink(path);
                return engine.attached;
            }
            strings([name, path, types ?? null], p => check(engine._web_file(p[0], p[1], p[2])));
            // The filesystem records later I/O errors on this same object.
            sources.set(name, Object.assign(source, { types, kind }));
        } catch (error) {
            engine.FS.unlink(path);
            throw source.failure ?? error;
        }
    },
    cache(name) {
        const source = requireHandle(sources, name);
        source.failure = null;
        try { strings([name], p => check(engine._web_cache(p[0]))); }
        catch (e) { throw source.failure ?? e; }
    },
    save(name) { return save(name, requireHandle(sources, name)); },
    async restore(name) {
        const { kind, input, types } = await restore(name);
        api.register(name, kind, input, types);
    },
    removeSaved,
    prepare(sql, types) {
        if (!Array.isArray(types) || types.length > 32) throw new TypeError('Expected up to 32 parameter types');
        const values = [checkedText(sql, 1048576), ...types.map(t => checkedText(t, 64))];
        const program = strings(values, (p, ptr) => check(engine._web_prepare(p[0], ptr + 4, types.length)));
        const id = nextId++;
        programs.set(id, program);
        return id;
    },
    finalize(id) {
        engine._web_finalize(requireHandle(programs, id));
        programs.delete(id);
    },
    run(id, values, { batchRows = 2048, maxBytes = 0, spill = false, prune = true }) {
        if (!Number.isInteger(batchRows) || batchRows < 1 || batchRows > 65536 ||
            !Number.isInteger(maxBytes) || maxBytes < 0 || maxBytes > 0x7fffffff ||
            typeof spill !== 'boolean' || typeof prune !== 'boolean') throw new RangeError('Invalid run options');
        if (!Array.isArray(values) || values.length > 32) throw new TypeError('Expected up to 32 parameters');
        const program = requireHandle(programs, id);
        engine.fields = [];
        for (const source of sources.values()) source.failure = null;
        let ptr;
        try {
            ptr = strings(values.map(parameter), (_, args) => check(engine._web_run(
                program, args, values.length, batchRows, maxBytes, spill, !prune)));
        } catch (err) {
            for (const source of sources.values()) if (source.failure) throw source.failure;
            throw err;
        }
        const cursor = nextId++, fields = engine.fields;
        cursors.set(cursor, { ptr, fields });
        return { cursor, fields, stats: engine.stats };
    },
    next(id) {
        const { ptr, fields } = requireHandle(cursors, id);
        const length = engine._web_next(ptr);
        if (length < 0) throw engine.failure;
        if (!length) return null;
        return { length, columns: fields.map(({ format }, j) => column(ptr, j, format, length)) };
    },
    release(id) {
        engine._web_release(requireHandle(cursors, id).ptr);
        cursors.delete(id);
    },
    close() {
        for (const id of cursors.keys()) api.release(id);
        for (const id of programs.keys()) api.finalize(id);
        engine._web_shutdown();
        scratch.close();
    },
};

// Serialize asynchronous filesystem work with synchronous C calls.
let queue = Promise.resolve();
self.onmessage = ({ data: { id, method, args } }) => {
    queue = queue.then(async () => {
        try {
            if (engine) engine.failure = null;
            const result = await api[method](...args);
            const transfer = [];
            if (method === 'next' && result) for (const c of result.columns) {
                transfer.push(c.validity.buffer, c.data.buffer);
                if (c.offsets) transfer.push(c.offsets.buffer);
            }
            self.postMessage({ id, result }, transfer);
        } catch (err) {
            const error = err === engine?.failure ? err : { message: err.message ?? String(err), category: err.name };
            self.postMessage({ id, error, fatal: err instanceof WebAssembly.RuntimeError });
        }
    });
};
