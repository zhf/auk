// Persistent playground state: settings, query tabs, history and the list of
// tables saved in the browser's Origin Private File System.
import { signal, effect, computed } from '@preact/signals';
import type { Field } from 'aukdb-wasm';
import { DEFAULT_SQL } from './examples';

const PREFIX = 'auk.playground.v1.';

function load<T>(key: string, fallback: T): T {
    try {
        const raw = localStorage.getItem(PREFIX + key);
        return raw === null ? fallback : { ...fallback, ...JSON.parse(raw) };
    } catch { return fallback; }
}
function loadArray<T>(key: string): T[] | null {
    try {
        const raw = localStorage.getItem(PREFIX + key);
        const v = raw === null ? null : JSON.parse(raw);
        return Array.isArray(v) ? v : null;
    } catch { return null; }
}
let frozen = false;
function persist(key: string, value: unknown) {
    if (frozen) return;
    try { localStorage.setItem(PREFIX + key, JSON.stringify(value)); } catch { /* quota or privacy mode */ }
}

export const MiB = 1024 * 1024;

export interface Settings {
    theme: 'system' | 'light' | 'dark';
    fontSize: number;
    previewLimit: number;
    maxBytes: number;
    prune: boolean;
    spill: boolean;
    scratch: 'memory' | 'opfs';
    threads: 1 | 2 | 3 | 4;
    autoCache: boolean;
    cacheBytes: number;
}

export const DEFAULT_SETTINGS: Settings = {
    theme: 'system', fontSize: 13, previewLimit: 10000, maxBytes: 64 * MiB, prune: true, spill: false,
    scratch: 'memory', threads: 1, autoCache: true, cacheBytes: 256 * MiB,
};

export interface Tab {
    id: string;
    title: string;
    sql: string;
    params?: { type: string; value: string; isNull?: boolean }[];
    // Bumped when something other than the editor replaces the SQL.
    rev?: number;
}

export interface HistoryEntry {
    id: string;
    sql: string;
    at: number;
    ms: number | null;
    rows: number | null;
    error?: string;
}

export interface SavedTable {
    name: string;
    kind: 'csv' | 'parquet';
    types?: string[];
    bytes: number | null;
    rows: number | null;
    fields: Field[];
    savedAt: number;
}

const firstVisit = localStorage.getItem(PREFIX + 'tabs') === null;
export const isFirstVisit = firstVisit;

export const uid = () => Math.random().toString(36).slice(2, 10);

export const settings = signal<Settings>(load('settings', DEFAULT_SETTINGS));
const storedTabs = load<{ tabs: Tab[]; active: string }>('tabs', { tabs: [], active: '' });
const initialTab: Tab = { id: uid(), title: 'Query 1', sql: DEFAULT_SQL };
export const tabs = signal<Tab[]>(storedTabs.tabs.length ? storedTabs.tabs : [initialTab]);
export const activeTab = signal<string>(tabs.value.some(t => t.id === storedTabs.active)
    ? storedTabs.active : tabs.value[0].id);
export const history = signal<HistoryEntry[]>(loadArray<HistoryEntry>('history') ?? []);
export const saved = signal<SavedTable[]>(loadArray<SavedTable>('saved') ?? []);
export const sidebarOpen = signal<boolean>(load('layout', { sidebar: true, split: 0.46, sideWidth: 264 }).sidebar);
export const split = signal<number>(load('layout', { sidebar: true, split: 0.46, sideWidth: 264 }).split);
export const sideWidth = signal<number>(load('layout', { sidebar: true, split: 0.46, sideWidth: 264 }).sideWidth);

export const current = computed(() => tabs.value.find(t => t.id === activeTab.value) ?? tabs.value[0]);

let timer = 0;
effect(() => {
    const value = { tabs: tabs.value, active: activeTab.value };
    clearTimeout(timer);
    timer = window.setTimeout(() => persist('tabs', value), 250);
});
effect(() => persist('settings', settings.value));
effect(() => persist('history', history.value));
effect(() => persist('saved', saved.value));
effect(() => persist('layout', { sidebar: sidebarOpen.value, split: split.value, sideWidth: sideWidth.value }));
window.addEventListener('pagehide', () => persist('tabs', { tabs: tabs.value, active: activeTab.value }));

export function updateTab(id: string, patch: Partial<Tab>) {
    tabs.value = tabs.value.map(t => t.id === id ? { ...t, ...patch } : t);
}

export function replaceSql(id: string, sql: string) {
    tabs.value = tabs.value.map(t => t.id === id ? { ...t, sql, rev: (t.rev ?? 0) + 1 } : t);
}

export function addTab(sql = '', title?: string): Tab {
    const used = new Set(tabs.value.map(t => t.title));
    let n = tabs.value.length + 1;
    while (used.has('Query ' + n)) n++;
    const tab: Tab = { id: uid(), title: title ?? 'Query ' + n, sql };
    tabs.value = [...tabs.value, tab];
    activeTab.value = tab.id;
    return tab;
}

export function closeTab(id: string) {
    const list = tabs.value;
    if (list.length === 1) {
        tabs.value = [{ ...list[0], sql: '' }];
        return;
    }
    const i = list.findIndex(t => t.id === id);
    tabs.value = list.filter(t => t.id !== id);
    if (activeTab.value === id) activeTab.value = tabs.value[Math.max(0, i - 1)].id;
}

export function record(entry: Omit<HistoryEntry, 'id' | 'at'>) {
    const list = history.value.filter(h => h.sql !== entry.sql);
    history.value = [{ ...entry, id: uid(), at: Date.now() }, ...list].slice(0, 200);
}

export function clearLocal() {
    frozen = true;
    for (const key of Object.keys(localStorage)) if (key.startsWith(PREFIX)) localStorage.removeItem(key);
}
