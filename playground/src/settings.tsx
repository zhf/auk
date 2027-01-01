import { useState } from 'preact/hooks';
import { Modal } from './import';
import { Icon } from './icons';
import { DEFAULT_SETTINGS, MiB, settings, saved, clearLocal, type Settings } from './store';
import { applyEngineSettings, engine, isolated, removeSaved, shareLink, privateTables, toast } from './controller';
import { copyText } from './grid';
import { current } from './store';

const threadsBuilt = true;

export function SettingsDialog({ onClose }: { onClose: () => void }) {
    const [draft, setDraft] = useState<Settings>({ ...settings.value });
    const set = <K extends keyof Settings>(k: K, v: Settings[K]) => setDraft(d => ({ ...d, [k]: v }));
    const opfs = typeof navigator !== 'undefined' && 'storage' in navigator && typeof navigator.storage.getDirectory === 'function';
    const restart = draft.threads !== engine.options.threads || draft.scratch !== engine.options.scratch || draft.cacheBytes !== engine.options.cacheBytes;

    const apply = async () => {
        settings.value = draft;
        onClose();
        if (restart) await applyEngineSettings();
    };

    return (
        <Modal title="Settings" onClose={onClose}>
            <div class="modal-body settings">
                <fieldset>
                    <legend>Appearance</legend>
                    <label class="field inline"><span>Theme</span>
                        <select value={draft.theme} onChange={e => set('theme', (e.target as HTMLSelectElement).value as Settings['theme'])}>
                            <option value="system">System</option><option value="light">Light</option><option value="dark">Dark</option>
                        </select></label>
                    <label class="field inline"><span>Editor font size</span>
                        <select value={draft.fontSize} onChange={e => set('fontSize', Number((e.target as HTMLSelectElement).value))}>
                            {[11, 12, 13, 14, 15, 16, 18].map(n => <option value={n}>{n}px</option>)}
                        </select></label>
                </fieldset>
                <fieldset>
                    <legend>Query execution</legend>
                    <label class="field inline"><span>Result preview limit</span>
                        <select value={draft.previewLimit} onChange={e => set('previewLimit', Number((e.target as HTMLSelectElement).value))}>
                            {[1000, 10000, 100000, 500000].map(n => <option value={n}>{n.toLocaleString('en-US')} rows</option>)}
                        </select></label>
                    <p class="help">Rows past the limit are not transferred. Exports stream the complete result.</p>
                    <label class="field inline"><span>Query memory budget</span>
                        <select value={draft.maxBytes} onChange={e => set('maxBytes', Number((e.target as HTMLSelectElement).value))}>
                            {[1, 4, 16, 64, 256, 1024].map(n => <option value={n * MiB}>{n >= 1024 ? n / 1024 + ' GiB' : n + ' MiB'}</option>)}
                        </select></label>
                    <p class="help">Operator workspace per query. Excludes inputs, cached columns and returned batches.</p>
                    <label class="check"><input type="checkbox" checked={draft.prune} onChange={e => set('prune', (e.target as HTMLInputElement).checked)} />
                        Block pruning <span class="muted small">skip blocks whose min/max cannot match a range filter</span></label>
                    <label class="check"><input type="checkbox" checked={draft.spill} onChange={e => set('spill', (e.target as HTMLInputElement).checked)} />
                        Spill to scratch storage <span class="muted small">eligible operators write sorted runs when the budget is exceeded</span></label>
                </fieldset>
                <fieldset>
                    <legend>Engine <span class="muted small">changes restart the worker</span></legend>
                    <label class="field inline"><span>Scratch storage</span>
                        <select value={draft.scratch} onChange={e => set('scratch', (e.target as HTMLSelectElement).value as Settings['scratch'])}>
                            <option value="memory">Memory</option>
                            <option value="opfs" disabled={!opfs}>Origin Private File System{opfs ? '' : ' (unavailable)'}</option>
                        </select></label>
                    <label class="field inline"><span>Worker threads</span>
                        <select value={isolated ? draft.threads : 1} disabled={!isolated || !threadsBuilt}
                            onChange={e => set('threads', Number((e.target as HTMLSelectElement).value) as Settings['threads'])}>
                            {[1, 2, 3, 4].map(n => <option value={n}>{n === 1 ? '1 (single-threaded build)' : `${n} (threaded build)`}</option>)}
                        </select></label>
                    <p class="help">{isolated
                        ? 'This page is cross-origin isolated, so the threaded build can run. Partitioned scans need cached tables with at least 65,536 rows, pruning on and spilling off.'
                        : 'Threads need a cross-origin isolated page (COOP: same-origin, COEP: require-corp). This page is not isolated, so the single-threaded build runs.'}</p>
                    <label class="field inline"><span>Column cache budget</span>
                        <select value={draft.cacheBytes} onChange={e => set('cacheBytes', Number((e.target as HTMLSelectElement).value))}>
                            {[64, 256, 512, 1024].map(n => <option value={n * MiB}>{n >= 1024 ? '1 GiB' : n + ' MiB'}</option>)}
                        </select></label>
                    <label class="check"><input type="checkbox" checked={draft.autoCache} onChange={e => set('autoCache', (e.target as HTMLInputElement).checked)} />
                        Cache tables automatically <span class="muted small">read inputs into resident columns after registration</span></label>
                </fieldset>
                <fieldset>
                    <legend>Stored data</legend>
                    <p class="help">Tabs, history and settings live in localStorage. Saved tables live in the Origin Private File System. Both stay on this device.</p>
                    <div class="row-gap wrap">
                        <button class="btn" onClick={() => setDraft({ ...DEFAULT_SETTINGS })}>Restore default settings</button>
                        <button class="btn danger" onClick={async () => {
                            if (!confirm('Reset the playground? This removes tabs, history and settings, then reloads. Saved tables stay.')) return;
                            clearLocal(); location.hash = ''; location.reload();
                        }}>Reset playground</button>
                        <button class="btn danger" onClick={async () => {
                            const n = saved.value.length;
                            if (!confirm(`Delete all locally stored data? This removes ${n} saved table${n === 1 ? '' : 's'}, tabs, history and settings, then reloads.`)) return;
                            for (const t of [...saved.value]) await removeSaved(t.name);
                            clearLocal(); location.hash = ''; location.reload();
                        }}>Clear all local data</button>
                    </div>
                </fieldset>
            </div>
            <footer class="modal-foot">
                <button class="btn" onClick={onClose}>Cancel</button>
                <button class="btn primary" onClick={apply}>{restart ? 'Apply and restart engine' : 'Apply'}</button>
            </footer>
        </Modal>
    );
}

export function ShareDialog({ onClose }: { onClose: () => void }) {
    const tab = current.value;
    const link = shareLink(tab.id);
    const priv = privateTables(tab.sql);
    return (
        <Modal title="Share query" onClose={onClose}>
            <div class="modal-body">
                <p>The link stores the SQL of <b>{tab.title}</b> and the built-in dataset choice in the URL fragment. Fragments are not sent to the server.</p>
                <div class="share-row">
                    <input class="mono" readOnly value={link} aria-label="Share link" onFocus={e => (e.target as HTMLInputElement).select()} />
                    <button class="btn primary" onClick={async () => { await copyText(link); toast('Link copied', 'ok'); onClose(); }}>
                        <Icon name="copy" size={14} /> Copy link</button>
                </div>
                {priv.length > 0 && (
                    <p class="notice"><Icon name="info" size={14} /> This query reads {priv.join(', ')}. Imported data is never part of the link,
                        so recipients need to import their own copy.</p>
                )}
                <p class="muted small">{link.length.toLocaleString('en-US')} characters.</p>
            </div>
        </Modal>
    );
}
