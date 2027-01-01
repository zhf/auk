# Auk Playground

A browser SQL workbench for [Auk-Wasm](../bindings/wasm/README.md). Every query runs in the real engine in a dedicated Web Worker on the visitor's device. There is no server, account or installation, and imported files never leave the page.

![Desktop, dark theme](docs/screenshots/desktop-dark.png)

More screenshots: [light theme with completion](docs/screenshots/desktop-light-autocomplete.png), [tablet](docs/screenshots/tablet-light.png), [mobile](docs/screenshots/mobile-dark.png), [mobile sidebar](docs/screenshots/mobile-drawer-dark.png), [line chart](docs/screenshots/chart-line-dark.png), [bar chart](docs/screenshots/chart-bar-dark.png), [donut chart](docs/screenshots/chart-donut-dark.png), [execution details](docs/screenshots/execution-dark.png), [inline error](docs/screenshots/error-dark.png), [CSV import](docs/screenshots/import-dark.png) and [settings](docs/screenshots/settings-dark.png).

## Commands

Run these from the repository root. They need Emscripten for the engine (see the [browser build](../docs/TOOLCHAIN.md#browser-build)), Node.js 20 or later, and Chrome for the tests. Frontend dependencies install into `playground/node_modules` and never enter the native build.

| Command | Effect |
| --- | --- |
| `make playground` | Build both Wasm modules, then the static site in `build/playground/` with a size report |
| `make playground-dev` | Vite development server at http://127.0.0.1:5173/playground/ |
| `make playground-serve` | Serve the production build with the production CSP. `ISOLATE=1` adds COOP and COEP |
| `make playground-test` | Build, then run the Playwright suite in Chrome |

Inside `playground/`, `npm run dev`, `npm run build` and `npm test` do the same after `make wasm wasm-threads`. `AUK_ISOLATE=1 npm run dev` makes the development server cross-origin isolated. `node scripts/measure.mjs` repeats the performance measurements below and writes `build/playground-perf.json`. Set `AUK_CHROME` to use a Chrome or Chromium binary other than the installed Chrome channel.

## Features

- **Editor.** CodeMirror 6 with Auk keyword, type and function highlighting, line numbers, automatic indentation, bracket and quote matching, and completion of tables and columns, including columns after a table alias such as `st.`. ⌘/Ctrl + Enter runs the selection, or otherwise the single statement under the cursor. Statements are sent unchanged. Tabs, their SQL and parameter values persist in `localStorage`. Format changes only whitespace and keyword case. The tests check that every formatted example returns the same rows. Errors underline the reported position and show the category, message, line and column. Statements with `?` placeholders get typed parameter inputs and run as prepared statements.
- **Explorer.** Tables show columns with SQL types, row counts, cache and save badges. Click a name to insert it, double-click to preview it. The menu creates a SELECT, caches the table in resident columns, saves the input in the Origin Private File System (OPFS) or removes the table. Saved tables are listed after a reload and restored on request.
- **Import.** Drag a file onto the page, choose a file, paste CSV or register a remote Parquet URL. For CSV, the page samples the first MiB (up to 5,000 rows) and proposes the widest type that accepts every sampled value. Integers become BIGINT, decimals become `decimal(18, s)`, and ISO dates and timestamps are recognized. Anything else is text. Columns can be renamed and retyped before registration. Renaming rewrites only the header, using a Blob slice. Registration then counts the rows, which makes Auk validate every row. A failure names the line and column and leaves no table behind. Saving in the browser is opt-in per import.
- **Results.** A virtualized grid keeps only visible rows in the DOM and reads cells straight from the transferred Arrow buffers. It has sticky headers with type labels, row numbers, resizable columns (double-click a column edge to fit it), right-aligned numbers, distinct NULL and empty-string rendering, exact BIGINT, HUGEINT and DECIMAL values, and copying by keyboard (⌘C, ⌘A, Shift + ⌘C with the header), context menu or double-click. Results stream in 2,048-row batches up to the preview limit (default 10,000). The page then looks one batch ahead to report truncation and releases the cursor. Exports of a truncated result re-run the query and stream every batch into a Blob.
- **Execution.** Browser wall-clock time (prepare, execute and first batch, remaining batches, end to end) is shown separately from Auk's own statistics: rows scanned, blocks skipped, peak operator memory, cached column memory, join index memory, spill runs, temporary bytes written and partitions. The configuration used and an on-demand `EXPLAIN` plan are shown too.
- **Charts.** Bar, line, scatter and donut charts load as a separate 3.7 KiB chunk the first time the Chart tab opens. Columns are chosen automatically and can be changed. Plot positions use JavaScript numbers. Tooltips show the exact cell text.
- **Data.** The retail demo (`sales` 6,000 rows, `customers` 1,500, `products` 35, `stores` 22) is generated deterministically by [`scripts/datasets.mjs`](scripts/datasets.mjs). It includes international cities and UTF-8 names, DECIMAL prices, guest checkouts as NULL, and a product that was never sold. The optional `events` table (250,000, 1,000,000 or 2,000,000 rows) is generated by a worker in the browser and costs no download.
- **Settings.** Theme (system, light, dark), editor font size, preview limit, query memory budget, pruning, spilling, memory or OPFS scratch, worker threads, column cache budget and automatic caching. Threads above one are offered only when `crossOriginIsolated` is true. Changing an engine setting restarts the worker and re-registers every table.
- **Sharing.** The share link puts the tab's SQL and the built-in dataset choice in the URL fragment. Fragments are not sent to servers. Imported tables are never included. The dialog warns when the SQL refers to one. Opening a link adds a tab, loads the named datasets and runs the query.
- **Lifetimes.** One `Engine` object owns the database worker. Every statement is closed in `finally`. Leaving a stream early releases its cursor. Cancel calls `db.terminate()`, opens a new worker and re-registers, restores and re-caches every table. The tests assert that no statements, cursors or extra workers remain after 60 runs.

### JSON export format

```json
{"format":"aukdb-playground/result-v1",
 "fields":[{"name":"id","type":"BIGINT"},{"name":"amount","type":"DECIMAL(10,2)"}],
 "rows":[["9223372036854775807","1.50"],["-1",null]]}
```

Rows are positional arrays, so duplicate column names survive. BIGINT, HUGEINT and DECIMAL values are JSON strings with the exact base-10 value. INTEGER, SMALLINT, DOUBLE, FLOAT and BOOLEAN values are JSON numbers and booleans. DATE is `YYYY-MM-DD`. TIMESTAMP is `YYYY-MM-DD HH:MM:SS[.ffffff]` in UTC, and TIMESTAMPTZ appends `+00`, matching Auk's VARCHAR casts. NULL is `null`. CSV export writes NULL as an empty field and an empty string as `""`, the same convention Auk's CSV reader uses.

## Deployment

The build is a static directory. Copy `build/playground/` to `/playground/` on any HTTPS host or localhost. `AUK_BASE=/some/prefix/ make playground` builds for another prefix. The page loads the engine from `<base>aukdb/`, and the worker resolves its modules relative to that file, so keep the directory intact.

The server needs:

- `application/wasm` for `.wasm` and `text/javascript` for `.js` and `.mjs`.
- Compression for `.wasm`, `.mjs`, `.js`, `.css`, `.csv` and `.json`. nginx compresses only `text/html` unless `gzip_types` lists the others.
- If a Content-Security-Policy applies, `script-src 'self' 'wasm-unsafe-eval'`, `worker-src 'self'` and `connect-src 'self' https:` for remote Parquet. The page uses no inline scripts or styles. CodeMirror styles are constructable stylesheets inside a shadow root, which `style-src 'self'` allows.
- Optional threads: `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp`. Without them the single-threaded build runs. With them, remote Parquet servers must also send CORS or `Cross-Origin-Resource-Policy` headers.

The aukdb.com nginx site (`ops/aukdb.com.conf` in the website repository) has a `location ^~ /playground/` block with these headers, MIME types and gzip settings. The COOP and COEP lines are commented out. [`scripts/serve.mjs`](scripts/serve.mjs) sends the same CSP, so the tests run under the production policy.

Remote Parquet URLs need `206 Partial Content` with an exact `Content-Range`, a strong `ETag` and `If-Match` support. Cross-origin servers must allow the `Range` and `If-Match` request headers and expose `Content-Range` and `ETag`. The import dialog explains this.

## Tests

[`tests/playground.spec.ts`](tests/playground.spec.ts) drives the production build in Chrome on two local origins: an ordinary one and a cross-origin isolated one. Both send the production CSP. Any page error or CSP violation fails the test. Expected answers come from [`tests/reference.ts`](tests/reference.ts), which parses the generated CSV files and computes each example with plain JavaScript and BigInt fixed-point arithmetic. Parquet fixtures come from the repository's own writer in `tests/m3_test.py`.

The suite covers the first load and default query, every bundled example before and after formatting, the 117 range query from a pasted CSV with typed parameters, CSV import with renamed and retyped columns plus a rejected declaration, Parquet from a file and over HTTP ranges, NULL, BIGINT, HUGEINT, DECIMAL, temporal and Unicode rendering, HTML-like strings rendered as text, errors and recovery, 100,000 streamed rows, early cursor release and hard cancellation, OPFS save, reload and restore, exact CSV and JSON exports including a streamed full export, share links, both themes, desktop, tablet and mobile layouts, the events examples with block pruning on one thread and with four partitions on an isolated page, and 60 repeated runs without leaked workers, statements or cursors.

## Performance

Measured on 31 December 2026 on an Apple M3 Max with 128 GiB RAM, macOS 15.7.9 and headless Chrome 145.0.7632.110 with Playwright 1.66.1. The production build was served from loopback by `scripts/serve.mjs` without HTTP compression, so the times exclude network transfer. Download sizes are computed separately at gzip level 9.

### Download

| Part | When it loads | gzip |
| --- | --- | ---: |
| App shell: HTML, JS, CSS, logo | First request | 49.7 KiB |
| Auk-Wasm: `engine.wasm` and the five modules | Startup, in parallel | 182.0 KiB |
| **App shell + engine** | | **231.7 KiB** |
| CodeMirror editor chunk | Startup, in parallel; a textarea is usable until it arrives | 116.0 KiB |
| Geist and Geist Mono fonts (WOFF2) | Startup, `font-display: swap` | 52.0 KiB |
| Retail demo CSV files | Startup | 111.0 KiB |
| Favicon | Browser-initiated | 32.2 KiB |
| Charts, formatter, events generator | On first use | 5.8 KiB |
| Threaded engine | Only when threads are enabled on an isolated page | 182.4 KiB |

The app shell adds 49.7 KiB to Auk-Wasm's 182.0 KiB. The editor is the largest addition. Everything needed for the first result except the editor and fonts totals 342.7 KiB: shell, engine and demo data. `npm run build` prints this table for each build.

### Timing

| Measurement | Result |
| --- | ---: |
| Database ready, from page script start (median of 5 cold loads) | 94.5 ms |
| First result on screen, including fetching and registering the demo data (median of 5 cold loads) | 121.1 ms |
| Warm default query, end to end in the page (median of 20 after 5 warmups) | 15.6 ms (range 3.0–20.2 ms) |
| 100,000 rows × 3 columns: prepare, stream 49 batches and release (median of 5) | 26.6 ms |
| 100,000 rows until the last row is visible after scrolling, including Playwright overhead (median of 5) | 92 ms |
| JS heap after forced GC across 100 runs, sampled every 25 | 8.3, 7.8, 8.1, 8.2, 8.2 MiB |
| Workers, open statements and cursors after 100 runs | 1, 0, 0 |
| Generate 1,000,000 events (55 MiB CSV), register, count and cache | 1.8 s |
| Grouped funnel over 1,000,000 cached events, 1 thread (median of 10) | 104.7 ms |
| Same query, 4 threads on an isolated page, 4 partitions (median of 10) | 57.8 ms |
| Range on `event_id` over cached events: 16,384 rows scanned, 66 blocks skipped | 7.3 ms |

Cold loads used a new browser context each time, so the HTTP cache and storage were empty. Warm times include page-to-worker messages, decoding setup and rendering. The engine's own counters are on the Execution tab. The 1,000,000-event cache charged 28 MiB to the column budget. Results vary by device, browser and network.

## Known limitations

- Auk-Wasm uses the native catalog dialect. It has no string functions besides `substr` and `substring`, `EXTRACT` supports only `YEAR`, and dates take no arithmetic. Errors suggest supported alternatives, and the playground never rewrites SQL.
- One statement runs at a time. A database holds 16 tables. CSV and Parquet inputs are limited to 2 GiB each.
- Auk-Wasm has no API to drop a table, so removing one restarts the worker and re-registers the rest. Cancel does the same.
- A stream that yields no batches carries no schema, so an empty result is executed a second time with `query()` to read its fields and statistics.
- CSV type inference samples the start of the file. A later row can still fail validation. Registration reports it with the line and column, and nothing is registered.
- CSV import accepts comma-separated UTF-8 only. Parquet must be flat, with uncompressed or Snappy pages.
- Remote URL tables cannot be saved and are not counted on import, since counting could read the whole file.
- OPFS snapshots can be evicted by the browser. Keep the original files. Only Chrome is tested.
- Exports build a Blob in memory. Very large exports are limited by the tab's memory.
- Charts plot up to 5,000 points, 120 bars or 1,000 donut rows, converting values to JavaScript numbers for positions only.
