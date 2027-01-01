import { useEffect, useRef, useState } from 'preact/hooks';
import { Icon } from './icons';
import { lazy, Suspense } from 'preact/compat';
import type { EditorApi } from './editor';
import { Results, type Pane } from './results';
import { Sidebar } from './sidebar';
import { ImportDialog } from './import';
import { SettingsDialog, ShareDialog } from './settings';
import {
    tabs, activeTab, current, settings, sidebarOpen, split, sideWidth, addTab, closeTab, updateTab,
} from './store';
import {
    BASE, run, cancel, runs, status, statusText, fatal, tables, toasts, toast, engine, version, pendingInsert,
    isolated, metrics, parseParam,
} from './controller';
import { formatCount, formatMs } from './values';
import { placeholders, statementAt } from './sql';
import { copyText } from './grid';

function useTheme() {
    const theme = settings.value.theme;
    useEffect(() => {
        const media = matchMedia('(prefers-color-scheme: dark)');
        const apply = () => {
            const dark = theme === 'dark' || (theme === 'system' && media.matches);
            document.documentElement.dataset.theme = dark ? 'dark' : 'light';
            document.querySelector('meta[name="theme-color"]')?.setAttribute('content', dark ? '#0d0d0e' : '#fbfaf8');
        };
        apply();
        media.addEventListener('change', apply);
        return () => media.removeEventListener('change', apply);
    }, [theme]);
    useEffect(() => {
        document.documentElement.style.setProperty('--editor-size', settings.value.fontSize + 'px');
    }, [settings.value.fontSize]);
}

function useNarrow(width = 760) {
    const [narrow, setNarrow] = useState(() => matchMedia(`(max-width: ${width}px)`).matches);
    useEffect(() => {
        const m = matchMedia(`(max-width: ${width}px)`);
        const f = () => setNarrow(m.matches);
        m.addEventListener('change', f);
        return () => m.removeEventListener('change', f);
    }, []);
    return narrow;
}

const Editor = lazy(() => import('./editor'));

// Plain textarea shown while CodeMirror loads in parallel with the engine.
function FallbackEditor({ value, onInput }: { value: string; onInput: (v: string) => void }) {
    return <textarea class="fallback-editor" aria-label="SQL editor" spellcheck={false} value={value}
        onInput={e => onInput((e.target as HTMLTextAreaElement).value)} />;
}

function Splitter({ onDrag, vertical, label }: { onDrag: (dx: number, dy: number, start: DOMRect) => void; vertical?: boolean; label: string }) {
    const ref = useRef<HTMLDivElement>(null);
    const down = (e: PointerEvent) => {
        e.preventDefault();
        const el = ref.current!;
        const parent = el.parentElement!.getBoundingClientRect();
        el.setPointerCapture(e.pointerId);
        const x0 = e.clientX, y0 = e.clientY;
        document.body.classList.add(vertical ? 'resizing-x' : 'resizing-y');
        const move = (ev: PointerEvent) => onDrag(ev.clientX - x0, ev.clientY - y0, parent);
        const up = () => {
            el.removeEventListener('pointermove', move);
            el.removeEventListener('pointerup', up);
            document.body.classList.remove('resizing-x', 'resizing-y');
        };
        el.addEventListener('pointermove', move);
        el.addEventListener('pointerup', up);
    };
    const key = (e: KeyboardEvent) => {
        const step = e.shiftKey ? 40 : 10;
        const map: Record<string, [number, number]> = vertical
            ? { ArrowLeft: [-step, 0], ArrowRight: [step, 0] } : { ArrowUp: [0, -step], ArrowDown: [0, step] };
        const d = map[e.key];
        if (d) { e.preventDefault(); onDrag(d[0], d[1], ref.current!.parentElement!.getBoundingClientRect()); }
    };
    return <div ref={ref} class={'splitter ' + (vertical ? 'v' : 'h')} role="separator" tabIndex={0} aria-label={label}
        aria-orientation={vertical ? 'vertical' : 'horizontal'} onPointerDown={down} onKeyDown={key} />;
}

function Tabs() {
    const [editing, setEditing] = useState<string | null>(null);
    return (
        <div class="tabbar" role="tablist" aria-label="Query tabs">
            <div class="tabs-scroll">
                {tabs.value.map(t => {
                    const st = runs.value[t.id]?.status;
                    return (
                        <div class={'qtab' + (t.id === activeTab.value ? ' on' : '')} role="tab" aria-selected={t.id === activeTab.value}
                            onMouseDown={e => { if (e.button === 1) { e.preventDefault(); closeTab(t.id); } }}>
                            {editing === t.id ? (
                                <input class="tab-input" value={t.title} autoFocus aria-label="Tab name"
                                    onBlur={e => { updateTab(t.id, { title: (e.target as HTMLInputElement).value.trim() || t.title }); setEditing(null); }}
                                    onKeyDown={e => { if (e.key === 'Enter' || e.key === 'Escape') (e.target as HTMLInputElement).blur(); }} />
                            ) : (
                                <button class="tab-label" onClick={() => { activeTab.value = t.id; }} onDblClick={() => setEditing(t.id)}
                                    title={`${t.title} · double-click to rename`}>
                                    {st === 'running' && <span class="dot running" aria-label="running" />}
                                    {st === 'error' && <span class="dot error" aria-label="error" />}
                                    {t.title}
                                </button>
                            )}
                            <button class="tab-close" aria-label={`Close ${t.title}`} onClick={() => closeTab(t.id)}><Icon name="x" size={12} /></button>
                        </div>
                    );
                })}
            </div>
            <button class="icon-btn new-tab" aria-label="New query tab" title="New query tab" onClick={() => addTab('')}><Icon name="plus" size={15} /></button>
        </div>
    );
}

function Params({ tabId, sql }: { tabId: string; sql: string }) {
    const n = placeholders(sql);
    const tab = tabs.value.find(t => t.id === tabId)!;
    if (!n) return null;
    const list = Array.from({ length: n }, (_, i) => tab.params?.[i] ?? { type: 'bigint', value: '' });
    const set = (i: number, patch: Partial<(typeof list)[0]>) =>
        updateTab(tabId, { params: list.map((p, j) => j === i ? { ...p, ...patch } : p) });
    return (
        <div class="params" aria-label="Statement parameters">
            <span class="muted small">Parameters</span>
            {list.map((p, i) => {
                let bad = false;
                try { parseParam(p.type, p.value, p.isNull); } catch { bad = !p.isNull; }
                return (
                    <span class={'param' + (bad ? ' bad' : '')}>
                        <span class="muted tiny">?{i + 1}</span>
                        <select value={p.type} aria-label={`Type of parameter ${i + 1}`} onChange={e => set(i, { type: (e.target as HTMLSelectElement).value })}>
                            {['bigint', 'integer', 'double', 'decimal(18,2)', 'text', 'date', 'timestamp', 'boolean'].map(t => <option>{t}</option>)}
                        </select>
                        <input class="mono" value={p.isNull ? '' : p.value} placeholder={p.isNull ? 'NULL' : 'value'} disabled={p.isNull}
                            aria-label={`Value of parameter ${i + 1}`} onInput={e => set(i, { value: (e.target as HTMLInputElement).value })} />
                        <label class="tiny"><input type="checkbox" checked={!!p.isNull} onChange={e => set(i, { isNull: (e.target as HTMLInputElement).checked })} /> NULL</label>
                    </span>
                );
            })}
        </div>
    );
}

export function App() {
    useTheme();
    const narrow = useNarrow();
    const editor = useRef<EditorApi | null>(null);
    const [dialog, setDialog] = useState<'import' | 'settings' | 'share' | null>(null);
    const [dropped, setDropped] = useState<File | null>(null);
    const [dragging, setDragging] = useState(false);
    const [pane, setPane] = useState<Pane>('results');
    const [drawer, setDrawer] = useState(false);
    const main = useRef<HTMLDivElement>(null);
    const tab = current.value;
    const state = runs.value[tab.id];
    const running = state?.status === 'running';
    const ready = status.value === 'ready' || status.value === 'busy';

    const runNow = () => {
        if (running) return;
        const fallback = statementAt(tab.sql, tab.sql.length);
        const target = editor.current ? editor.current.target() : fallback && { from: fallback.start, text: fallback.text };
        if (!target) { toast('Nothing to run'); return; }
        editor.current?.clearError();
        editor.current?.flash(target.from, target.from + target.text.length);
        if (pane === 'history' || pane === 'schema') setPane('results');
        void run(tab.id, target);
    };

    // Underline the error position in the editor.
    useEffect(() => {
        const e = state?.error;
        if (state?.status === 'error' && e?.from !== undefined && editor.current)
            editor.current.markError(e.from, e.to ?? e.from + 1, e.message);
    }, [state]);

    useEffect(() => {
        const p = pendingInsert.value;
        if (p && editor.current) editor.current.insert(p.text);
    }, [pendingInsert.value]);

    useEffect(() => {
        const key = (e: KeyboardEvent) => {
            const mod = e.metaKey || e.ctrlKey;
            if (mod && e.key.toLowerCase() === 'b' && !e.shiftKey) { e.preventDefault(); sidebarOpen.value = !sidebarOpen.value; setDrawer(d => !d); }
            if (mod && e.key === 'Enter' && !(e.target as HTMLElement).closest('.cm-editor')) { e.preventDefault(); runNow(); }
            if (e.key === 'Escape' && running) cancel(tab.id);
        };
        addEventListener('keydown', key);
        return () => removeEventListener('keydown', key);
    });

    // Drop a file anywhere on the page to import it.
    useEffect(() => {
        const over = (e: DragEvent) => {
            if (!e.dataTransfer?.types.includes('Files') || dialog) return;
            e.preventDefault();
            setDragging(true);
        };
        const leave = (e: DragEvent) => { if (!e.relatedTarget) setDragging(false); };
        const drop = (e: DragEvent) => {
            if (dialog) return;
            e.preventDefault();
            setDragging(false);
            const f = e.dataTransfer?.files?.[0];
            if (f) { setDropped(f); setDialog('import'); }
        };
        addEventListener('dragover', over);
        addEventListener('dragleave', leave);
        addEventListener('drop', drop);
        return () => { removeEventListener('dragover', over); removeEventListener('dragleave', leave); removeEventListener('drop', drop); };
    }, [dialog]);

    const format = async () => {
        const { formatSQL } = await import('./format');
        const text = formatSQL(tab.sql);
        editor.current?.replaceAll(text);
        toast('Formatted. Only whitespace and keyword case changed.');
    };

    const r = state?.result;
    const statusLabel = status.value === 'loading' ? statusText.value || 'Loading'
        : status.value === 'restarting' ? 'Restarting worker'
        : status.value === 'error' ? 'Engine error'
        : running ? 'Running' : statusText.value || 'Ready';

    const themeCycle = () => {
        const order = ['system', 'light', 'dark'] as const;
        const next = order[(order.indexOf(settings.value.theme) + 1) % 3];
        settings.value = { ...settings.value, theme: next };
        toast(`Theme: ${next}`);
    };

    const sideOpen = narrow ? drawer : sidebarOpen.value;

    return (
        <div class={'app' + (sideOpen ? ' side-open' : '') + (narrow ? ' narrow' : '')}
            style={{ '--side-w': sideWidth.value + 'px' } as Record<string, string>}>
            <header class="topbar">
                <button class="icon-btn" aria-label={sideOpen ? 'Hide sidebar' : 'Show sidebar'} title="Toggle sidebar (⌘B)"
                    aria-expanded={sideOpen} onClick={() => narrow ? setDrawer(!drawer) : (sidebarOpen.value = !sidebarOpen.value)}>
                    <Icon name={narrow ? 'menu' : 'sidebar'} />
                </button>
                <a class="brand" href={BASE} aria-label="Auk Playground home">
                    <img src={BASE + 'logo/auk.svg'} width="22" height="22" alt="" />
                    <span class="word">Auk</span><span class="sub">Playground</span>
                </a>
                <span class="tagline muted small">SQL in your browser · no server · {version.value ? 'v' + version.value : 'Auk-Wasm'}</span>
                <div class="spacer" />
                <button class="btn ghost" onClick={() => setDialog('share')} title="Copy a link to this query"><Icon name="link" size={15} /><span class="label">Share</span></button>
                <a class="btn ghost" href="https://aukdb.com/docs/" target="_blank" rel="noopener"><Icon name="book" size={15} /><span class="label">Docs</span></a>
                <a class="btn ghost" href="https://github.com/zhf/auk" target="_blank" rel="noopener"><Icon name="github" size={15} /><span class="label">GitHub</span></a>
                <button class="icon-btn" onClick={themeCycle} aria-label={`Theme: ${settings.value.theme}. Change theme`} title={`Theme: ${settings.value.theme}`}>
                    <Icon name={settings.value.theme === 'system' ? 'monitor' : settings.value.theme === 'light' ? 'sun' : 'moon'} />
                </button>
                <button class="icon-btn" onClick={() => setDialog('settings')} aria-label="Settings" title="Settings"><Icon name="settings" /></button>
            </header>

            <div class="body">
                {sideOpen && (
                    <>
                        {narrow && <div class="scrim" onClick={() => setDrawer(false)} />}
                        <aside class="side">
                            <Sidebar onImport={() => { setDialog('import'); setDrawer(false); }} onClose={() => narrow && setDrawer(false)} />
                        </aside>
                        {!narrow && <Splitter vertical label="Resize sidebar" onDrag={(dx) => {
                            sideWidth.value = Math.max(200, Math.min(480, startSide + dx));
                        }} />}
                    </>
                )}
                <main class="main" ref={main}>
                    <Tabs />
                    <div class="workspace" style={{ '--split': split.value } as Record<string, string | number>}>
                        <div class="editor-pane">
                            <Suspense fallback={<FallbackEditor value={tab.sql} onInput={sql => updateTab(tab.id, { sql })} />}>
                                <Editor tabId={tab.id} value={tab.sql} rev={tab.rev} sources={tables.value}
                                    onChange={(id, sql) => updateTab(id, { sql })} onRun={runNow} onFormat={format} apiRef={editor} />
                            </Suspense>
                        </div>
                        <div class="toolbar">
                            {running ? (
                                <button class="btn run stop" onClick={() => cancel(tab.id)} title="Cancel (Esc)"><Icon name="stop" size={12} /> Cancel</button>
                            ) : (
                                <button class="btn run" onClick={runNow} disabled={!ready} title="Run the selection or the statement at the cursor (⌘/Ctrl + Enter)">
                                    <Icon name="play" size={12} /> Run
                                </button>
                            )}
                            <span class="kbd-hint muted small"><kbd>⌘</kbd><kbd>Enter</kbd></span>
                            <span class="sep" />
                            <button class="btn ghost small" onClick={format} title="Format SQL (Shift+Alt+F)"><Icon name="format" size={14} /><span class="label">Format</span></button>
                            <button class="btn ghost small" onClick={async () => { await copyText(tab.sql); toast('SQL copied', 'ok'); }} title="Copy SQL"><Icon name="copy" size={14} /><span class="label">Copy</span></button>
                            <button class="btn ghost small" onClick={() => { editor.current?.replaceAll(''); editor.current?.focus(); }} title="Clear editor (undo with ⌘Z)"><Icon name="trash" size={14} /><span class="label">Clear</span></button>
                            <Params tabId={tab.id} sql={state?.status === 'running' ? state.sql : (editor.current?.target()?.text ?? tab.sql)} />
                        </div>
                        <Splitter label="Resize editor and results" onDrag={(_dx, dy, rect) => {
                            split.value = Math.max(0.12, Math.min(0.85, startSplit + dy / rect.height));
                        }} />
                        <Results tabId={tab.id} pane={pane} setPane={setPane} />
                    </div>
                </main>
            </div>

            <footer class="statusbar" role="status" aria-live="polite">
                <span class={'state ' + (status.value === 'error' ? 'error' : running || status.value !== 'ready' && status.value !== 'busy' ? 'busy' : 'ready')} />
                <span>{statusLabel}</span>
                <span class="muted hide-narrow">· Auk-Wasm {version.value}</span>
                <span class="muted hide-narrow">· {engine.options.threads} thread{engine.options.threads > 1 ? 's' : ''}{isolated ? ' · isolated' : ''}</span>
                <span class="muted hide-narrow">· {tables.value.length} tables</span>
                {metrics.value.ready !== undefined && <span class="muted hide-narrow" title="Time from page script start to a ready database worker">· ready in {formatMs(metrics.value.ready)}</span>}
                <span class="spacer" />
                {r && state.status === 'done' && <span>{formatCount(r.set.length)}{r.truncated ? '+' : ''} rows · {formatMs(r.timing.total)}</span>}
                {state?.status === 'error' && <span class="danger-text">Error</span>}
            </footer>

            {fatal.value && (
                <div class="fatal" role="alert">
                    <Icon name="alert" /> <div><b>Auk-Wasm could not start.</b><p>{fatal.value}</p>
                        <p class="muted small">The playground needs WebAssembly, module workers and a page served over HTTP(S). Try a current Chrome, Edge, Firefox or Safari.</p>
                        <button class="btn" onClick={() => location.reload()}>Reload</button></div>
                </div>
            )}
            {dragging && <div class="drop-overlay"><div><Icon name="upload" size={28} /><p>Drop a CSV or Parquet file to import it</p><p class="muted small">The file stays on this device</p></div></div>}
            <div class="toasts" aria-live="polite">
                {toasts.value.map(t => <div class={'toast ' + t.kind}>{t.text}</div>)}
            </div>
            {dialog === 'import' && <ImportDialog initial={dropped} onClose={() => { setDialog(null); setDropped(null); }} />}
            {dialog === 'settings' && <SettingsDialog onClose={() => setDialog(null)} />}
            {dialog === 'share' && <ShareDialog onClose={() => setDialog(null)} />}
        </div>
    );
}

// Splitter drags are relative to the size at pointer-down.
let startSplit = split.value, startSide = sideWidth.value;
addEventListener('pointerdown', () => { startSplit = split.value; startSide = sideWidth.value; }, true);
