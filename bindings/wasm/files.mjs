// The worker owns all filenames. C sees seekable files with the usual
// fread/fseek interface, regardless of how the application supplied them.
const utf8 = new TextEncoder();
const ioError = FS => new FS.ErrnoError(29); // Emscripten EIO

function remote(url) {
    const parsed = new URL(url);
    if (!['http:', 'https:'].includes(parsed.protocol) || parsed.username || parsed.password)
        throw new TypeError('Expected an HTTP(S) URL without credentials');
    let size, tag, start, bytes;
    function fetchRange(lo, hi) {
        // Synchronous XHR is confined to the dedicated worker. Require the
        // exact range and a stable strong validator across the entire scan.
        const xhr = new XMLHttpRequest();
        xhr.open('GET', url, false);
        xhr.responseType = 'arraybuffer';
        xhr.setRequestHeader('Range', 'bytes=' + lo + '-' + hi);
        if (tag) xhr.setRequestHeader('If-Match', tag);
        xhr.send();
        const etag = xhr.getResponseHeader('ETag');
        const range = /^bytes (\d+)-(\d+)\/(\d+)$/.exec(xhr.getResponseHeader('Content-Range'));
        if (xhr.status !== 206 || !range || Number(range[1]) !== lo || Number(range[2]) !== hi ||
            !etag?.startsWith('"') || !etag.endsWith('"') || (tag && tag !== etag) ||
            (size && size !== Number(range[3])) || xhr.response.byteLength !== hi - lo + 1)
            throw new Error('Parquet range request failed or source changed. Expected 206, Content-Range and a strong ETag');
        size = Number(range[3]);
        tag = etag;
        start = lo;
        bytes = new Uint8Array(xhr.response);
    }
    fetchRange(0, 0);
    return { size, read(offset, n) {
        if (offset < start || offset + n > start + bytes.length)
            fetchRange(offset, Math.min(size, offset + Math.max(n, 65536)) - 1);
        return bytes.subarray(offset - start, offset - start + n);
    } };
}

export function mount(FS, path, kind, input) {
    const source = {};
    let size, read;
    if (kind === 'url') {
        ({ size, read } = remote(input));
    } else {
        if (typeof input === 'string' && kind === 'csv') input = utf8.encode(input);
        if (input instanceof ArrayBuffer) input = new Uint8Array(input);
        if (input instanceof Uint8Array && input.buffer instanceof ArrayBuffer) {
            size = input.length;
            read = (offset, n) => input.subarray(offset, offset + n);
        } else if (input instanceof Blob) {
            const reader = new FileReaderSync();
            size = input.size;
            read = (offset, n) => new Uint8Array(reader.readAsArrayBuffer(input.slice(offset, offset + n)));
        } else throw new TypeError('Expected CSV text, Uint8Array, ArrayBuffer or Blob');
        source.input = input;
    }
    if (!Number.isSafeInteger(size) || size < 1 || size > 0x7fffffff)
        throw new RangeError('Input size must be between 1 and 2147483647 bytes');
    const node = FS.create(path, 0o444);
    node.usedBytes = size;
    node.stream_ops = {
        llseek: node.stream_ops.llseek,
        read(stream, heap, offset, length, position) {
            const n = Math.min(length, size - position);
            if (n <= 0) return 0;
            try {
                const chunk = read(position, n);
                if (chunk.length !== n) throw new Error('Short input read');
                heap.set(chunk, offset);
                return n;
            } catch (error) {
                source.failure = error;
                throw ioError(FS);
            }
        },
    };
    return source;
}

async function directory(name) {
    const root = await navigator.storage.getDirectory();
    const home = await root.getDirectoryHandle('auk-browser-v1', { create: true });
    return home.getDirectoryHandle(name, { create: true });
}

// Store the declaration and original bytes together. A single writable
// stream publishes the file on close. Identifiers never become OPFS paths.
function key(name) {
    const bytes = utf8.encode(name);
    if (typeof name !== 'string' || !bytes.length || bytes.length > 63 || name.includes('\0'))
        throw new TypeError('Invalid table name');
    return Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');
}

export async function save(name, { kind, types, input }) {
    if (kind !== 'csv' && kind !== 'parquet') throw new Error('Only local CSV and Parquet inputs can be saved');
    const meta = utf8.encode(JSON.stringify({ kind, types, name }));
    const header = new Uint8Array(4);
    new DataView(header.buffer).setUint32(0, meta.length, true);
    const dir = await directory('tables');
    const file = await dir.getFileHandle(key(name), { create: true });
    const writer = await file.createWritable({ mode: 'exclusive' });
    try {
        await writer.write(header);
        await writer.write(meta);
        await writer.write(input);
        await writer.close();
    } catch (err) {
        await writer.abort().catch(() => {});
        throw err;
    }
}

export async function restore(name) {
    const dir = await directory('tables');
    const file = await (await dir.getFileHandle(key(name))).getFile();
    const n = new DataView(await file.slice(0, 4).arrayBuffer()).getUint32(0, true);
    if (n > 16384 || n + 4 >= file.size) throw new Error('Invalid saved table header');
    const meta = JSON.parse(await file.slice(4, 4 + n).text());
    if (meta.name !== name || !['csv', 'parquet'].includes(meta.kind) ||
        (meta.kind === 'parquet' && meta.types !== undefined)) throw new Error('Invalid saved table');
    return { kind: meta.kind, types: meta.types, input: file.slice(4 + n) };
}

export async function removeSaved(name) {
    const dir = await directory('tables');
    await dir.removeEntry(key(name));
}

// auk_temp_file creates then immediately unlinks each spill file. Pre-open
// exclusive handles before entering synchronous C and recycle them on close.
export async function scratchFiles(FS, mode) {
    if (mode === 'memory') return { close() {} };
    if (mode !== 'opfs') throw new TypeError('scratch must be memory or opfs');
    const dir = await directory('scratch');
    const all = [];
    function close() {
        for (const handle of all) {
            try { handle.truncate(0); } finally { handle.close(); }
        }
    }
    try {
        for (let i = 0; i < 128 && all.length < 8; i++) {
            const file = await dir.getFileHandle('slot-' + i, { create: true });
            try { all.push(await file.createSyncAccessHandle()); }
            catch (e) { if (e.name !== 'NoModificationAllowedError') throw e; }
        }
        if (all.length < 8) throw new Error('OPFS scratch slots busy');
        for (const h of all) h.truncate(0);
    } catch (e) { close(); throw e; }
    const free = all.slice();
    const tmp = FS.lookupPath('/tmp').node;
    const ops = tmp.node_ops;
    tmp.node_ops = { ...ops, mknod(...args) {
        if (!free.length) throw ioError(FS);
        const node = ops.mknod(...args);
        const h = free.pop();
        function io(fn) {
            try { return fn(); }
            catch { throw ioError(FS); }
        }
        node.node_ops = { ...node.node_ops, setattr(node, attrs) {
            if (attrs.size !== undefined) {
                io(() => h.truncate(attrs.size));
                node.usedBytes = attrs.size;
            }
        } };
        node.stream_ops = {
            llseek: node.stream_ops.llseek,
            read(stream, b, off, n, at) { return io(() => h.read(b.subarray(off, off + n), { at })); },
            write(stream, b, off, n, at) {
                const written = io(() => h.write(b.subarray(off, off + n), { at }));
                node.usedBytes = Math.max(node.usedBytes, at + written);
                return written;
            },
            close() {
                io(() => h.truncate(0));
                free.push(h);
            },
        };
        return node;
    } };
    return { close };
}
