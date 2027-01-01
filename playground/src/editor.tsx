import { useEffect, useRef } from 'preact/hooks';
import { EditorState, StateEffect, StateField, type Extension } from '@codemirror/state';
import {
    EditorView, keymap, lineNumbers, highlightActiveLine, highlightActiveLineGutter, drawSelection,
    dropCursor, rectangularSelection, highlightSpecialChars, Decoration, type DecorationSet, placeholder,
} from '@codemirror/view';
import { defaultKeymap, history, historyKeymap, indentWithTab } from '@codemirror/commands';
import { bracketMatching, indentOnInput, syntaxHighlighting, foldKeymap } from '@codemirror/language';
import { closeBrackets, closeBracketsKeymap, autocompletion, completionKeymap } from '@codemirror/autocomplete';
import { classHighlighter } from '@lezer/highlight';
import type { Source } from './engine';
import { statementAt } from './sql';
import editorCss from './editor.css?inline';
import { aukLanguage, completions } from './lang';

export interface EditorApi {
    view: EditorView;
    target(): { from: number; text: string } | null;
    insert(text: string): void;
    replaceAll(text: string): void;
    markError(from: number, to: number, message: string): void;
    clearError(): void;
    flash(from: number, to: number): void;
    focus(): void;
}

// Error underline with the message as a native tooltip. A tiny replacement
// for @codemirror/lint, which would add 11 KB for a single diagnostic.
const errorEffect = StateEffect.define<{ from: number; to: number; message: string } | null>();
const errorField = StateField.define<DecorationSet>({
    create: () => Decoration.none,
    update(deco, tr) {
        deco = deco.map(tr.changes);
        if (tr.docChanged && (tr.isUserEvent('input') || tr.isUserEvent('delete'))) deco = Decoration.none;
        for (const e of tr.effects) if (e.is(errorEffect))
            deco = e.value ? Decoration.set([Decoration.mark({ class: 'cm-error-range', attributes: { title: e.value.message } })
                .range(e.value.from, e.value.to)]) : Decoration.none;
        return deco;
    },
    provide: f => EditorView.decorations.from(f),
});

const flashEffect = StateEffect.define<{ from: number; to: number } | null>();
const flashField = StateField.define<DecorationSet>({
    create: () => Decoration.none,
    update(deco, tr) {
        deco = deco.map(tr.changes);
        for (const e of tr.effects) if (e.is(flashEffect))
            deco = e.value ? Decoration.set([Decoration.mark({ class: 'cm-ran' }).range(e.value.from, e.value.to)]) : Decoration.none;
        return deco;
    },
    provide: f => EditorView.decorations.from(f),
});

const theme = EditorView.theme({
    '&': { height: '100%', fontSize: 'var(--editor-size)', backgroundColor: 'var(--editor-bg)', color: 'var(--text)' },
    '.cm-scroller': { fontFamily: 'var(--mono)', lineHeight: '1.6' },
    '.cm-content': { caretColor: 'var(--accent)', padding: '10px 0' },
    '.cm-gutters': { backgroundColor: 'var(--editor-bg)', color: 'var(--faint)', border: 'none', paddingLeft: '6px' },
    '.cm-lineNumbers .cm-gutterElement': { padding: '0 10px 0 6px', minWidth: '28px' },
    '.cm-activeLine': { backgroundColor: 'var(--active-line)' },
    '.cm-activeLineGutter': { backgroundColor: 'transparent', color: 'var(--muted)' },
    '&.cm-focused .cm-cursor': { borderLeftColor: 'var(--accent)', borderLeftWidth: '2px' },
    '&.cm-focused .cm-selectionBackground, .cm-selectionBackground, ::selection': { backgroundColor: 'var(--selection) !important' },
    '.cm-matchingBracket': { backgroundColor: 'var(--match)', outline: '1px solid var(--border-strong)', color: 'inherit' },
    '.cm-tooltip': { backgroundColor: 'var(--panel)', border: '1px solid var(--border-strong)', borderRadius: '6px', color: 'var(--text)', boxShadow: 'var(--shadow)' },
    '.cm-tooltip-autocomplete > ul': { fontFamily: 'var(--mono)', fontSize: '12.5px', maxHeight: '16em' },
    '.cm-tooltip-autocomplete > ul > li': { padding: '2px 8px !important' },
    '.cm-tooltip-autocomplete > ul > li[aria-selected]': { backgroundColor: 'var(--accent-soft)', color: 'var(--text)' },
    '.cm-completionDetail': { color: 'var(--muted)', fontStyle: 'normal', marginLeft: '1em' },
    '.cm-completionIcon': { opacity: '0.7' },
    '.cm-panels': { backgroundColor: 'var(--panel)', color: 'var(--text)', borderColor: 'var(--border)' },
    '.cm-searchMatch': { backgroundColor: 'var(--match)' },
    '.cm-placeholder': { color: 'var(--faint)' },
    '.cm-error-range': { textDecoration: 'underline wavy var(--danger) 1.5px', textUnderlineOffset: '3px', backgroundColor: 'var(--danger-soft)' },
    '.cm-ran': { backgroundColor: 'var(--accent-soft)', transition: 'background-color .6s' },
});

interface Props {
    tabId: string;
    value: string;
    rev?: number;
    sources: Source[];
    onChange: (tabId: string, sql: string) => void;
    onRun: () => void;
    onFormat: () => void;
    apiRef: { current: EditorApi | null };
}

export default function Editor({ tabId, value, rev, sources, onChange, onRun, onFormat, apiRef }: Props) {
    const host = useRef<HTMLDivElement>(null);
    const viewRef = useRef<EditorView | null>(null);
    const states = useRef(new Map<string, EditorState>());
    const sourcesRef = useRef(sources);
    sourcesRef.current = sources;
    const tabRef = useRef(tabId);
    const handlers = useRef({ onChange, onRun, onFormat });
    handlers.current = { onChange, onRun, onFormat };

    const extensions = (): Extension[] => [
        lineNumbers(), highlightActiveLineGutter(), highlightSpecialChars(), history(), drawSelection(), dropCursor(),
        EditorState.allowMultipleSelections.of(true), indentOnInput(), syntaxHighlighting(classHighlighter),
        bracketMatching(), closeBrackets(), rectangularSelection(),
        autocompletion({ activateOnTyping: true, icons: true, override: [completions(() => sourcesRef.current)] }),
        highlightActiveLine(), flashField, errorField,
        placeholder('Write a SELECT statement. ⌘/Ctrl + Enter runs the statement at the cursor.'),
        keymap.of([
            { key: 'Mod-Enter', run: () => { handlers.current.onRun(); return true; }, preventDefault: true },
            { key: 'Shift-Alt-f', run: () => { handlers.current.onFormat(); return true; } },
            ...closeBracketsKeymap, ...defaultKeymap, ...historyKeymap, ...foldKeymap,
            ...completionKeymap, indentWithTab,
        ]),
        aukLanguage,
        theme,
        EditorView.lineWrapping,
        EditorView.contentAttributes.of({ 'aria-label': 'SQL editor', spellcheck: 'false', autocapitalize: 'off', autocorrect: 'off' }),
        EditorView.updateListener.of(u => {
            if (!u.docChanged) return;
            handlers.current.onChange(tabRef.current, u.state.doc.toString());
        }),
    ];

    const create = (doc: string) => EditorState.create({ doc, extensions: extensions() });

    useEffect(() => {
        // CodeMirror styles go into constructable stylesheets inside a shadow
        // root. A strict CSP without 'unsafe-inline' allows these.
        const parent = document.createElement('div');
        parent.className = 'cm-host';
        let root: ShadowRoot | Document = document;
        if ('adoptedStyleSheets' in ShadowRoot.prototype && 'replaceSync' in CSSStyleSheet.prototype) {
            const shadow = host.current!.shadowRoot ?? host.current!.attachShadow({ mode: 'open' });
            const sheet = new CSSStyleSheet();
            sheet.replaceSync(editorCss);
            shadow.adoptedStyleSheets = [sheet];
            shadow.replaceChildren(parent);
            root = shadow;
        } else {
            // Older engines: light DOM with a style element (needs style-src 'unsafe-inline' under a strict CSP).
            const style = document.createElement('style');
            style.textContent = editorCss.replace(':host', '.editor');
            host.current!.replaceChildren(style, parent);
        }
        const view = new EditorView({ state: create(value), parent, root });
        viewRef.current = view;
        states.current.set(tabId, view.state);
        apiRef.current = {
            view,
            target() {
                const st = view.state;
                const sel = st.selection.main;
                if (!sel.empty) return { from: sel.from, text: st.sliceDoc(sel.from, sel.to) };
                const s = statementAt(st.doc.toString(), sel.head);
                return s ? { from: s.start, text: s.text } : null;
            },
            insert(text) {
                const sel = view.state.selection.main;
                view.dispatch({ changes: { from: sel.from, to: sel.to, insert: text },
                    selection: { anchor: sel.from + text.length }, scrollIntoView: true, userEvent: 'input' });
                view.focus();
            },
            replaceAll(text) {
                view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: text }, userEvent: 'input' });
            },
            markError(from, to, message) {
                const len = view.state.doc.length;
                const a = Math.max(0, Math.min(from, len)), b = Math.max(a, Math.min(to, len));
                view.dispatch({ effects: errorEffect.of({ from: a, to: b === a ? Math.min(len, a + 1) : b, message }) });
            },
            clearError() { view.dispatch({ effects: errorEffect.of(null) }); },
            flash(from, to) {
                const len = view.state.doc.length;
                if (from >= to || to > len) return;
                view.dispatch({ effects: flashEffect.of({ from, to }) });
                setTimeout(() => { if (viewRef.current === view) view.dispatch({ effects: flashEffect.of(null) }); }, 450);
            },
            focus() { view.focus(); },
        };
        return () => { view.destroy(); viewRef.current = null; apiRef.current = null; };
    }, []);

    // Each tab keeps its own editor state, including undo history.
    useEffect(() => {
        const view = viewRef.current;
        if (!view || tabRef.current === tabId) return;
        states.current.set(tabRef.current, view.state);
        tabRef.current = tabId;
        let next = states.current.get(tabId);
        if (!next || next.doc.toString() !== value) next = create(value);
        view.setState(next);
    }, [tabId]);

    // The editor owns its text. Only explicit replacements (history, tests)
    // bump `rev` and overwrite the document.
    useEffect(() => {
        const view = viewRef.current;
        if (!view || tabRef.current !== tabId || !rev) return;
        if (view.state.doc.toString() !== value)
            view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: value } });
    }, [rev]);

    return <div class="editor" ref={host} />;
}
