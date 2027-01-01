// Minimal stroke icons (24px grid). Decorative unless labelled by the caller.
const paths: Record<string, string> = {
    play: 'M7 4.5v15l12-7.5z',
    stop: 'M6 6h12v12H6z',
    plus: 'M12 5v14M5 12h14',
    x: 'M6 6l12 12M18 6L6 18',
    chevron: 'M9 6l6 6-6 6',
    down: 'M6 9l6 6 6-6',
    table: 'M3 5h18v14H3zM3 10h18M9 10v9',
    upload: 'M12 16V4M7 9l5-5 5 5M4 17v3h16v-3',
    download: 'M12 4v12M7 11l5 5 5-5M4 17v3h16v-3',
    settings: 'M12 15a3 3 0 1 0 0-6 3 3 0 0 0 0 6zM19.4 15a1.7 1.7 0 0 0 .3 1.8l.1.1a2 2 0 1 1-2.8 2.8l-.1-.1a1.7 1.7 0 0 0-1.8-.3 1.7 1.7 0 0 0-1 1.5V21a2 2 0 1 1-4 0v-.1a1.7 1.7 0 0 0-1.1-1.5 1.7 1.7 0 0 0-1.8.3l-.1.1a2 2 0 1 1-2.8-2.8l.1-.1a1.7 1.7 0 0 0 .3-1.8 1.7 1.7 0 0 0-1.5-1H3a2 2 0 1 1 0-4h.1a1.7 1.7 0 0 0 1.5-1.1 1.7 1.7 0 0 0-.3-1.8l-.1-.1a2 2 0 1 1 2.8-2.8l.1.1a1.7 1.7 0 0 0 1.8.3H9a1.7 1.7 0 0 0 1-1.5V3a2 2 0 1 1 4 0v.1a1.7 1.7 0 0 0 1 1.5 1.7 1.7 0 0 0 1.8-.3l.1-.1a2 2 0 1 1 2.8 2.8l-.1.1a1.7 1.7 0 0 0-.3 1.8V9a1.7 1.7 0 0 0 1.5 1H21a2 2 0 1 1 0 4h-.1a1.7 1.7 0 0 0-1.5 1z',
    sun: 'M12 16a4 4 0 1 0 0-8 4 4 0 0 0 0 8zM12 2v2M12 20v2M4.9 4.9l1.4 1.4M17.7 17.7l1.4 1.4M2 12h2M20 12h2M4.9 19.1l1.4-1.4M17.7 6.3l1.4-1.4',
    moon: 'M20 14.5A8 8 0 1 1 9.5 4a6.5 6.5 0 0 0 10.5 10.5z',
    monitor: 'M3 4h18v12H3zM8 20h8M12 16v4',
    link: 'M10 14a4 4 0 0 0 5.7 0l3-3a4 4 0 0 0-5.7-5.7l-1 1M14 10a4 4 0 0 0-5.7 0l-3 3a4 4 0 0 0 5.7 5.7l1-1',
    copy: 'M9 9h11v11H9zM5 15H4V4h11v1',
    format: 'M4 6h16M4 10h10M4 14h16M4 18h10',
    trash: 'M4 7h16M10 11v6M14 11v6M6 7l1 13h10l1-13M9 7V4h6v3',
    history: 'M3 12a9 9 0 1 0 3-6.7L3 8M3 3v5h5M12 7v5l3 2',
    chart: 'M4 20V10M10 20V4M16 20v-7M22 20H2',
    sidebar: 'M3 4h18v16H3zM9 4v16',
    github: 'M9 19c-4.3 1.4-4.3-2.5-6-3m12 5v-3.5c0-1 .1-1.4-.5-2 2.8-.3 5.5-1.4 5.5-6a4.6 4.6 0 0 0-1.3-3.2 4.2 4.2 0 0 0-.1-3.2s-1.1-.3-3.5 1.3a12.3 12.3 0 0 0-6.2 0C6.5 2.8 5.4 3.1 5.4 3.1a4.2 4.2 0 0 0-.1 3.2A4.6 4.6 0 0 0 4 9.5c0 4.6 2.7 5.7 5.5 6-.6.6-.6 1.2-.5 2V21',
    book: 'M4 5a2 2 0 0 1 2-2h14v16H6a2 2 0 0 0-2 2zM4 21a2 2 0 0 1 2-2h14',
    save: 'M5 3h11l3 3v15H5zM8 3v5h7M8 14h8v7H8z',
    zap: 'M13 2L4 14h7l-1 8 9-12h-7z',
    file: 'M14 3H6v18h12V7zM14 3v4h4',
    cloud: 'M7 18a5 5 0 1 1 .8-9.9A6 6 0 0 1 19 10a4 4 0 0 1-1 8z',
    check: 'M5 12l5 5 9-10',
    alert: 'M12 3l10 18H2zM12 10v4M12 17.5v.5',
    more: 'M5 12h.01M12 12h.01M19 12h.01',
    refresh: 'M20 11a8 8 0 1 0-2.3 5.7M20 4v7h-7',
    columns: 'M4 4h16v16H4zM12 4v16',
    paste: 'M9 4h6v3H9zM8 5H5v16h14V5h-3',
    database: 'M4 6c0-1.7 3.6-3 8-3s8 1.3 8 3-3.6 3-8 3-8-1.3-8-3zM4 6v12c0 1.7 3.6 3 8 3s8-1.3 8-3V6M4 12c0 1.7 3.6 3 8 3s8-1.3 8-3',
    menu: 'M4 7h16M4 12h16M4 17h16',
    info: 'M12 21a9 9 0 1 0 0-18 9 9 0 0 0 0 18zM12 11v5M12 8h.01',
    key: 'M15 7a4 4 0 1 1-3.9 4.9L4 19v2h3v-2h2v-2h2l1.1-1.1A4 4 0 0 1 15 7z',
};

export function Icon({ name, size = 16, label }: { name: keyof typeof paths | string; size?: number; label?: string }) {
    const fill = name === 'play' || name === 'stop';
    return (
        <svg class={'icon icon-' + name} width={size} height={size} viewBox="0 0 24 24" aria-hidden={label ? undefined : 'true'}
            role={label ? 'img' : undefined} aria-label={label} fill={fill ? 'currentColor' : 'none'} stroke="currentColor"
            stroke-width={fill ? 0 : 1.75} stroke-linecap="round" stroke-linejoin="round">
            <path d={paths[name]} />
        </svg>
    );
}
