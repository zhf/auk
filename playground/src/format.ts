// Whitespace-only SQL formatter. It uppercases unquoted keywords and moves
// clauses onto their own lines. Strings, quoted names and comments are kept
// byte for byte, so the statement means the same thing before and after.
import { KEYWORDS, tokenize, type Token } from './sql';

const KW = new Set([...KEYWORDS, 'ilike', 'window', 'using', 'lateral', 'recursive', 'boolean', 'bigint',
    'integer', 'double', 'decimal', 'varchar', 'text', 'hugeint', 'float', 'timestamptz', 'precision', 'any']);

// Multi-word clause starters, longest first.
const CLAUSES = [
    ['group', 'by'], ['order', 'by'], ['partition', 'by'], ['union', 'all'],
    ['left', 'outer', 'join'], ['right', 'outer', 'join'], ['full', 'outer', 'join'],
    ['left', 'join'], ['right', 'join'], ['full', 'join'], ['inner', 'join'], ['cross', 'join'],
    ['semi', 'join'], ['anti', 'join'], ['left', 'semi', 'join'], ['left', 'anti', 'join'],
    ['select', 'distinct'],
    ['select'], ['from'], ['where'], ['having'], ['qualify'], ['limit'], ['offset'], ['join'], ['union'], ['with'],
    ['window'],
].sort((a, b) => b.length - a.length);

const LIST_CLAUSES = new Set(['select', 'select distinct', 'group by', 'order by']);

interface Frame { indent: number; list: boolean; sub: boolean; clause: string }

export function formatSQL(sql: string): string {
    const all = tokenize(sql);
    const tokens = all.filter(t => t.type !== 'ws');
    // Preserve comments, but remember whether a comment stood on its own line.
    const ownLine = new Set<Token>();
    for (let i = 0; i < all.length; i++) {
        const t = all[i];
        if (t.type !== 'comment') continue;
        const prev = all[i - 1];
        if (!prev || (prev.type === 'ws' && prev.text.includes('\n'))) ownLine.add(t);
    }
    const lower = (t?: Token) => t && t.type === 'word' ? t.text.toLowerCase() : '';
    const out: string[] = [];
    let line = '';
    const stack: Frame[] = [{ indent: 0, list: false, sub: false, clause: '' }];
    const top = () => stack[stack.length - 1];
    const newline = (indent: number) => {
        if (line.trim()) out.push(line.replace(/\s+$/, ''));
        line = '  '.repeat(indent);
    };
    let prev: Token | null = null;
    let caseDepth = 0;

    const space = (t: Token) => {
        if (!prev || !line.trim()) return '';
        const p = prev.text, c = t.text;
        if (c === ',' || c === ')' || c === '.' || c === '::' || c === ';') return '';
        if (p === '(' || p === '.' || p === '::') return '';
        if (c === '(' && (prev.type === 'word' || prev.type === 'quoted') &&
            !['in', 'as', 'and', 'or', 'not', 'exists', 'on', 'from', 'join', 'over', 'filter', 'all', 'any', 'then',
              'else', 'when', 'where', 'select', 'by'].includes(lower(prev))) return '';
        if (p === '-' && unary) return '';
        return ' ';
    };
    let unary = false;

    for (let i = 0; i < tokens.length; i++) {
        const t = tokens[i];
        if (t.type === 'comment') {
            if (ownLine.has(t)) newline(top().indent);
            line += (line.trim() ? ' ' : '') + t.text;
            if (t.text.startsWith('--')) newline(top().indent);
            prev = null;
            continue;
        }
        const word = lower(t);
        // Detect a clause keyword sequence at this position.
        let clause: string[] | undefined;
        if (t.type === 'word' && caseDepth === 0) {
            clause = CLAUSES.find(seq => seq.every((w, k) => lower(tokens[i + k]) === w));
            // "ORDER BY" inside OVER (...) and "UNION" spellings are fine; "BY" alone is not a clause.
            if (clause && clause[0] === 'partition') clause = undefined;
            if (clause && top().sub === false && stack.length > 1 && !['select', 'with'].includes(clause[0]) &&
                top().clause === 'over') clause = undefined;
        }
        if (word === 'case') caseDepth++;
        if (word === 'end' && caseDepth > 0) caseDepth--;

        if (clause) {
            const name = clause.join(' ');
            const frame = top();
            if (!(out.length === 0 && !line.trim())) newline(frame.indent);
            line += clause.map(w => w.toUpperCase()).join(' ');
            frame.clause = name;
            frame.list = LIST_CLAUSES.has(name);
            i += clause.length - 1;
            prev = tokens[i];
            unary = false;
            if (frame.list && name !== 'order by' && name !== 'group by') {
                newline(frame.indent + 1);
                prev = null;
            }
            continue;
        }

        if (t.text === '(') {
            const isSub = ['select', 'with', 'values'].includes(lower(tokens[i + 1]));
            const isOver = lower(prev ?? undefined) === 'over';
            line += space(t) + '(';
            stack.push({ indent: top().indent + (isSub ? 1 : 0), list: false, sub: isSub, clause: isOver ? 'over' : '' });
            prev = t;
            unary = true;
            if (isSub) { newline(top().indent); prev = null; }
            continue;
        }
        if (t.text === ')') {
            const frame = stack.length > 1 ? stack.pop()! : top();
            if (frame.sub) newline(top().indent);
            line += (frame.sub ? '' : space(t)) + ')';
            prev = t;
            unary = false;
            continue;
        }
        if (t.text === ',') {
            line += ',';
            prev = t;
            unary = true;
            const frame = top();
            if (frame.list && frame.clause.startsWith('select')) { newline(frame.indent + 1); prev = null; }
            else if (frame.clause === 'with' && stack.length === 1) { newline(frame.indent); prev = null; }
            continue;
        }
        if (t.text === ';') {
            line += ';';
            newline(0);
            prev = null;
            continue;
        }
        const s = space(t);
        let text = t.text;
        if (t.type === 'word' && KW.has(word)) text = t.text.toUpperCase();
        // Break long boolean conditions at top-level AND/OR in WHERE, HAVING and QUALIFY.
        if ((word === 'and' || word === 'or') && ['where', 'having', 'qualify', 'on'].includes(top().clause) &&
            !top().sub && lower(tokens[i - 2]) !== 'between' && line.length > 60) {
            newline(top().indent + 1);
            line += text;
        } else {
            line += s + text;
        }
        unary = t.type === 'punct' && !['::', ')'].includes(t.text) ||
            (t.type === 'word' && KW.has(word) && !['null', 'true', 'false', 'end'].includes(word));
        prev = t;
    }
    newline(0);
    return out.join('\n') + '\n';
}
