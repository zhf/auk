// Virtualized result grid. Only visible rows exist in the DOM. Cells read
// directly from the transferred Arrow buffers through ResultSet.
import { useEffect, useLayoutEffect, useMemo, useRef, useState } from 'preact/hooks';
import { isNumeric, type ResultSet } from './values';

const ROW = 26, HEAD = 40, OVERSCAN = 12;

export async function copyText(text: string) {
    try {
        await navigator.clipboard.writeText(text);
    } catch {
        const area = document.createElement('textarea');
        area.value = text;
        area.style.position = 'fixed';
        area.style.opacity = '0';
        document.body.append(area);
        area.select();
        document.execCommand('copy');
        area.remove();
    }
}

const tsv = (s: string) => /[\t\n\r"]/.test(s) ? '"' + s.replace(/"/g, '""') + '"' : s;

export interface GridApi {
    copySelection(withHeader?: boolean): Promise<number>;
    selectedRows(): number;
}

interface Props {
    set: ResultSet;
    apiRef?: { current: GridApi | null };
    onCopied?: (what: string) => void;
}

function initialWidths(set: ResultSet): number[] {
    const sample = Math.min(set.length, 200);
    return set.fields.map((f, c) => {
        let chars = Math.max(f.name.length + 2, f.type.length * 0.85);
        for (let r = 0; r < sample; r++) {
            const v = set.get(r, c);
            const len = v === null ? 4 : set.text(r, c).length;
            if (len > chars) chars = len;
        }
        return Math.round(Math.min(380, Math.max(72, chars * 7.3 + 26)));
    });
}

export function Grid({ set, apiRef, onCopied }: Props) {
    const scroller = useRef<HTMLDivElement>(null);
    const [view, setView] = useState({ top: 0, height: 400 });
    const [widths, setWidths] = useState<number[]>(() => initialWidths(set));
    const [cell, setCell] = useState<{ r: number; c: number } | null>(null);
    const [rows, setRows] = useState<Set<number>>(new Set());
    const [anchor, setAnchor] = useState<number | null>(null);
    const [menu, setMenu] = useState<{ x: number; y: number; r: number; c: number } | null>(null);
    const numeric = useMemo(() => set.kinds.map(isNumeric), [set]);
    const rnWidth = Math.max(44, String(set.length).length * 8 + 22);

    useEffect(() => {
        setWidths(initialWidths(set));
        setCell(null);
        setRows(new Set());
        setAnchor(null);
        scroller.current?.scrollTo({ top: 0, left: 0 });
    }, [set]);

    useLayoutEffect(() => {
        const el = scroller.current!;
        const measure = () => setView({ top: el.scrollTop, height: el.clientHeight });
        measure();
        const ro = new ResizeObserver(measure);
        ro.observe(el);
        return () => ro.disconnect();
    }, []);

    // set.length grows while batches stream in.
    const length = set.length;
    const first = Math.max(0, Math.floor((view.top - HEAD) / ROW) - OVERSCAN);
    const last = Math.min(length, Math.ceil((view.top + view.height) / ROW) + OVERSCAN);
    const total = widths.reduce((a, b) => a + b, 0) + rnWidth;

    let frame = 0;
    const onScroll = () => {
        cancelAnimationFrame(frame);
        frame = requestAnimationFrame(() => {
            const el = scroller.current;
            if (el) setView({ top: el.scrollTop, height: el.clientHeight });
        });
    };

    const ordered = () => rows.size ? [...rows].sort((a, b) => a - b) : cell ? [cell.r] : [];

    const copy = async (withHeader = false, only?: { r: number; c: number }) => {
        let text: string, n = 1;
        if (only) {
            text = set.text(only.r, only.c);
        } else if (!rows.size && cell) {
            text = set.text(cell.r, cell.c);
        } else {
            const list = ordered();
            n = list.length;
            const lines = list.map(r => set.fields.map((_, c) => tsv(set.text(r, c))).join('\t'));
            if (withHeader) lines.unshift(set.fields.map(f => tsv(f.name)).join('\t'));
            text = lines.join('\n');
        }
        await copyText(text);
        onCopied?.(only || (!rows.size && cell) ? 'Copied value' : `Copied ${n.toLocaleString('en-US')} row${n === 1 ? '' : 's'}`);
        return n;
    };

    if (apiRef) apiRef.current = { copySelection: h => copy(h), selectedRows: () => rows.size };

    const scrollInto = (r: number) => {
        const el = scroller.current!;
        const y = HEAD + r * ROW;
        if (y < el.scrollTop + HEAD) el.scrollTop = y - HEAD;
        else if (y + ROW > el.scrollTop + el.clientHeight) el.scrollTop = y + ROW - el.clientHeight;
    };

    const onKey = (e: KeyboardEvent) => {
        const mod = e.metaKey || e.ctrlKey;
        if (mod && e.key.toLowerCase() === 'c') { e.preventDefault(); void copy(e.shiftKey); return; }
        if (mod && e.key.toLowerCase() === 'a') {
            e.preventDefault();
            setRows(new Set(Array.from({ length }, (_, i) => i)));
            return;
        }
        if (e.key === 'Escape') { setRows(new Set()); setMenu(null); return; }
        if (!cell) return;
        const move: Record<string, [number, number]> = { ArrowDown: [1, 0], ArrowUp: [-1, 0], ArrowLeft: [0, -1], ArrowRight: [0, 1] };
        const d = move[e.key];
        if (d) {
            e.preventDefault();
            const r = Math.max(0, Math.min(length - 1, cell.r + d[0]));
            const c = Math.max(0, Math.min(set.fields.length - 1, cell.c + d[1]));
            setCell({ r, c });
            if (!e.shiftKey) setRows(new Set());
            scrollInto(r);
        }
    };

    const clickRow = (r: number, e: MouseEvent) => {
        const next = new Set(e.metaKey || e.ctrlKey ? rows : []);
        if (e.shiftKey && anchor !== null) {
            for (let i = Math.min(anchor, r); i <= Math.max(anchor, r); i++) next.add(i);
        } else if ((e.metaKey || e.ctrlKey) && next.has(r)) next.delete(r);
        else next.add(r);
        if (!e.shiftKey) setAnchor(r);
        setRows(next);
        setCell({ r, c: cell?.c ?? 0 });
    };

    const startResize = (c: number, e: PointerEvent) => {
        e.preventDefault();
        e.stopPropagation();
        const x0 = e.clientX, w0 = widths[c];
        const target = e.currentTarget as HTMLElement;
        target.setPointerCapture(e.pointerId);
        const move = (ev: PointerEvent) => setWidths(w => w.map((v, i) => i === c ? Math.max(48, w0 + ev.clientX - x0) : v));
        const up = () => { target.removeEventListener('pointermove', move); target.removeEventListener('pointerup', up); };
        target.addEventListener('pointermove', move);
        target.addEventListener('pointerup', up);
    };

    const autoFit = (c: number) => {
        let chars = set.fields[c].name.length + 2;
        const sample = Math.min(length, 2000);
        for (let r = 0; r < sample; r++) chars = Math.max(chars, set.text(r, c).length);
        setWidths(w => w.map((v, i) => i === c ? Math.min(900, Math.max(72, chars * 7.3 + 26)) : v));
    };

    const body = [];
    for (let r = first; r < last; r++) {
        const selected = rows.has(r);
        body.push(
            <div class={'tr' + (selected ? ' sel' : '') + (r % 2 ? ' odd' : '')} role="row" aria-rowindex={r + 2} key={r}
                style={{ top: HEAD + r * ROW + 'px', width: total + 'px' }}>
                <div class="rn" role="rowheader" style={{ width: rnWidth + 'px' }} onMouseDown={e => clickRow(r, e)}>{r + 1}</div>
                {set.fields.map((_, c) => {
                    const v = set.get(r, c);
                    const active = cell && cell.r === r && cell.c === c;
                    let content: preact.ComponentChildren;
                    if (v === null) content = <span class="null">NULL</span>;
                    else {
                        const t = set.text(r, c);
                        content = t === '' ? <span class="empty">''</span> : t.length > 400 ? t.slice(0, 400) + '…' : t.replace(/[\r\n]+/g, '↵');
                    }
                    return <div role="gridcell" key={c} class={'td' + (numeric[c] ? ' num' : '') + (active ? ' active' : '') + (set.kinds[c] === 'bool' ? ' bool' : '')}
                        style={{ width: widths[c] + 'px' }}
                        onMouseDown={e => { if (e.button === 0) { setCell({ r, c }); if (!e.shiftKey && !e.metaKey && !e.ctrlKey) setRows(new Set()); } }}
                        onDblClick={() => void copy(false, { r, c })}
                        onContextMenu={e => { e.preventDefault(); setCell({ r, c }); setMenu({ x: e.clientX, y: e.clientY, r, c }); }}
                    >{content}</div>;
                })}
            </div>,
        );
    }

    return (
        <div class="grid" tabIndex={0} onKeyDown={onKey} role="grid" aria-rowcount={length + 1} aria-colcount={set.fields.length}
            aria-label="Query results" onBlur={() => setTimeout(() => setMenu(null), 150)}>
            <div class="grid-scroll" ref={scroller} onScroll={onScroll}>
                <div class="grid-inner" style={{ width: total + 'px', height: HEAD + length * ROW + 'px' }}>
                    <div class="thead" role="row" style={{ width: total + 'px' }}>
                        <div class="rn rn-head" style={{ width: rnWidth + 'px' }} title="Select all rows"
                            onMouseDown={() => setRows(rows.size === length ? new Set() : new Set(Array.from({ length }, (_, i) => i)))}>#</div>
                        {set.fields.map((f, c) => (
                            <div role="columnheader" key={c} class={'th' + (numeric[c] ? ' num' : '')} style={{ width: widths[c] + 'px' }} title={`${f.name} · ${f.type}`}>
                                <span class="th-name">{f.name}</span>
                                <span class="th-type">{f.type.toLowerCase()}</span>
                                <span class="resize" onPointerDown={e => startResize(c, e)} onDblClick={() => autoFit(c)} aria-hidden="true" />
                            </div>
                        ))}
                    </div>
                    {body}
                </div>
            </div>
            {menu && (
                <div class="menu context" style={{ left: Math.min(menu.x, innerWidth - 220) + 'px', top: Math.min(menu.y, innerHeight - 160) + 'px' }}
                    onMouseDown={e => e.preventDefault()}>
                    <button onClick={() => { void copy(false, { r: menu.r, c: menu.c }); setMenu(null); }}>Copy value</button>
                    <button onClick={() => { if (!rows.size) setRows(new Set([menu.r])); void copyRows(menu.r); setMenu(null); }}>
                        Copy {rows.size > 1 ? `${rows.size} rows` : 'row'}</button>
                    <button onClick={() => { void copyRows(menu.r, true); setMenu(null); }}>Copy with header</button>
                    <button onClick={() => { void copyText(set.fields[menu.c].name); onCopied?.('Copied column name'); setMenu(null); }}>Copy column name</button>
                </div>
            )}
        </div>
    );

    async function copyRows(r: number, header = false) {
        const list = rows.size ? ordered() : [r];
        const lines = list.map(i => set.fields.map((_, c) => tsv(set.text(i, c))).join('\t'));
        if (header) lines.unshift(set.fields.map(f => tsv(f.name)).join('\t'));
        await copyText(lines.join('\n'));
        onCopied?.(`Copied ${list.length.toLocaleString('en-US')} row${list.length === 1 ? '' : 's'}`);
    }
}
