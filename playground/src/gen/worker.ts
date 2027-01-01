// Builds the optional events CSV in chunks without blocking the page.
import { EVENTS_HEADER, eventRows } from './events';

self.onmessage = ({ data: { rows } }: MessageEvent<{ rows: number }>) => {
    const encoder = new TextEncoder();
    let lines: string[] = [EVENTS_HEADER];
    let done = 0;
    const flush = () => {
        const bytes = encoder.encode(lines.join('\n') + '\n');
        (self as unknown as Worker).postMessage({ chunk: bytes, done }, [bytes.buffer]);
        lines = [];
    };
    for (const line of eventRows(rows)) {
        lines.push(line);
        if (++done % 50000 === 0) flush();
    }
    if (lines.length) flush();
    (self as unknown as Worker).postMessage({ finished: true, done });
};
