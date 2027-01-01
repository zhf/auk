// Lazily loaded SVG charts. Plot positions use JavaScript numbers; tooltips
// and the legend show the exact text of each cell from the result.
import { useEffect, useLayoutEffect, useMemo, useRef, useState } from 'preact/hooks';
import { isNumeric, toNumber, type Kind, type ResultSet } from './values';

export type ChartType = 'bar' | 'line' | 'scatter' | 'donut';
const MAX_POINTS = 5000, MAX_BARS = 120, MAX_SLICES = 9;
const COLORS = ['var(--c1)', 'var(--c2)', 'var(--c3)', 'var(--c4)', 'var(--c5)', 'var(--c6)', 'var(--c7)', 'var(--c8)'];
const temporal = (k: Kind) => k === 'date' || k === 'timestamp' || k === 'timestamptz' || k === 'timestamp_ns';

export function autoChart(set: ResultSet): { type: ChartType; x: number; y: number[] } | null {
    const kinds = set.kinds;
    const nums = kinds.map((k, i) => isNumeric(k) ? i : -1).filter(i => i >= 0);
    if (!nums.length || !set.length) return null;
    const cat = kinds.findIndex(k => k === 'text' || k === 'bool');
    const time = kinds.findIndex(temporal);
    const name = (i: number) => set.fields[i].name.toLowerCase();
    const monthLike = cat >= 0 && /month|date|day|year|week|period/.test(name(cat));
    if (time >= 0) return { type: 'line', x: time, y: nums.slice(0, 2) };
    if (cat >= 0) {
        const ys = nums.filter(i => !/(^|_)id$/.test(name(i)));
        const y = (ys.length ? ys : nums);
        // Prefer a column that looks like a measure, the last numeric column is often the total.
        const terms = ['revenue', 'total', 'amount', 'sum', 'units', 'orders', 'events', 'count'];
        const rank = (i: number) => { const k = terms.findIndex(t => name(i).includes(t)); return k < 0 ? terms.length : k; };
        const pick = [...y].sort((a, b) => rank(a) - rank(b))[0];
        return { type: monthLike ? 'line' : 'bar', x: cat, y: [pick] };
    }
    if (nums.length >= 2) return { type: set.length > 60 ? 'scatter' : 'line', x: nums[0], y: [nums[1]] };
    return { type: 'bar', x: -1, y: [nums[0]] };
}

function ticks(min: number, max: number, count = 5): number[] {
    if (min === max) { min -= 1; max += 1; }
    const span = max - min;
    const step0 = span / count;
    const mag = Math.pow(10, Math.floor(Math.log10(step0)));
    const step = [1, 2, 2.5, 5, 10].map(m => m * mag).find(s => span / s <= count) ?? mag * 10;
    const out: number[] = [];
    for (let v = Math.ceil(min / step) * step; v <= max + step * 1e-9; v += step) out.push(+v.toPrecision(12));
    return out;
}

const compact = (v: number) => {
    const a = Math.abs(v);
    if (a >= 1e9) return (v / 1e9).toFixed(a >= 1e10 ? 0 : 1) + 'B';
    if (a >= 1e6) return (v / 1e6).toFixed(a >= 1e7 ? 0 : 1) + 'M';
    if (a >= 1e4) return (v / 1e3).toFixed(a >= 1e5 ? 0 : 1) + 'k';
    return String(+v.toPrecision(6));
};

const dateLabel = (ms: number, span: number) => {
    const d = new Date(ms).toISOString();
    return span > 400 * 86400000 ? d.slice(0, 7) : span > 2 * 86400000 ? d.slice(0, 10) : d.slice(5, 16).replace('T', ' ');
};

interface Tip { x: number; y: number; lines: [string, string][] }

export function Chart({ set }: { set: ResultSet }) {
    const auto = useMemo(() => autoChart(set), [set]);
    const [type, setType] = useState<ChartType>(auto?.type ?? 'bar');
    const [x, setX] = useState(auto?.x ?? -1);
    const [y, setY] = useState<number[]>(auto?.y ?? []);
    const [size, setSize] = useState({ w: 640, h: 320 });
    const [tip, setTip] = useState<Tip | null>(null);
    const box = useRef<HTMLDivElement>(null);
    useEffect(() => {
        const a = autoChart(set);
        if (a) { setType(a.type); setX(a.x); setY(a.y); }
    }, [set]);
    useLayoutEffect(() => {
        const el = box.current;
        if (!el) return;
        const ro = new ResizeObserver(() => setSize({ w: el.clientWidth, h: Math.max(220, el.clientHeight) }));
        ro.observe(el);
        return () => ro.disconnect();
    }, []);

    const numericCols = set.kinds.map((k, i) => isNumeric(k) ? i : -1).filter(i => i >= 0);
    if (!auto) {
        return <div class="empty-state"><p>Charts need at least one numeric column and one row.</p></div>;
    }
    const n = Math.min(set.length, type === 'bar' ? MAX_BARS : type === 'donut' ? 1000 : MAX_POINTS);
    const xKind: Kind | null = x >= 0 ? set.kinds[x] : null;
    const label = (r: number) => x >= 0 ? set.text(r, x) : String(r + 1);
    const series = y.filter(c => c >= 0 && c < set.fields.length);

    const controls = (
        <div class="chart-controls">
            <div class="seg" role="radiogroup" aria-label="Chart type">
                {(['bar', 'line', 'scatter', 'donut'] as ChartType[]).map(t => (
                    <button role="radio" aria-checked={type === t} class={type === t ? 'on' : ''} onClick={() => setType(t)}>{t[0].toUpperCase() + t.slice(1)}</button>
                ))}
            </div>
            <label>{type === 'donut' ? 'Label' : 'X'}
                <select value={x} onChange={e => setX(Number((e.target as HTMLSelectElement).value))} aria-label="X axis column">
                    <option value={-1}>Row number</option>
                    {set.fields.map((f, i) => <option value={i}>{f.name}</option>)}
                </select>
            </label>
            <label>{type === 'donut' ? 'Value' : 'Y'}
                <select value={series[0] ?? ''} onChange={e => setY([Number((e.target as HTMLSelectElement).value), ...series.slice(1)])} aria-label="Y axis column">
                    {numericCols.map(i => <option value={i}>{set.fields[i].name}</option>)}
                </select>
            </label>
            {type !== 'donut' && type !== 'scatter' && (
                <label>Series 2
                    <select value={series[1] ?? -1} onChange={e => {
                        const v = Number((e.target as HTMLSelectElement).value);
                        setY(v < 0 ? series.slice(0, 1) : [series[0], v]);
                    }} aria-label="Second series">
                        <option value={-1}>None</option>
                        {numericCols.filter(i => i !== series[0]).map(i => <option value={i}>{set.fields[i].name}</option>)}
                    </select>
                </label>
            )}
            {set.length > n && <span class="muted small">Plotting the first {n.toLocaleString('en-US')} of {set.length.toLocaleString('en-US')} rows</span>}
        </div>
    );

    const W = size.w, H = Math.max(220, size.h - 4);
    let svg: preact.ComponentChildren = null;

    if (type === 'donut') {
        const c = series[0];
        const items: { label: string; value: number; exact: string }[] = [];
        for (let r = 0; r < n; r++) {
            const v = toNumber(set.get(r, c), set.kinds[c]);
            if (v !== null && v > 0) items.push({ label: label(r), value: v, exact: set.text(r, c) });
        }
        items.sort((a, b) => b.value - a.value);
        const top = items.slice(0, MAX_SLICES - 1);
        const rest = items.slice(MAX_SLICES - 1);
        if (rest.length) top.push({ label: `Other (${rest.length})`, value: rest.reduce((a, b) => a + b.value, 0), exact: '' });
        const sum = top.reduce((a, b) => a + b.value, 0);
        const R = Math.min(W * 0.32, H / 2 - 16), r0 = R * 0.58, cx = Math.min(W / 2, R + 24), cy = H / 2;
        let angle = -Math.PI / 2;
        svg = (
            <svg width={W} height={H} role="img" aria-label={`Donut chart of ${set.fields[c].name}`}>
                {top.map((it, i) => {
                    const a0 = angle, a1 = angle + (it.value / sum) * Math.PI * 2;
                    angle = a1;
                    const large = a1 - a0 > Math.PI ? 1 : 0;
                    const p = (a: number, rad: number) => `${cx + rad * Math.cos(a)},${cy + rad * Math.sin(a)}`;
                    const d = top.length === 1
                        ? `M${cx - R},${cy}a${R},${R} 0 1,0 ${2 * R},0a${R},${R} 0 1,0 ${-2 * R},0M${cx - r0},${cy}a${r0},${r0} 0 1,1 ${2 * r0},0a${r0},${r0} 0 1,1 ${-2 * r0},0`
                        : `M${p(a0, R)}A${R},${R} 0 ${large} 1 ${p(a1, R)}L${p(a1, r0)}A${r0},${r0} 0 ${large} 0 ${p(a0, r0)}Z`;
                    return <path d={d} fill={i === top.length - 1 && rest.length ? 'var(--faint)' : COLORS[i % COLORS.length]} class="slice"
                        fill-rule="evenodd"
                        onMouseMove={e => setTip({ x: e.offsetX, y: e.offsetY, lines: [[it.label, it.exact || compact(it.value)], ['Share', (it.value / sum * 100).toFixed(1) + '%']] })}
                        onMouseLeave={() => setTip(null)} />;
                })}
                <text x={cx} y={cy - 4} text-anchor="middle" class="donut-total">{compact(sum)}</text>
                <text x={cx} y={cy + 14} text-anchor="middle" class="axis-label">{set.fields[c].name}</text>
                {top.map((it, i) => (
                    <g transform={`translate(${cx + R + 28}, ${cy - top.length * 11 + i * 22})`}>
                        <rect width="10" height="10" y="-9" rx="2" fill={i === top.length - 1 && rest.length ? 'var(--faint)' : COLORS[i % COLORS.length]} />
                        <text x="16" class="legend">{it.label.length > 28 ? it.label.slice(0, 27) + '…' : it.label}</text>
                        <text x={Math.min(260, Math.max(150, W - (cx + R + 28) - 16))} class="legend num-label" text-anchor="end">{(it.value / sum * 100).toFixed(1)}%</text>
                    </g>
                ))}
            </svg>
        );
    } else {
        const m = { l: 64, r: 16, t: 14, b: type === 'bar' ? 64 : 36 };
        const iw = Math.max(40, W - m.l - m.r), ih = Math.max(40, H - m.t - m.b);
        const ys: number[] = [];
        const pts = series.map(c => {
            const out: { r: number; x: number; y: number }[] = [];
            for (let r = 0; r < n; r++) {
                const yv = toNumber(set.get(r, c), set.kinds[c]);
                const xv = type === 'bar' ? r : x >= 0 ? toNumber(set.get(r, x), set.kinds[x]) ?? (xKind === 'text' || xKind === 'bool' ? r : null) : r;
                if (yv === null || xv === null) continue;
                out.push({ r, x: (xKind === 'text' || xKind === 'bool') ? r : xv, y: yv });
                ys.push(yv);
            }
            return out;
        });
        const all = pts.flat();
        if (!all.length) return <div class="chart">{controls}<div class="empty-state"><p>No plottable values in the selected columns.</p></div></div>;
        let y0 = Math.min(0, ...ys), y1 = Math.max(0, ...ys);
        if (type === 'scatter' || type === 'line') { y0 = Math.min(...ys); y1 = Math.max(...ys); if (y0 > 0 && y0 / (y1 || 1) < 0.25) y0 = 0; }
        const yt = ticks(y0, y1);
        y0 = Math.min(y0, yt[0]); y1 = Math.max(y1, yt[yt.length - 1]);
        const sy = (v: number) => m.t + ih - (v - y0) / (y1 - y0 || 1) * ih;
        const categorical = type === 'bar' || xKind === 'text' || xKind === 'bool' || x < 0;
        const xs = all.map(p => p.x);
        const x0 = categorical ? 0 : Math.min(...xs), x1 = categorical ? n - 1 : Math.max(...xs);
        const band = iw / Math.max(1, n);
        const sx = (v: number) => categorical ? m.l + band * (v + 0.5) : m.l + (v - x0) / (x1 - x0 || 1) * iw;
        const xt = categorical ? [] : ticks(x0, x1, Math.max(2, Math.floor(iw / 110)));
        const every = Math.max(1, Math.ceil(n / Math.max(1, Math.floor(iw / 64))));
        const groups = series.length;
        const bw = Math.max(1, Math.min(48, band * 0.78 / groups));

        svg = (
            <svg width={W} height={H} role="img" aria-label={`${type} chart of ${series.map(c => set.fields[c].name).join(', ')}`}
                onMouseLeave={() => setTip(null)}>
                {yt.map(v => <g><line x1={m.l} x2={m.l + iw} y1={sy(v)} y2={sy(v)} class={v === 0 ? 'axis' : 'gridline'} />
                    <text x={m.l - 8} y={sy(v) + 4} text-anchor="end" class="axis-label">{compact(v)}</text></g>)}
                {categorical
                    ? Array.from({ length: n }, (_, r) => r).filter(r => r % every === 0).map(r => (
                        <text transform={`translate(${sx(r)}, ${m.t + ih + 14}) rotate(${type === 'bar' && n > 6 ? -35 : 0})`}
                            text-anchor={type === 'bar' && n > 6 ? 'end' : 'middle'} class="axis-label">{(() => { const t = label(r); return t.length > 16 ? t.slice(0, 15) + '…' : t; })()}</text>))
                    : xt.map(v => <text x={sx(v)} y={m.t + ih + 18} text-anchor="middle" class="axis-label">
                        {xKind && temporal(xKind) ? dateLabel(v, x1 - x0) : compact(v)}</text>)}
                {type === 'bar' && pts.map((list, s) => list.map(p => {
                    const top = sy(Math.max(0, p.y)), bottom = sy(Math.min(0, p.y));
                    return <rect x={sx(p.x) - (bw * groups) / 2 + s * bw} y={top} width={bw - (groups > 1 ? 1 : 0)} height={Math.max(1, bottom - top)}
                        rx="2" fill={COLORS[s]} class="bar"
                        onMouseMove={e => setTip({ x: e.offsetX, y: e.offsetY, lines: [[set.fields[x]?.name ?? '#', label(p.r)], ...series.map(c => [set.fields[c].name, set.text(p.r, c)] as [string, string])] })} />;
                }))}
                {type === 'line' && pts.map((list, s) => {
                    const sorted = categorical ? list : [...list].sort((a, b) => a.x - b.x);
                    return <g>
                        <path d={sorted.map((p, i) => `${i ? 'L' : 'M'}${sx(p.x).toFixed(1)},${sy(p.y).toFixed(1)}`).join('')} fill="none" stroke={COLORS[s]} stroke-width="2" stroke-linejoin="round" />
                        {sorted.length <= 120 && sorted.map(p => <circle cx={sx(p.x)} cy={sy(p.y)} r="3" fill={COLORS[s]} class="point"
                            onMouseMove={e => setTip({ x: e.offsetX, y: e.offsetY, lines: [[set.fields[x]?.name ?? '#', label(p.r)], ...series.map(c => [set.fields[c].name, set.text(p.r, c)] as [string, string])] })} />)}
                    </g>;
                })}
                {type === 'scatter' && pts.map((list, s) => list.map(p => (
                    <circle cx={sx(p.x)} cy={sy(p.y)} r={list.length > 1500 ? 2 : 3.5} fill={COLORS[s]} fill-opacity="0.7" class="point"
                        onMouseMove={e => setTip({ x: e.offsetX, y: e.offsetY, lines: [[set.fields[x]?.name ?? '#', label(p.r)], [set.fields[series[s]].name, set.text(p.r, series[s])]] })} />)))}
                <line x1={m.l} x2={m.l} y1={m.t} y2={m.t + ih} class="axis" />
            </svg>
        );
    }

    return (
        <div class="chart">
            {controls}
            {type !== 'donut' && series.length > 1 && (
                <div class="legend-row">{series.map((c, i) => <span><i style={{ background: COLORS[i] }} />{set.fields[c].name}</span>)}</div>
            )}
            <div class="chart-box" ref={box}>
                {svg}
                {tip && (
                    <div class="tip" style={{ left: Math.min(tip.x + 12, W - 200) + 'px', top: Math.max(0, tip.y - 10) + 'px' }}>
                        {tip.lines.map(([k, v]) => <div><span>{k}</span><b>{v}</b></div>)}
                    </div>
                )}
            </div>
        </div>
    );
}

export default Chart;
