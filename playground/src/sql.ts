// Lexical helpers for the editor. They locate statements, placeholders and
// error positions without changing the SQL that Auk receives.
export type TokenType = 'ws' | 'comment' | 'string' | 'quoted' | 'word' | 'number' | 'param' | 'punct';
export interface Token { type: TokenType; start: number; end: number; text: string }

const PUNCT = ['::', '<=', '>=', '<>', '!=', '==', '//', '||'];

export function tokenize(sql: string): Token[] {
    const out: Token[] = [];
    let i = 0;
    const push = (type: TokenType, start: number) => out.push({ type, start, end: i, text: sql.slice(start, i) });
    while (i < sql.length) {
        const start = i, c = sql[i];
        if (/\s/.test(c)) {
            while (i < sql.length && /\s/.test(sql[i])) i++;
            push('ws', start);
        } else if (c === '-' && sql[i + 1] === '-') {
            while (i < sql.length && sql[i] !== '\n') i++;
            push('comment', start);
        } else if (c === '/' && sql[i + 1] === '*') {
            const end = sql.indexOf('*/', i + 2);
            i = end < 0 ? sql.length : end + 2;
            push('comment', start);
        } else if (c === "'" || c === '"') {
            i++;
            while (i < sql.length) {
                if (sql[i] === c) {
                    if (sql[i + 1] === c) { i += 2; continue; }
                    i++;
                    break;
                }
                i++;
            }
            push(c === "'" ? 'string' : 'quoted', start);
        } else if (/[0-9]/.test(c) || (c === '.' && /[0-9]/.test(sql[i + 1] ?? ''))) {
            while (i < sql.length && /[0-9._]/.test(sql[i])) i++;
            if (/[eE]/.test(sql[i] ?? '') && /[-+0-9]/.test(sql[i + 1] ?? '')) {
                i += 2;
                while (i < sql.length && /[0-9]/.test(sql[i])) i++;
            }
            push('number', start);
        } else if (/[\p{L}_$]/u.test(c)) {
            while (i < sql.length && /[\p{L}\p{N}_$]/u.test(sql[i])) i++;
            push('word', start);
        } else if (c === '?') {
            i++;
            push('param', start);
        } else {
            const two = sql.slice(i, i + 2);
            i += PUNCT.includes(two) ? 2 : 1;
            push('punct', start);
        }
    }
    return out;
}

export interface Statement { start: number; end: number; text: string }

// Split on top-level semicolons. Strings, identifiers and comments are opaque.
export function statements(sql: string): Statement[] {
    const result: Statement[] = [];
    let start = 0;
    const flush = (end: number) => {
        const raw = sql.slice(start, end);
        const lead = raw.length - raw.trimStart().length;
        const text = raw.trim();
        if (tokenize(text).some(t => t.type !== 'ws' && t.type !== 'comment'))
            result.push({ start: start + lead, end: start + lead + text.length, text });
    };
    for (const t of tokenize(sql)) {
        if (t.type === 'punct' && t.text === ';') {
            flush(t.start);
            start = t.end;
        }
    }
    flush(sql.length);
    return result;
}

// The statement containing the cursor, or the nearest one before it.
export function statementAt(sql: string, pos: number): Statement | null {
    const all = statements(sql);
    if (!all.length) return null;
    let best = all[0];
    for (const s of all) if (s.start <= pos) best = s;
    for (const s of all) if (pos >= s.start && pos <= s.end) return s;
    return best;
}

export const placeholders = (sql: string) => tokenize(sql).filter(t => t.type === 'param').length;

// Auk reports byte offsets into the UTF-8 SQL text.
export function byteToIndex(text: string, byte: number): number {
    let bytes = 0;
    for (let i = 0; i < text.length; i++) {
        if (bytes >= byte) return i;
        const cp = text.codePointAt(i)!;
        bytes += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (cp >= 0x10000) i++;
    }
    return text.length;
}

// Range to underline for an error offset: the token at the offset, or the
// previous token when the offset falls on whitespace or the end of input.
export function errorRange(text: string, index: number): { from: number; to: number } {
    const tokens = tokenize(text).filter(t => t.type !== 'ws');
    let hit = tokens.find(t => index >= t.start && index < t.end);
    if (!hit) hit = [...tokens].reverse().find(t => t.end <= index);
    if (!hit) return { from: 0, to: Math.min(text.length, 1) };
    return { from: hit.start, to: hit.end };
}

export function lineCol(text: string, index: number): { line: number; col: number } {
    const before = text.slice(0, index).split('\n');
    return { line: before.length, col: before[before.length - 1].length + 1 };
}

export const quoteIdent = (name: string) =>
    /^[A-Za-z_][A-Za-z0-9_]*$/.test(name) && !RESERVED.has(name.toUpperCase()) ? name : '"' + name.replace(/"/g, '""') + '"';

export const KEYWORDS = ('select from where group by order having limit offset qualify with as on join inner left ' +
    'right full outer cross semi anti union all distinct case when then else end and or not is null true false in ' +
    'between like exists cast asc desc nulls first last over partition rows range unbounded preceding following ' +
    'current row filter explain values extract year date timestamp interval').split(' ');

const RESERVED = new Set(KEYWORDS.map(k => k.toUpperCase()));

export const TYPES = ['bigint', 'integer', 'hugeint', 'double', 'float', 'boolean', 'text', 'varchar', 'date',
    'timestamp', 'timestamptz', 'decimal'];

export const FUNCTIONS = ['count', 'sum', 'avg', 'min', 'max', 'first', 'last', 'stddev', 'stddev_samp',
    'stddev_pop', 'coalesce', 'abs', 'substr', 'substring', 'year', 'row_number', 'rank', 'dense_rank', 'lag',
    'lead', 'range', 'generate_series'];
