// Auk SQL highlighting and schema-aware completion for CodeMirror, built on
// the playground's own tokenizer instead of a full SQL grammar.
import { StreamLanguage, type StringStream } from '@codemirror/language';
import type { Completion, CompletionContext, CompletionResult } from '@codemirror/autocomplete';
import type { Source } from './engine';
import { FUNCTIONS, KEYWORDS, TYPES, tokenize, statementAt } from './sql';

const KW = new Set(KEYWORDS);
const TY = new Set(TYPES.concat(['precision', 'varchar']));
const FN = new Set(FUNCTIONS);
const ATOMS = new Set(['null', 'true', 'false']);

interface State { comment: boolean }

export const aukLanguage = StreamLanguage.define<State>({
    name: 'auk-sql',
    startState: () => ({ comment: false }),
    token(stream: StringStream, state: State) {
        if (state.comment) {
            if (stream.skipTo('*/')) { stream.next(); stream.next(); state.comment = false; } else stream.skipToEnd();
            return 'comment';
        }
        if (stream.eatSpace()) return null;
        if (stream.match('--')) { stream.skipToEnd(); return 'comment'; }
        if (stream.match('/*')) { state.comment = true; return 'comment'; }
        const ch = stream.peek()!;
        if (ch === "'" || ch === '"') {
            stream.next();
            for (;;) {
                const c = stream.next();
                if (c === undefined) break;
                if (c === ch) { if (stream.peek() === ch) { stream.next(); continue; } break; }
            }
            return ch === "'" ? 'string' : 'propertyName';
        }
        if (stream.match(/^-?(\d+(\.\d*)?|\.\d+)([eE][-+]?\d+)?/)) return 'number';
        if (stream.match(/^[\p{L}_$][\p{L}\p{N}_$]*/u)) {
            const w = stream.current().toLowerCase();
            if (ATOMS.has(w)) return 'atom';
            if (TY.has(w)) return 'typeName';
            if (FN.has(w) && stream.match(/^\s*\(/, false)) return 'variableName.special';
            if (KW.has(w)) return 'keyword';
            return 'variableName';
        }
        if (stream.match(/^(::|<=|>=|<>|!=|==|\/\/|\|\||[-+*/%<>=])/)) return 'operator';
        if (stream.match('?')) return 'atom';
        stream.next();
        return 'punctuation';
    },
    blankLine() {},
    languageData: { commentTokens: { line: '--', block: { open: '/*', close: '*/' } }, closeBrackets: { brackets: ['(', "'", '"'] } },
});

// Map aliases and table names used in the current statement to sources.
function aliases(sql: string, sources: Map<string, Source>): Map<string, Source> {
    const out = new Map<string, Source>();
    const t = tokenize(sql).filter(x => x.type !== 'ws' && x.type !== 'comment');
    const name = (x?: { type: string; text: string }) => !x ? '' : x.type === 'quoted' ? x.text.slice(1, -1).replace(/""/g, '"') : x.text;
    for (let i = 0; i < t.length; i++) {
        const w = t[i].text.toLowerCase();
        if (w !== 'from' && w !== 'join' && !(t[i].text === ',' && inFrom(t, i))) continue;
        const tableTok = t[i + 1];
        if (!tableTok || (tableTok.type !== 'word' && tableTok.type !== 'quoted')) continue;
        const src = [...sources.values()].find(s => s.name.toLowerCase() === name(tableTok).toLowerCase());
        if (!src) continue;
        out.set(src.name.toLowerCase(), src);
        let j = i + 2;
        if (t[j]?.text.toLowerCase() === 'as') j++;
        const a = t[j];
        if (a && (a.type === 'word' || a.type === 'quoted') && !KW.has(a.text.toLowerCase())) out.set(name(a).toLowerCase(), src);
    }
    return out;
}

function inFrom(t: { text: string }[], i: number): boolean {
    let depth = 0;
    for (let k = i - 1; k >= 0; k--) {
        const w = t[k].text.toLowerCase();
        if (w === ')') depth++;
        else if (w === '(') { if (depth === 0) return false; depth--; }
        else if (depth === 0 && w === 'from') return true;
        else if (depth === 0 && ['select', 'where', 'group', 'order', 'on', 'having', 'limit'].includes(w)) return false;
    }
    return false;
}

const ident = (n: string) => /^[A-Za-z_][A-Za-z0-9_]*$/.test(n) && !KW.has(n.toLowerCase()) ? n : '"' + n.replace(/"/g, '""') + '"';

export function completions(getSources: () => Source[]) {
    const keywordOptions: Completion[] = KEYWORDS.map(k => ({ label: k.toUpperCase(), type: 'keyword', boost: -2 }))
        .concat(['GROUP BY', 'ORDER BY', 'PARTITION BY', 'UNION ALL', 'LEFT JOIN', 'ANTI JOIN', 'IS NOT NULL', 'NULLS LAST', 'COUNT(DISTINCT ']
            .map(k => ({ label: k, type: 'keyword', boost: -1 })));
    const fnOptions: Completion[] = FUNCTIONS.map(f => ({ label: f.toUpperCase(), type: 'function', apply: f.toUpperCase() + '(', boost: -1, detail: 'function' }));
    const typeOptions: Completion[] = TYPES.map(t => ({ label: t.toUpperCase(), type: 'type', boost: -3 }));

    return (ctx: CompletionContext): CompletionResult | null => {
        const sources = new Map(getSources().map(s => [s.name.toLowerCase(), s]));
        const dotted = ctx.matchBefore(/("(?:[^"]|"")+"|[\p{L}_$][\p{L}\p{N}_$]*)\.("?[\p{L}\p{N}_$]*)$/u);
        const doc = ctx.state.doc.toString();
        const stmt = statementAt(doc, ctx.pos);
        const scope = aliases(stmt?.text ?? doc, sources);
        if (dotted) {
            const dot = dotted.text.lastIndexOf('.');
            let q = dotted.text.slice(0, dot);
            if (q.startsWith('"')) q = q.slice(1, -1).replace(/""/g, '"');
            const src = scope.get(q.toLowerCase()) ?? sources.get(q.toLowerCase());
            if (!src) return null;
            return {
                from: dotted.from + dot + 1,
                options: src.fields.map(f => ({ label: ident(f.name), type: 'property', detail: f.type.toLowerCase() })),
                validFor: /^"?[\p{L}\p{N}_$]*$/u,
            };
        }
        const word = ctx.matchBefore(/[\p{L}_$][\p{L}\p{N}_$]*$/u);
        if (!word && !ctx.explicit) return null;
        // Skip completion inside strings and comments.
        const before = doc.slice(stmt?.start ?? 0, ctx.pos);
        const toks = tokenize(before);
        const last = toks[toks.length - 1];
        const quotes = (t: string, q: string) => t.split(q).length - 1;
        if (last && ((last.type === 'comment' && (last.text.startsWith('--') || !last.text.endsWith('*/'))) ||
            (last.type === 'string' && quotes(last.text, "'") % 2 === 1))) return null;
        const inScope = new Set(scope.values());
        const tables: Completion[] = [...sources.values()].map(s => ({
            label: ident(s.name), type: 'class', boost: 2,
            detail: s.rows !== null ? `${s.rows.toLocaleString('en-US')} rows` : 'table',
        }));
        const columns: Completion[] = [];
        const seen = new Set<string>();
        for (const s of (inScope.size ? inScope : new Set(sources.values()))) {
            for (const f of s.fields) {
                const key = f.name.toLowerCase();
                if (seen.has(key)) continue;
                seen.add(key);
                columns.push({ label: ident(f.name), type: 'property', detail: `${f.type.toLowerCase()} · ${s.name}`, boost: inScope.size ? 3 : 0 });
            }
        }
        const prev = toks.filter(x => x.type !== 'ws').slice(word ? -2 : -1)[0]?.text.toLowerCase();
        const wantsTable = prev === 'from' || prev === 'join';
        return {
            from: word ? word.from : ctx.pos,
            options: wantsTable ? tables : [...columns, ...tables, ...fnOptions, ...keywordOptions, ...typeOptions],
            validFor: /^[\p{L}\p{N}_$]*$/u,
        };
    };
}
