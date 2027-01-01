import { defineConfig } from 'vite';
import preact from '@preact/preset-vite';
import { fileURLToPath } from 'node:url';

// AUK_BASE selects the deployment prefix. AUK_ISOLATE=1 adds COOP and COEP
// to the development server so the threaded engine can be tried locally.
const base = (process.env.AUK_BASE ?? '/playground/').replace(/\/?$/, '/');
const isolate = process.env.AUK_ISOLATE === '1';
const headers = isolate ? {
    'Cross-Origin-Opener-Policy': 'same-origin',
    'Cross-Origin-Embedder-Policy': 'require-corp',
} : {};

export default defineConfig({
    base,
    plugins: [preact()],
    server: { host: '127.0.0.1', port: 5173, headers },
    preview: { host: '127.0.0.1', port: 4173, headers },
    build: {
        outDir: process.env.AUK_PLAYGROUND_OUT ?? fileURLToPath(new URL('../build/playground', import.meta.url)),
        emptyOutDir: true,
        target: 'es2022',
        sourcemap: false,
        reportCompressedSize: false,
        modulePreload: { polyfill: false },
        assetsInlineLimit: 0,
    },
});
