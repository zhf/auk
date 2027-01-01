import { useEffect, useRef, useState } from 'preact/hooks';
import { Icon } from './icons';
import { COLUMN_TYPES, inspect, suggestName, typeSpec, validName, withHeader, type ColumnGuess, type Inspection } from './csv';
import { importTable, tables, errorInfo, toast, MAX_TABLES, focusTable, openQuery } from './controller';
import { settings } from './store';
import { formatBytes, formatCount } from './values';
import { quoteIdent } from './sql';

type Mode = 'file' | 'paste' | 'url';

interface CsvDraft {
    kind: 'csv';
    input: Blob | string;
    label: string;
    bytes: number;
    info: Inspection;
    columns: (ColumnGuess & { rename: string })[];
}
interface ParquetDraft { kind: 'parquet'; input: Blob; label: string; bytes: number }
type Draft = CsvDraft | ParquetDraft;

export function Modal({ title, onClose, children, wide }: { title: string; onClose: () => void; children: preact.ComponentChildren; wide?: boolean }) {
    const ref = useRef<HTMLDialogElement>(null);
    useEffect(() => {
        const d = ref.current!;
        if (!d.open) d.showModal();
        const close = () => onClose();
        d.addEventListener('close', close);
        return () => d.removeEventListener('close', close);
    }, []);
    return (
        <dialog ref={ref} class={'modal' + (wide ? ' wide' : '')} aria-label={title}
            onMouseDown={e => { if (e.target === ref.current) ref.current!.close(); }}>
            <div class="modal-inner">
                <header class="modal-head">
                    <h2>{title}</h2>
                    <button class="icon-btn" aria-label="Close" onClick={() => ref.current!.close()}><Icon name="x" /></button>
                </header>
                {children}
            </div>
        </dialog>
    );
}

const isParquet = async (f: Blob, name: string) => {
    if (/\.parquet$/i.test(name)) return true;
    const head = new Uint8Array(await f.slice(0, 4).arrayBuffer());
    return String.fromCharCode(...head) === 'PAR1';
};

export function ImportDialog({ initial, onClose }: { initial?: File | null; onClose: () => void }) {
    const [mode, setMode] = useState<Mode>('file');
    const [draft, setDraft] = useState<Draft | null>(null);
    const [name, setName] = useState('');
    const [paste, setPaste] = useState('');
    const [url, setUrl] = useState('');
    const [cache, setCache] = useState(settings.value.autoCache);
    const [persist, setPersist] = useState(false);
    const [busy, setBusy] = useState<string | null>(null);
    const [error, setError] = useState<{ message: string; detail?: string; hint?: string } | null>(null);
    const [drag, setDrag] = useState(false);
    const fileInput = useRef<HTMLInputElement>(null);
    const closeRef = useRef(onClose);
    const taken = new Set(tables.value.map(t => t.name));
    const full = tables.value.length >= MAX_TABLES;

    const load = async (input: Blob | string, label: string) => {
        setError(null);
        setDraft(null);
        try {
            if (input instanceof Blob && input.size > 0x7fffffff) throw new Error('Auk-Wasm reads inputs up to 2 GiB.');
            if (input instanceof Blob && input.size === 0) throw new Error('The file is empty.');
            if (input instanceof Blob && await isParquet(input, label)) {
                setDraft({ kind: 'parquet', input, label, bytes: input.size });
            } else {
                const info = await inspect(input);
                const bytes = typeof input === 'string' ? new TextEncoder().encode(input).length : input.size;
                setDraft({ kind: 'csv', input, label, bytes, info, columns: info.columns.map(c => ({ ...c, rename: c.name })) });
            }
            setName(n => n || suggestName(label, taken));
        } catch (err) {
            setError({ message: (err as Error).message });
        }
    };

    useEffect(() => { if (initial) { setName(suggestName(initial.name, taken)); void load(initial, initial.name); } }, []);

    const pickFile = (files: FileList | null) => {
        const f = files?.[0];
        if (!f) return;
        setName(suggestName(f.name, taken));
        void load(f, f.name);
    };

    const nameError = validName(name, taken);
    const setColumn = (i: number, patch: Partial<ColumnGuess & { rename: string }>) => {
        if (draft?.kind !== 'csv') return;
        setDraft({ ...draft, columns: draft.columns.map((c, j) => j === i ? { ...c, ...patch } : c) });
    };
    const columnErrors = draft?.kind === 'csv' ? draft.columns.map((c, i) => {
        if (!c.rename.trim()) return 'Name required';
        if (draft.columns.some((d, j) => j !== i && d.rename.toLowerCase() === c.rename.toLowerCase())) return 'Duplicate name';
        if (c.type === 'decimal' && (c.scale < 0 || c.scale > 18 || c.precision < 1 || c.precision > 18 || c.scale > c.precision)) return 'Use 1 ≤ precision ≤ 18 and scale ≤ precision';
        return null;
    }) : [];

    const submit = async () => {
        setError(null);
        const ok = (label: string, rows: number | null) => {
            toast(`Imported ${label}${rows !== null ? ` · ${formatCount(rows)} rows` : ''}`, 'ok');
            focusTable.value = name;
            closeRef.current();
            openQuery(`SELECT * FROM ${quoteIdent(name)} LIMIT 100;\n`, name);
        };
        try {
            if (mode === 'url' && !draft) {
                let parsed: URL;
                try { parsed = new URL(url); } catch { throw new Error('Enter an absolute http:// or https:// URL'); }
                if (!/^https?:$/.test(parsed.protocol)) throw new Error('Only HTTP(S) URLs are supported');
                setBusy('Reading the Parquet footer over HTTP');
                const s = await importTable({ name, kind: 'url', url: parsed.href, cache, persist: false, bytes: null }, setBusy);
                ok(name, s.rows);
                return;
            }
            if (!draft) return;
            if (draft.kind === 'parquet') {
                const s = await importTable({ name, kind: 'parquet', input: draft.input, cache, persist, bytes: draft.bytes }, setBusy);
                ok(name, s.rows);
                return;
            }
            const renamed = draft.columns.some(c => c.rename !== c.name);
            const input = renamed ? withHeader(draft.input, draft.columns.map(c => c.rename), draft.info.headerBytes) : draft.input;
            const types = draft.columns.map(typeSpec);
            const s = await importTable({ name, kind: 'csv', input, types, cache, persist, bytes: draft.bytes }, setBusy);
            ok(name, s.rows);
        } catch (err) {
            const e = errorInfo(err);
            let detail = e.detail;
            const m = /CSV row (\d+)(?:, field (\d+))?/.exec(e.detail ?? '');
            if (m && draft?.kind === 'csv' && m[2]) {
                const col = draft.columns[Number(m[2]) - 1];
                if (col) detail = `Line ${m[1]} of the file, column "${col.rename}" declared ${typeSpec(col)}`;
            }
            if (mode === 'url') e.hint = 'The server must answer Range requests with 206, Content-Range and a strong ETag, honor If-Match, ' +
                'and for another origin allow this origin and expose Content-Range and ETag. Auk reads uncompressed and Snappy Parquet.';
            else if (draft?.kind === 'parquet' && /input error/.test(e.message)) e.hint = 'Auk reads flat Parquet with uncompressed or Snappy pages. ZSTD, GZIP and nested columns are not supported.';
            setError({ message: e.message, detail, hint: e.hint });
        } finally {
            setBusy(null);
        }
    };

    const canSubmit = !busy && !nameError && !full && (mode === 'url' ? !!url : !!draft) && !columnErrors.some(Boolean);

    return (
        <Modal title="Import data" onClose={onClose} wide>
            <div class="modal-body import"
                onDragOver={e => { e.preventDefault(); setDrag(true); }} onDragLeave={() => setDrag(false)}
                onDrop={e => { e.preventDefault(); setDrag(false); setMode('file'); pickFile(e.dataTransfer?.files ?? null); }}>
                <div class="seg" role="tablist" aria-label="Import source">
                    {([['file', 'File'], ['paste', 'Paste CSV'], ['url', 'Remote Parquet URL']] as [Mode, string][]).map(([m, l]) => (
                        <button role="tab" aria-selected={mode === m} class={mode === m ? 'on' : ''} onClick={() => { setMode(m); setDraft(null); setError(null); }}>{l}</button>
                    ))}
                </div>
                <p class="muted small privacy"><Icon name="key" size={13} /> Files are read by this page only. Nothing is uploaded.</p>

                {mode === 'file' && !draft && (
                    <label class={'drop' + (drag ? ' over' : '')}>
                        <input ref={fileInput} type="file" accept=".csv,.parquet,text/csv" onChange={e => pickFile((e.target as HTMLInputElement).files)} />
                        <Icon name="upload" size={22} />
                        <span><b>Drop a CSV or Parquet file</b> or click to choose</span>
                        <span class="muted small">UTF-8 CSV with a header row, or flat Parquet (uncompressed or Snappy). Up to 2 GiB.</span>
                    </label>
                )}
                {mode === 'paste' && !draft && (
                    <div class="paste">
                        <textarea aria-label="CSV text" placeholder={'id,name,amount\n1,Ada,12.50\n2,Grace,'} value={paste} spellcheck={false}
                            onInput={e => setPaste((e.target as HTMLTextAreaElement).value)} />
                        <button class="btn" disabled={!paste.trim()} onClick={() => { if (!name) setName(suggestName('pasted', taken)); void load(paste.endsWith('\n') ? paste : paste + '\n', 'pasted'); }}>
                            Preview schema</button>
                    </div>
                )}
                {mode === 'url' && (
                    <div class="url-form">
                        <label class="field">
                            <span>Parquet URL</span>
                            <input type="url" value={url} placeholder="https://example.com/data/trips.parquet" spellcheck={false}
                                onInput={e => { const v = (e.target as HTMLInputElement).value; setUrl(v); if (!name || name.startsWith('remote')) {
                                    try { setName(suggestName(new URL(v).pathname.split('/').pop() || 'remote', taken)); } catch { /* typing */ } } }} />
                        </label>
                        <div class="explain">
                            <p><b>Requirements.</b> The worker reads byte ranges with synchronous requests and never downloads the file to a server.</p>
                            <ul>
                                <li><b>HTTP range:</b> respond <code>206 Partial Content</code> with an exact <code>Content-Range</code>.</li>
                                <li><b>ETag:</b> send a strong validator (<code>"abc"</code>, not <code>W/"abc"</code>) and honor <code>If-Match</code>, so a changed file is detected mid-scan.</li>
                                <li><b>CORS:</b> for another origin, allow this origin and the <code>Range</code> and <code>If-Match</code> request headers, and expose <code>Content-Range</code> and <code>ETag</code>.</li>
                            </ul>
                            <p class="muted small">Remote tables are queried in place and cannot be saved in the browser. A server that ignores Range may transfer the whole file before Auk rejects it.</p>
                        </div>
                    </div>
                )}

                {draft?.kind === 'csv' && (
                    <div class="schema-edit">
                        <div class="draft-head">
                            <Icon name="file" size={14} /> <b>{draft.label}</b>
                            <span class="muted small">{formatBytes(draft.bytes)} · {draft.columns.length} columns · {draft.info.complete ? `${formatCount(draft.info.sampled)} rows` : `${formatCount(draft.info.sampled)} rows sampled`}</span>
                            <button class="link" onClick={() => setDraft(null)}>Choose another</button>
                        </div>
                        {draft.info.warnings.map(w => <p class="notice small"><Icon name="info" size={13} /> {w}</p>)}
                        <div class="schema-scroll">
                            <table class="schema-table">
                                <thead>
                                    <tr><th>Column</th><th>Type</th><th>Sample values</th></tr>
                                </thead>
                                <tbody>
                                    {draft.columns.map((c, i) => (
                                        <tr class={columnErrors[i] ? 'invalid' : ''}>
                                            <td>
                                                <input class="mono" aria-label={`Name of column ${i + 1}`} value={c.rename}
                                                    onInput={e => setColumn(i, { rename: (e.target as HTMLInputElement).value })} />
                                                {columnErrors[i] && <span class="danger-text small">{columnErrors[i]}</span>}
                                            </td>
                                            <td class="type-cell">
                                                <select aria-label={`Type of ${c.rename}`} value={c.type} onChange={e => setColumn(i, { type: (e.target as HTMLSelectElement).value as ColumnGuess['type'] })}>
                                                    {COLUMN_TYPES.map(t => <option value={t}>{t === 'decimal' ? 'decimal(p,s)' : t}</option>)}
                                                </select>
                                                {c.type === 'decimal' && (
                                                    <span class="decimal-ps">
                                                        <input type="number" min={1} max={18} value={c.precision} aria-label="Precision"
                                                            onInput={e => setColumn(i, { precision: Number((e.target as HTMLInputElement).value) })} />
                                                        <input type="number" min={0} max={18} value={c.scale} aria-label="Scale"
                                                            onInput={e => setColumn(i, { scale: Number((e.target as HTMLInputElement).value) })} />
                                                    </span>
                                                )}
                                                <span class="muted tiny" title={c.reason}>{c.reason}{c.nulls ? ` · ${c.nulls} empty` : ''}</span>
                                            </td>
                                            <td class="samples mono">{c.samples.length ? c.samples.map(v => <span>{v === '' ? "''" : v.length > 40 ? v.slice(0, 40) + '…' : v}</span>) : <span class="null">NULL</span>}</td>
                                        </tr>
                                    ))}
                                </tbody>
                            </table>
                        </div>
                        <p class="muted small">Empty unquoted fields are NULL. Integers default to BIGINT and decimals to precision 18 so later rows have room. Auk validates every row when the table is scanned.</p>
                    </div>
                )}
                {draft?.kind === 'parquet' && (
                    <div class="draft-head">
                        <Icon name="file" size={14} /> <b>{draft.label}</b>
                        <span class="muted small">Parquet · {formatBytes(draft.bytes)} · schema comes from the file</span>
                        <button class="link" onClick={() => setDraft(null)}>Choose another</button>
                    </div>
                )}

                {(draft || mode === 'url') && (
                    <div class="import-options">
                        <label class="field inline">
                            <span>Table name</span>
                            <input class="mono" value={name} onInput={e => setName((e.target as HTMLInputElement).value.trim())} aria-invalid={!!nameError} aria-describedby="name-error" />
                        </label>
                        {nameError && <span id="name-error" class="danger-text small">{nameError}</span>}
                        <label class="check"><input type="checkbox" checked={cache} onChange={e => setCache((e.target as HTMLInputElement).checked)} />
                            Cache in memory after import <span class="muted small">validates every row, then repeated queries scan resident columns</span></label>
                        {mode !== 'url' && (
                            <label class="check"><input type="checkbox" checked={persist} onChange={e => setPersist((e.target as HTMLInputElement).checked)} />
                                Save a copy in this browser <span class="muted small">stored in the Origin Private File System until you delete it; the browser may evict it</span></label>
                        )}
                    </div>
                )}
                {full && <p class="danger-text">This session already has {MAX_TABLES} tables, the Auk-Wasm limit. Remove one first.</p>}
                {error && (
                    <div class="error-view compact" role="alert">
                        <div class="error-head"><Icon name="alert" size={15} /><strong>Import failed</strong>{error.detail && <span class="muted">{error.detail}</span>}</div>
                        <p class="error-message">{error.message}</p>
                        {error.hint && <p class="muted small">{error.hint}</p>}
                    </div>
                )}
            </div>
            <footer class="modal-foot">
                {busy && <span class="busy"><span class="spinner small" aria-hidden="true" /> {busy}…</span>}
                <button class="btn" onClick={() => onClose()}>Cancel</button>
                <button class="btn primary" disabled={!canSubmit} onClick={submit}>Import</button>
            </footer>
        </Modal>
    );
}
