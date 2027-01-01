import { lazy, Suspense } from 'preact/compat';
import { useEffect, useRef, useState } from 'preact/hooks';
import { Icon } from './icons';
import { Grid, type GridApi } from './grid';
import { cancel, explain, exportResult, runs, toast, engine, isolated, type RunState } from './controller';
import { history, settings, replaceSql, current } from './store';
import { formatBytes, formatCount, formatMs } from './values';

const Chart = lazy(() => import('./chart'));

export type Pane = 'results' | 'chart' | 'schema' | 'execution' | 'history';

function Running({ state, tabId }: { state: RunState; tabId: string }) {
    const [now, setNow] = useState(Date.now());
    useEffect(() => { const t = setInterval(() => setNow(Date.now()), 100); return () => clearInterval(t); }, []);
    return (
        <div class="empty-state running" role="status">
            <div class="spinner" aria-hidden="true" />
            <p>Running · {((now - state.started) / 1000).toFixed(1)} s{state.rows ? ` · ${formatCount(state.rows)} rows received` : ''}</p>
            <button class="btn" onClick={() => cancel(tabId)}><Icon name="stop" size={12} /> Cancel</button>
            <p class="muted small">Cancel stops the worker and restores every registered table in a new one.</p>
        </div>
    );
}

function ErrorView({ state }: { state: RunState }) {
    const e = state.error!;
    return (
        <div class="error-view" role="alert">
            <div class="error-head">
                <Icon name="alert" size={16} />
                <strong>{e.category ?? 'Error'}</strong>
                {e.line !== undefined && <span class="muted">line {e.line}, column {e.col}</span>}
                {e.detail && <span class="muted">{e.detail}</span>}
            </div>
            <p class="error-message">{e.message}</p>
            {e.hint && <p class="muted">{e.hint}</p>}
            {state.sql && e.from !== undefined && (
                <pre class="error-sql"><code>{snippet(state.sql, e.from - state.from, (e.to ?? e.from + 1) - state.from)}</code></pre>
            )}
        </div>
    );
}

function snippet(sql: string, from: number, to: number) {
    const lineStart = sql.lastIndexOf('\n', Math.max(0, from - 1)) + 1;
    let lineEnd = sql.indexOf('\n', from);
    if (lineEnd < 0) lineEnd = sql.length;
    const line = sql.slice(lineStart, lineEnd);
    const a = from - lineStart, b = Math.max(a + 1, Math.min(to, lineEnd) - lineStart);
    return <>{line.slice(0, a)}<mark>{line.slice(a, b) || ' '}</mark>{line.slice(b)}</>;
}

function Execution({ state, tabId }: { state: RunState; tabId: string }) {
    const r = state.result;
    const [plan, setPlan] = useState<string[] | null>(null);
    const [planError, setPlanError] = useState<string | null>(null);
    useEffect(() => { setPlan(null); setPlanError(null); }, [r]);
    if (!r) return <div class="empty-state"><p>Run a query to see its execution details.</p></div>;
    const st = r.stats;
    const row = (k: string, v: string, hint?: string) => <tr><th scope="row" title={hint}>{k}</th><td>{v}</td></tr>;
    return (
        <div class="exec">
            <section>
                <h3>Browser wall clock <span class="muted small">measured with performance.now() in this page</span></h3>
                <table class="kv">
                    {row('Prepare (compile SQL)', formatMs(r.timing.prepare), 'prepare() round trip to the worker')}
                    {row('Execute and first batch', formatMs(r.timing.first), 'Engine execution plus transfer of the first Arrow batch')}
                    {row('Fetch remaining batches', formatMs(r.timing.fetch), 'Later batches, decoding setup and cursor release')}
                    {row('End to end', formatMs(r.timing.total))}
                    {row('Batches received', formatCount(r.batches))}
                    {row('Result buffers in page', formatBytes(r.set.bytes()))}
                </table>
            </section>
            <section>
                <h3>Engine statistics <span class="muted small">reported by Auk for this execution</span></h3>
                {st ? (
                    <table class="kv">
                        {row('Rows returned', formatCount(r.set.length) + (r.truncated ? '+ (preview limit reached)' : ''))}
                        {row('Rows scanned', formatCount(st.scanned), 'stats.scanned')}
                        {row('Blocks skipped', formatCount(st.skipped), 'stats.skipped: blocks pruned by min/max')}
                        {row('Peak operator memory', formatBytes(st.peakBytes), 'stats.peakBytes, charged against the query budget')}
                        {row('Cached column memory', formatBytes(st.cachedBytes), 'stats.cachedBytes across all cached tables')}
                        {row('Join index memory', formatBytes(st.joinBytes), 'stats.joinBytes')}
                        {row('Spill runs', formatCount(st.runs), 'stats.runs')}
                        {row('Temporary bytes written', formatBytes(st.written), 'stats.written')}
                        {row('Execution partitions', formatCount(st.partitions), 'stats.partitions: the largest requested partition count, not CPU use')}
                    </table>
                ) : <p class="muted">No statistics were reported.</p>}
            </section>
            <section>
                <h3>Configuration</h3>
                <table class="kv">
                    {row('Memory budget', formatBytes(r.options.maxBytes))}
                    {row('Pruning', r.options.prune ? 'on' : 'off')}
                    {row('Spilling', r.options.spill ? `on (${r.options.scratch} scratch)` : 'off')}
                    {row('Worker threads', String(r.options.threads))}
                    {row('Batch size', formatCount(r.options.batchRows ?? 2048) + ' rows')}
                </table>
            </section>
            <section>
                <h3>Plan</h3>
                {plan ? <pre class="plan">{plan.join('\n')}</pre> : planError ? <p class="danger-text">{planError}</p> : (
                    <button class="btn small" onClick={() => explain(tabId).then(setPlan, e => setPlanError(e.message))}>Run EXPLAIN</button>
                )}
            </section>
        </div>
    );
}

function Schema({ state }: { state: RunState }) {
    const r = state.result;
    if (!r) return <div class="empty-state"><p>Run a query to see the result schema.</p></div>;
    return (
        <table class="schema">
            <thead><tr><th>#</th><th>Column</th><th>SQL type</th><th>Arrow format</th></tr></thead>
            <tbody>{r.fields.map((f, i) => <tr><td class="muted">{i + 1}</td><td>{f.name}</td><td class="mono">{f.type}</td><td class="mono muted">{f.format}</td></tr>)}</tbody>
        </table>
    );
}

function History({ onPick }: { onPick: (sql: string) => void }) {
    const list = history.value;
    if (!list.length) return <div class="empty-state"><p>Executed statements appear here. History stays in this browser.</p></div>;
    return (
        <div class="history">
            <div class="history-tools">
                <span class="muted small">{list.length} statements, newest first</span>
                <button class="link" onClick={() => { if (confirm('Clear query history?')) history.value = []; }}>Clear history</button>
            </div>
            <ul>
                {list.map(h => (
                    <li>
                        <button onClick={() => onPick(h.sql)} title="Open in the editor">
                            <code>{h.sql.replace(/\s+/g, ' ').slice(0, 220)}</code>
                            <span class="history-meta">
                                {h.error ? <span class="danger-text">{h.error}</span> : <span>{formatCount(h.rows ?? 0)} rows · {formatMs(h.ms)}</span>}
                                <span class="muted">{new Date(h.at).toLocaleString()}</span>
                            </span>
                        </button>
                    </li>
                ))}
            </ul>
        </div>
    );
}

export function Results({ tabId, pane, setPane }: { tabId: string; pane: Pane; setPane: (p: Pane) => void }) {
    const state = runs.value[tabId];
    const grid = useRef<GridApi | null>(null);
    const r = state?.result;
    const tabsList: [Pane, string][] = [['results', 'Results'], ['chart', 'Chart'], ['schema', 'Schema'], ['execution', 'Execution'], ['history', 'History']];
    const copied = (what: string) => toast(what, 'ok');

    let body;
    if (pane === 'history') body = <History onPick={sql => replaceSql(current.value.id, sql)} />;
    else if (!state) body = (
        <div class="empty-state">
            <p>Press <kbd>⌘</kbd>/<kbd>Ctrl</kbd> + <kbd>Enter</kbd> or <b>Run</b> to execute the statement at the cursor.</p>
            <p class="muted small">Queries run in a Web Worker on this device. Nothing is sent to a server.</p>
        </div>
    );
    else if (state.status === 'running' && pane !== 'execution') body = <Running state={state} tabId={tabId} />;
    else if (state.status === 'error') body = <ErrorView state={state} />;
    else if (state.status === 'cancelled') body = <div class="empty-state"><p>Query cancelled. The worker was replaced and all tables were restored.</p></div>;
    else if (pane === 'execution') body = <Execution state={state} tabId={tabId} />;
    else if (pane === 'schema') body = <Schema state={state} />;
    else if (pane === 'chart' && r) body = r.set.length ? (
        <Suspense fallback={<div class="empty-state"><p>Loading charts…</p></div>}><Chart set={r.set} /></Suspense>
    ) : <div class="empty-state"><p>No rows to chart.</p></div>;
    else if (r) body = r.set.length ? (
        <div class="results-grid">
            {r.truncated && (
                <div class="notice" role="status">
                    <Icon name="info" size={14} /> Showing the first {formatCount(r.set.length)} rows. More rows exist; the cursor was released early.
                    Raise the preview limit in Settings, or export to stream the full result.
                </div>
            )}
            <Grid set={r.set} apiRef={grid} onCopied={copied} />
        </div>
    ) : <div class="empty-state"><p>The query returned no rows.</p><p class="muted small">{r.fields.length} column{r.fields.length === 1 ? '' : 's'}: {r.fields.map(f => f.name).join(', ')}</p></div>;

    return (
        <section class="results" aria-label="Results">
            <div class="results-bar">
                <div class="pane-tabs" role="tablist" aria-label="Result views">
                    {tabsList.map(([id, label]) => (
                        <button role="tab" aria-selected={pane === id} class={pane === id ? 'on' : ''} onClick={() => setPane(id)} id={'pane-' + id}>
                            {label}
                        </button>
                    ))}
                </div>
                <div class="results-actions">
                    {r && state.status === 'done' && (
                        <>
                            <span class="muted small result-count" aria-live="polite">
                                {formatCount(r.set.length)}{r.truncated ? '+' : ''} row{r.set.length === 1 ? '' : 's'} · {formatMs(r.timing.total)}
                            </span>
                            {pane === 'results' && r.set.length > 0 && (
                                <button class="icon-btn" title="Copy selected rows (⌘C). Select rows with the row numbers." aria-label="Copy selected rows"
                                    onClick={() => grid.current?.selectedRows() ? grid.current.copySelection(true) : toast('Select rows by clicking row numbers, or a cell to copy it')}>
                                    <Icon name="copy" size={15} />
                                </button>
                            )}
                            <button class="btn small" onClick={() => exportResult(tabId, 'csv')} title="Download CSV. NULL is an empty field; empty text is &quot;&quot;.">
                                <Icon name="download" size={13} /> CSV</button>
                            <button class="btn small" onClick={() => exportResult(tabId, 'json')} title="Download JSON. BIGINT, HUGEINT and DECIMAL are exact strings.">
                                <Icon name="download" size={13} /> JSON</button>
                        </>
                    )}
                </div>
            </div>
            <div class="results-body" role="tabpanel" aria-labelledby={'pane-' + pane}>{body}</div>
        </section>
    );
}

export function engineSummary() {
    const s = settings.value;
    return `${engine.options.threads} thread${engine.options.threads > 1 ? 's' : ''}${isolated ? '' : ''} · ${s.scratch} scratch`;
}
