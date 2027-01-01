import { render } from 'preact';
import './styles.css';
import { App } from './app';
import { boot, engine, metrics, runs, tables, status } from './controller';
import { tabs, activeTab, replaceSql } from './store';

render(<App />, document.getElementById('app')!);
void boot();

// Read-only hooks for the browser tests and the performance report.
Object.defineProperty(window, '__auk', {
    value: {
        engine, metrics, runs, tables, status, tabs, activeTab,
        setSql: (sql: string) => replaceSql(activeTab.value, sql),
        counters: () => ({ ...engine.counters, live: engine.live }),
        // Text of every cell in a tab's result, as the grid renders it.
        result(tabId = activeTab.value) {
            const r = runs.value[tabId];
            if (!r?.result) return r ? { status: r.status, error: r.error } : null;
            const set = r.result.set;
            const rows: (string | null)[][] = [];
            for (let i = 0; i < set.length; i++)
                rows.push(set.fields.map((_, c) => set.get(i, c) === null ? null : set.text(i, c)));
            return { status: r.status, fields: r.result.fields, rows, truncated: r.result.truncated,
                stats: r.result.stats, timing: r.result.timing };
        },
    },
});
