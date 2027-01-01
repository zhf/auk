import { useState } from 'preact/hooks';
import { Icon } from './icons';
import {
    tables, demoLoaded, eventsState, engine, insertText, preview, selectFrom, openQuery,
    dropTable, cacheTable, saveTable, restoreSaved, removeSaved, loadDemo, generateEvents, openExample, toast,
    EXAMPLES, MAX_TABLES, errorInfo, status, focusTable,
} from './controller';
import { EVENT_SIZES } from './share';
import { saved as savedSignal } from './store';
import { formatBytes, formatCount } from './values';
import { quoteIdent } from './sql';
import type { Source } from './engine';

const kindLabel = (s: Source) => s.kind === 'url' ? 'Remote Parquet' : s.kind === 'parquet' || s.savedKind === 'parquet' ? 'Parquet'
    : 'CSV';

function TableItem({ s, onImport: _ }: { s: Source; onImport?: () => void }) {
    const [open, setOpen] = useState(focusTable.value === s.name);
    const [menu, setMenu] = useState(false);
    const busy = status.value !== 'ready';
    const act = (fn: () => unknown) => () => { setMenu(false); void fn(); };
    return (
        <li class={'table-item' + (open ? ' open' : '')} data-table={s.name}>
            <div class="table-row">
                <button class="disclose" aria-expanded={open} aria-label={(open ? 'Collapse ' : 'Expand ') + s.name} onClick={() => setOpen(!open)}>
                    <Icon name="chevron" size={12} />
                </button>
                <button class="table-name" title={`${s.description ?? kindLabel(s)}. Click to insert, double-click to preview.`}
                    onClick={() => insertText(quoteIdent(s.name))} onDblClick={() => preview(s.name)}>
                    <Icon name={s.kind === 'url' ? 'cloud' : 'table'} size={14} />
                    <span class="name">{s.name}</span>
                </button>
                <span class="badges">
                    {s.cached && <span class="badge" title={`Cached in resident columns${s.cachedBytes ? ' · ' + formatBytes(s.cachedBytes) : ''}`}><Icon name="zap" size={11} /></span>}
                    {s.persisted && <span class="badge" title="Saved in this browser (OPFS)"><Icon name="save" size={11} /></span>}
                </span>
                <span class="count" title={s.rows !== null ? `${formatCount(s.rows)} rows` : 'Row count not computed'}>
                    {s.rows !== null ? compactCount(s.rows) : '—'}
                </span>
                <div class="menu-anchor">
                    <button class="icon-btn small" aria-label={`Actions for ${s.name}`} aria-haspopup="menu" aria-expanded={menu}
                        onClick={() => setMenu(!menu)} onBlur={() => setTimeout(() => setMenu(false), 160)}>
                        <Icon name="more" size={14} />
                    </button>
                    {menu && (
                        <div class="menu" role="menu" onMouseDown={e => e.preventDefault()}>
                            <button role="menuitem" onClick={act(() => preview(s.name))}>Preview rows</button>
                            <button role="menuitem" onClick={act(() => openQuery(selectFrom(s.name), s.name, false))}>New SELECT query</button>
                            <button role="menuitem" onClick={act(() => insertText(quoteIdent(s.name)))}>Insert name</button>
                            <button role="menuitem" onClick={act(() => openQuery(`SELECT COUNT(*) AS rows FROM ${quoteIdent(s.name)};\n`, 'Count ' + s.name))}>Count rows</button>
                            <hr />
                            <button role="menuitem" disabled={s.cached || busy} onClick={act(() => cacheTable(s.name))}>
                                {s.cached ? 'Cached in memory' : 'Cache in memory'}</button>
                            <button role="menuitem" disabled={s.kind === 'url' || busy} onClick={act(() => saveTable(s.name))}
                                title={s.kind === 'url' ? 'Remote tables stay on their server' : undefined}>
                                {s.persisted ? 'Save again in browser' : 'Save in browser (OPFS)'}</button>
                            <hr />
                            <button role="menuitem" class="danger" disabled={busy} onClick={act(() => dropTable(s.name))}>Remove from session</button>
                        </div>
                    )}
                </div>
            </div>
            {open && (
                <div class="table-detail">
                    <ul class="columns" aria-label={`Columns of ${s.name}`}>
                        {s.fields.map(f => (
                            <li><button onClick={() => insertText(quoteIdent(f.name))} title={`Insert ${f.name}`}>
                                <span class="col-name">{f.name}</span><span class="col-type">{f.type.toLowerCase()}</span>
                            </button></li>
                        ))}
                    </ul>
                    <p class="table-meta">
                        {kindLabel(s)}{s.bytes ? ' · ' + formatBytes(s.bytes) : ''}{s.rows !== null ? ' · ' + formatCount(s.rows) + ' rows' : ''}
                        {s.cached ? ' · cached' + (s.cachedBytes ? ' ' + formatBytes(s.cachedBytes) : '') : ''}
                    </p>
                    {s.description && <p class="table-meta">{s.description}</p>}
                </div>
            )}
        </li>
    );
}

const compactCount = (n: number) => n >= 1e6 ? (n / 1e6).toFixed(n >= 1e7 ? 0 : 1) + 'M' : n >= 1e4 ? Math.round(n / 1e3) + 'k' : formatCount(n);

export function Sidebar({ onImport, onClose }: { onImport: () => void; onClose?: () => void }) {
    const list = tables.value;
    const stored = savedSignal.value;
    const [rows, setRows] = useState(1000000);
    const ev = eventsState.value;
    const groups = [...new Set(EXAMPLES.map(e => e.group))];
    const busy = status.value === 'loading' || status.value === 'restarting';
    const pick = (fn: () => void) => () => { fn(); onClose?.(); };
    return (
        <nav class="sidebar" aria-label="Database explorer">
            <section>
                <header class="side-head">
                    <h2>Tables</h2>
                    <span class="muted small" title={`Auk-Wasm holds up to ${MAX_TABLES} tables per database`}>{list.length}/{MAX_TABLES}</span>
                    <button class="icon-btn small" aria-label="Import data" title="Import data" onClick={onImport}><Icon name="plus" size={14} /></button>
                </header>
                {list.length ? <ul class="tables">{list.map(s => <TableItem key={s.name} s={s} />)}</ul>
                    : <p class="side-empty">{busy ? 'Loading…' : 'No tables yet.'}</p>}
                <button class="import-btn" onClick={onImport}><Icon name="upload" size={14} /> Import CSV or Parquet</button>
            </section>

            {stored.length > 0 && (
                <section>
                    <header class="side-head"><h2>Saved in this browser</h2></header>
                    <ul class="saved">
                        {stored.map(t => {
                            const loaded = engine.sources.has(t.name);
                            return (
                                <li>
                                    <Icon name="save" size={13} />
                                    <span class="name" title={`${t.kind.toUpperCase()} · ${formatBytes(t.bytes)} · saved ${new Date(t.savedAt).toLocaleString()}`}>{t.name}</span>
                                    <span class="count">{formatBytes(t.bytes)}</span>
                                    <button class="link" disabled={loaded || busy} onClick={() => void restoreSaved(t.name)}>{loaded ? 'Loaded' : 'Restore'}</button>
                                    <button class="icon-btn small" aria-label={`Delete saved ${t.name}`} title="Delete from browser storage"
                                        onClick={() => { if (confirm(`Delete the saved copy of ${t.name} from this browser? The original file is not affected.`)) void removeSaved(t.name); }}>
                                        <Icon name="trash" size={13} />
                                    </button>
                                </li>
                            );
                        })}
                    </ul>
                </section>
            )}

            <section>
                <header class="side-head"><h2>Datasets</h2></header>
                <div class="dataset">
                    <div class="dataset-title">
                        <Icon name="database" size={14} />
                        <span>Retail demo</span>
                        {demoLoaded.value ? <span class="ok small"><Icon name="check" size={12} /> loaded</span>
                            : <button class="link" disabled={busy} onClick={() => loadDemo().catch(e => toast(errorInfo(e).message, 'error'))}>Load</button>}
                    </div>
                    <p class="muted small">sales, stores, products and customers. 7,557 rows bundled with the page.</p>
                </div>
                <div class="dataset">
                    <div class="dataset-title">
                        <Icon name="zap" size={14} />
                        <span>Events, for performance</span>
                    </div>
                    <p class="muted small">A synthetic clickstream generated in a worker on this device. No download.</p>
                    {ev ? (
                        <div class="progress" role="progressbar" aria-valuenow={Math.round(ev.progress * 100)} aria-label="Generating events">
                            <div class="bar"><i style={{ width: (ev.progress * 100).toFixed(1) + '%' }} /></div>
                            <span class="small muted">{ev.phase} {formatCount(ev.rows)} rows…</span>
                        </div>
                    ) : (
                        <div class="row-gap">
                            <select aria-label="Event rows" value={rows} onChange={e => setRows(Number((e.target as HTMLSelectElement).value))}>
                                {EVENT_SIZES.map(n => <option value={n}>{formatCount(n)} rows</option>)}
                            </select>
                            <button class="btn small" disabled={busy} onClick={() => void generateEvents(rows)}>
                                {engine.sources.has('events') ? 'Regenerate' : 'Generate'}</button>
                        </div>
                    )}
                </div>
            </section>

            <section class="examples">
                <header class="side-head"><h2>Examples</h2></header>
                {groups.map(g => (
                    <div class="example-group">
                        <h3>{g}</h3>
                        <ul>
                            {EXAMPLES.filter(e => e.group === g).map(e => {
                                const missing = e.needs.filter(n => !list.some(t => t.name === n));
                                return <li><button class={missing.length ? 'dim' : ''} onClick={pick(() => openExample(e))}
                                    title={missing.length ? `Needs ${missing.join(', ')}` : e.sql.split('\n')[0].replace(/^--\s*/, '')}>{e.title}</button></li>;
                            })}
                        </ul>
                    </div>
                ))}
            </section>
        </nav>
    );
}
