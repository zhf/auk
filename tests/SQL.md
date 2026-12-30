# SQL and file contracts

M18 adds [analytical queries](../docs/CATALOG.md#analytical-queries). The [analytical tests](analytics_test.py) use independent Python references and the [interchange tests](interchange.py) include paired DuckDB results. The [C suite](catalog_test.c) checks concurrent program reuse and output lifetimes.

The [SQLLogicTest runner](conformance/runner.py) compares unchanged DuckDB queries with two catalog profiles. The [native](conformance/baseline.json) and [DuckDB](conformance/duckdb-baseline.json) baselines track each case independently. See the [M17 profile rules](../docs/CATALOG.md#scalar-queries-and-profiles) and [regression cases](compatibility_test.py) for table-free queries, integer widths, conversion failures and NULL placement.

For M9–M15, see the [catalog contract](../docs/CATALOG.md) for the named table interface, SQL grammar, type and memory rules, [saved plan and packed file compatibility](catalog_test.py), [concurrent C API checks](catalog_test.c) and [Arrow and Parquet comparisons](interchange.py). Run `make catalog-contract` or `make sql-contract` for the standard-library cases. The original `--input` interface follows the incremental contracts below.

## M1 query contract

Run the original fixture self-test and M1 acceptance suite directly after building the CLI. `make sql-contract` runs the live suite and [additional integration checks](cli_test.py).

```sh
python3 tests/sql_contract.py --self-test
python3 tests/sql_contract.py ./build/teal
```

The tests use only the Python standard library. They pass a path containing spaces as one argument and run each case with default pruning and with pruning disabled. The reference evaluates the filter and aggregates in Python. It uses exact integers so an intermediate sum outside the signed 64-bit range may return to range before the final cast.

## Command

```sh
./build/teal query --input events.csv \
  --sql 'SELECT CAST(SUM(amount) AS BIGINT) FROM events WHERE event_id >= ? AND event_id < ?' \
  --bind -2 --bind 6
```

- The input is UTF-8. The header must be exactly `event_id,amount`. A header alone represents an empty table. Accept LF and CRLF.
- Every row has two comma-separated fields. Each is empty for SQL NULL or matches `-?[0-9]+` and fits in signed 64 bits. Reject quotes, extra whitespace and malformed fields. Validate all rows before printing a result.
- The only table is `events`. Support the expression shown above, `COUNT(*)` and `COUNT(amount)`. SQL is ASCII case insensitive and accepts whitespace between tokens and one optional final semicolon. Reject extra tokens and multiple statements.
- The bounds are either two positional placeholders with two `--bind` arguments in order or two integer literals with no binds. Apply the same signed 64-bit syntax and limits. The interval includes its lower bound and excludes its upper bound. NULL keys never match.
- `COUNT(*)` counts matching rows. The other aggregates skip NULL amounts. An empty set of non-NULL amounts yields `NULL` for the sum and zero for `COUNT(amount)`. A final sum outside signed 64-bit range is an error.
- Success returns exit code zero and exactly one line of stdout, a decimal integer or `NULL` followed by LF. Failure returns a positive exit code, empty stdout and a useful diagnostic on stderr. The optional `--no-prune` flag must preserve the result and errors.

Separate C tests should verify plan reuse, ownership and scan statistics. A successful CLI check alone cannot show whether the executor skipped any blocks.

## M2 multi-row queries

M2 keeps the scalar contract above. The two additional forms below accept an optional M1 range filter in the same position. Omit it to include all rows, including rows with NULL keys and the maximum signed ID. A filter excludes NULL IDs.

```sql
SELECT event_id % 32, CAST(SUM(amount) AS BIGINT), COUNT(*), COUNT(amount)
FROM events WHERE event_id >= ? AND event_id < ?
GROUP BY event_id % 32 ORDER BY event_id % 32 ASC NULLS LAST;

SELECT event_id, amount
FROM events WHERE event_id >= ? AND event_id < ?
ORDER BY amount DESC NULLS LAST, event_id ASC LIMIT ?;
```

- A group projection starts with `event_id` or `amount`, optionally followed by `% N` with a positive BIGINT literal. Remainders keep the dividend's sign. Follow the key with one to three M1 aggregates. Repeat the selected key expression after `GROUP BY` and, if present, `ORDER BY`. Groups default to ascending key order. NULL keys share a group. Each sum widens independently and checks the final BIGINT cast. An overflow in any requested sum fails the entire statement.
- Top-K projects `event_id, amount` and orders by `amount`. Equal amounts use `event_id ASC` unless `, event_id DESC` is specified. NULL IDs sort last within ties. Duplicate rows remain in the result. The mandatory `LIMIT` is a nonnegative BIGINT literal or an independent placeholder, bound after any range parameters. Zero yields no rows.
- The primary sort key in both forms supports optional `ASC` or `DESC`, then optional `NULLS FIRST` or `NULLS LAST`. Defaults are `ASC` and `NULLS LAST`.
- Each output row is one LF-terminated line with decimal integers or `NULL` separated by commas. There is no header. Empty results print zero bytes. CSV validation, argument, syntax, binding, resource and arithmetic errors are reported before emitting any rows.
- The CLI permits 64 MiB of query allocations per execution. The C API lets callers pass a different budget. A group table and its replacement must fit together during resizing. Group finalization needs the table and result rows at the same time. The top-K heap doubles as output storage.

[Python checks](rows_test.py) compare both pruning modes with dictionary aggregation and full sorting. [C checks](rows_test.c) cover budget failures, high cardinality, changing parameters, statement sharing, ownership and scan counters.

## M3 files and joins

The [M3 CLI tests](m3_test.py) run with the Python standard library. They compare joins against a nested-loop implementation and generate small Parquet fixtures. [C tests](join_test.c) cover binding offsets, result and table lifetimes, duplicate matches, overflow recovery, memory exhaustion and pruning metrics.

### Inputs

- `--input` names `events`. Supply `--lookup` exactly once for queries joining a second table named `lookup`. Both expose `event_id` and `amount`. Names and optional aliases are ASCII case insensitive. The two inputs can use different formats.
- A lowercase `.parquet` suffix selects Parquet. Since M4, `.teal` selects a [native snapshot](../docs/STORAGE.md). Other suffixes select CSV. `--format csv`, `--format parquet` or `--format teal` overrides the primary input. The default BIGINT CSV contract above remains unchanged.
- Parquet accepts single-file flat schemas up to 1,024 fields with exactly one signed INT64 `event_id` and one signed INT64 `amount` in any order. Both can be required or optional. Additional flat columns are skipped. It accepts PLAIN and dictionary encoding, RLE/bit-packed levels and indices, V1 and V2 data pages, uncompressed and raw Snappy pages. It checks page CRCs when supplied. Nested schemas, external chunks, encrypted data and unsupported selected-column encodings or logical types are rejected.
- The adapter reads the footer and seeks to selected chunks. The current limits are 32 MiB per footer, 256 MiB per selected compressed chunk, 64 MiB per uncompressed page and 16,777,216 rows per group. A materialized Parquet table may contain up to 16,777,216 output rows. These limits are separate from the query memory budget. The normal loader decodes all selected column payloads. The optional range loader is described below. A Parquet column error reports the first row of the affected group and the projected field number.

### Selective Parquet input

`teal_load_parquet_range` returns only rows with non-NULL keys in the half-open input range. It reports total and selected rows, row groups and skipped amount chunks. The CLI exposes it as `--parquet-pushdown` for one Parquet table and a required range, including literal bounds and profiled parameters. It reads and checks key data regardless of column order, finds the first actual match in each group and decodes amounts only for groups containing matches. It checks the selected columns' metadata. It skips payload validation and page CRC checks on unused amount chunks. Filtered loads use one reusable row-group buffer and collect only retained rows. Streaming SQL consumes each group immediately.

Both pruning modes use the same import selection. `--no-prune` controls execution block skipping after import. It does not force validation of skipped Parquet payloads. Leave off `--parquet-pushdown` to validate both columns in every group.

### Join grammar

```sql
SELECT e.event_id, e.amount, l.amount
FROM events AS e LEFT JOIN lookup AS l ON e.event_id = l.event_id
WHERE e.event_id >= ? AND e.event_id < ?;
```

- `JOIN`, `INNER JOIN`, `LEFT JOIN` and `LEFT OUTER JOIN` support equality of the two event IDs, in either operand order. Aliases may omit `AS`. Qualify every joined column with its alias or table name. An optional M1 range filter applies to the left ID.
- Return one to four qualified columns, one to four scalar aggregates, or one grouping key with up to three aggregates. Joins support `COUNT(*)`, `COUNT(column)`, `MIN(column)`, `MAX(column)` and `CAST(SUM(column) AS BIGINT)`. Non-star aggregates within a group must share one argument column. The grouping and ordering expressions follow M2. There is no joined top-K or arbitrary projected ordering.
- Each matching pair contributes one row, including duplicates. A NULL ID matches nothing. A left join emits one NULL-extended row for each unmatched left row. Projected pairs follow left input order and then right input order. SQL without explicit ordering is compared as a multiset across engines.
- Each execution builds a direct right-side index for narrow unique keys or a chained hash index for sparse or duplicate keys and streams matches through the chosen operator. Index, aggregate and result allocations count toward the query budget. Join scan counters describe left-side blocks and rows. `rows_matched` counts joined pairs including unmatched left rows before aggregation.

## Source profiles

`--dialect native|duckdb|postgres` may precede `query` or follow it. The C API uses `teal_prepare_ex`. Native remains the default. The profiled subset is tested with DuckDB 2.0.1 and PostgreSQL 18.1. There is no automatic dialect detection.

| Feature | Native | DuckDB | PostgreSQL |
| --- | --- | --- | --- |
| Parameters | `?` | `?` or `$1`, `$2`, … | `$1`, `$2`, … |
| Sum cast | `CAST(SUM(amount) AS BIGINT)` | Standard form or `SUM(amount)::BIGINT` | Standard form or `SUM(amount)::BIGINT` |
| Default descending NULL placement | Last | Last | First |
| Default ascending NULL placement | Last | Last | Last |

Numbered parameters must be consecutive in textual order starting at one, without reuse or mixing styles. Both range bounds must use the same form. Explicit primary `NULLS FIRST` or `NULLS LAST` overrides the default. The source profile also controls NULL placement on a descending secondary event ID. All profile decisions are resolved before execution.

[Source checks](profiles.py) compare result shapes, signed BIGINT types, values, NULLs, multiplicity, explicit ordering and selected errors. Only the tested subset is claimed. The profiles do not provide complete dialect support or source database connectivity.

## M6 streaming and aggregates

```sql
SELECT COUNT(*), COUNT(amount), MIN(amount), MAX(amount) FROM events;

SELECT event_id % 32, MIN(amount), MAX(amount), COUNT(*)
FROM events WHERE event_id >= ? AND event_id < ?
GROUP BY event_id % 32 HAVING COUNT(amount) >= ?
ORDER BY event_id % 32;
```

- Scalar queries return one row with one to four aggregates. The range is optional. Without it, all rows qualify, including NULL keys and the maximum signed ID. With it, the M1 half-open semantics apply. `MIN(amount)` and `MAX(amount)` ignore NULL amounts. They return NULL for an empty or all-NULL input. Counts still return zero. Summation still requires the explicit BIGINT cast.
- Grouped queries can have one `HAVING` comparison after `GROUP BY` and before `ORDER BY`. The left operand is a supported aggregate, even one omitted from the output. The comparison is one of `=`, `<>`, `!=`, `<`, `<=`, `>`, `>=`. The right operand is a BIGINT literal or a single parameter, bound after any range parameters. A NULL comparison discards the group. All non-star aggregates, including the predicate, share one argument column. Only joins allow qualified arguments other than the primary amount.
- A query on CSV or Parquet consumes the primary file in batches. CSV batches hold up to 16,384 rows. A Parquet batch corresponds to a row group. Within a batch, the normal block index and both scan modes apply. `blocks_total`, `blocks_skipped`, `rows_scanned` and `rows_matched` accumulate across batches. A partial last block in one group remains separate from the first block in the next group.
- The right-side index and the applicable aggregate, grouping or top-K state live across all batches. The sum uses a signed 128-bit accumulator until final conversion. `HAVING` and ordering run after the last batch. No result rows are exposed before input validation finishes. A late file error discards all accumulated rows. `--parquet-pushdown` retains the selective validation contract above.
- `--input -` reads CSV from standard input without closing it. The Parquet adapter requires a seekable file. Native database queries and native create/append imports retain their existing lifetimes and atomicity.
- `teal_query_file` takes explicit format, dialect, query budget, pruning and optional lookup settings. The byte budget covers query state and results. File metadata, reusable input and decoding buffers, temporary batch indexes and the lookup table use additional memory. Large row groups and large result sets can still require substantial memory.

The [C tests](stream_test.c) cover API reuse, bounds, cancellation, budgets, counters and error cleanup. The [CLI tests](stream_test.py) compare multi-batch results with Python calculations, CSV stdin and native database reads. [Independent profile checks](profiles.py) cover the SQL extensions, Parquet writer interoperability and later-group corruption.

## M7 typed expressions

```sql
SELECT event_id, COALESCE(amount, 0) * 2, amount > 0,
       CASE WHEN amount IS NULL THEN 0 ELSE amount / 2 END
FROM events
WHERE event_id >= ? AND event_id < ? AND (amount IS NULL OR amount <> 0);
```

### Values and input

- Event IDs and parameter bindings remain signed BIGINT. The primary CSV amount defaults to BIGINT. `--amount-type double` selects finite binary64 input. `--amount-type boolean` accepts ASCII case-insensitive `true` and `false`. All three types use an empty field for NULL. The CSV header and validation rules are unchanged.
- DOUBLE fields accept an optional leading minus, decimal digits, an optional fractional part with digits on both sides of the point, and an optional base-10 exponent. The exponent can have a sign. The field is at most 95 bytes. Whitespace, NaN and infinities are errors. DOUBLE output uses up to 17 significant digits. Signed zeros compare and group together. BOOLEAN prints `true` or `false`.
- Native format 1 and the Parquet adapter retain BIGINT amounts. M8 adds native format 2 and a separate CSV lookup type. The original `teal_db_create` continues to reject a non-BIGINT amount with `TEAL_INCOMPATIBLE`.
- Results expose a `teal_type` per column. The original BIGINT layout and null bits in `teal_row` are preserved. Use `teal_row_value` with the result's column type to decode a slot as `teal_value`. The signed ordering of the internal DOUBLE slots is an implementation detail.

### Expression grammar and execution

Computed projections accept up to four expressions in input order. A single unqualified table can also project one bare column or use a column list with a WHERE clause. The original bare two-column top-K syntax still requires ORDER BY and LIMIT when no WHERE is present. Join projections can use qualified expressions. Aggregates and projected row expressions cannot be mixed outside the existing grouping form.

- Literals include BIGINT, finite DOUBLE, TRUE, FALSE and NULL. Operators from high to low precedence are parentheses, unary minus, `* / %`, `+ -`, comparisons and `IS [NOT] NULL`, `NOT`, `AND`, `OR`. Comparisons support `= <> != < <= > >=`. Remainder requires BIGINT. A numeric operand promotes to DOUBLE when paired with DOUBLE. Boolean and numeric values need explicit conversion.
- `CASE WHEN predicate THEN value [ELSE value] END` supports one condition, with nesting for more branches. `COALESCE(a, b)` returns the first non-NULL operand. Both bind all branches and evaluate only the needed branch. FALSE and NULL select the ELSE branch. A missing ELSE yields NULL. Ordinary arithmetic and comparisons propagate NULL. SQL three-valued logic applies to conjunction and disjunction.
- `CAST(expr AS DOUBLE [PRECISION])` accepts numeric values. `CAST(expr AS BOOLEAN)` converts numeric zero to false and nonzero to true. `CAST(expr AS BIGINT)` accepts BOOLEAN and BIGINT. Converting DOUBLE to BIGINT is outside this subset. BIGINT arithmetic checks the result of each operation. Division or remainder by zero and nonfinite numeric results are errors.
- Native and DuckDB integer division returns DOUBLE. PostgreSQL integer division truncates toward zero and returns BIGINT. DOUBLE division returns DOUBLE in every profile. The tested profiles cover only the documented subset. In particular Teal rejects division by zero even when a source engine can return a nonfinite value.
- WHERE accepts a Boolean expression. NULL conditions do not qualify. The original leading half-open range remains eligible for pruning. Use `AND (a OR b)` for a disjunction after that range. An unparenthesized OR spanning an extracted range is rejected. Placeholders are supported in the original range, HAVING and LIMIT positions. Expression literals are bound at preparation. Expressions are limited to 96 nodes per query and 32 levels of syntactic nesting.
- `AVG(amount)` returns DOUBLE for numeric amounts, NULL when none qualify. BIGINT totals use a signed 128-bit sum before conversion. PostgreSQL AVG of BIGINT is rejected because Teal lacks NUMERIC. DOUBLE input supports uncast `SUM(amount)` as DOUBLE. An integer sum still needs an explicit BIGINT cast. Binary floating-point reductions can differ in low-order bits when merge order changes. MIN and MAX preserve their input type. The PostgreSQL profile rejects Boolean extrema. HAVING still requires a BIGINT aggregate and threshold.
- Group keys may be any supported column type. A remainder key requires BIGINT. The group, top-K and join operators resolve typed ordering and NULLs consistently. The arithmetic expression grammar applies to row projections and WHERE conditions. Aggregate arguments remain columns or `*` for COUNT.

### Spill and cursor contract

`--memory-limit BYTES` sets the per-query dynamic operator and result budget, default 64 MiB. `--spill` enables temporary disk runs for grouped aggregates, top-K heaps, row projections and join outputs. M8 also places CSV and Parquet lookup indexes on disk when spilling is enabled. Input and decoding buffers, the prepared expression tree, reader buffers and fixed merge workspace are separate. A group table needs at least 16 slots (1,024 bytes on the tested targets). A row buffer needs at least one 40-byte row. The operator limit does not cap total process RSS.

An in-memory table that cannot grow spills sorted partial groups. The external merge combines equal keys and their widened sums, counts and extrema before applying HAVING and checking final casts. Top-K merges sorted candidate runs and retains at most K rows per merged run. Unordered projections preserve their scan order. Scratch files use `TMPDIR` or `/tmp`, are created with `mkstemp` and immediately unlinked. Two-way merging itself uses up to two file descriptors and three fixed 4 KiB buffers. Disk usage is separate from the memory budget. Temporary files are process-local and are never native snapshot files.

The noncursor APIs still return `TEAL_RESOURCE_LIMIT` on insufficient budget. The cursor APIs permit spilling and report scratch failures as `TEAL_SPILL_IO`. Opening a cursor completes input validation and finalization before exposing rows. Subsequent cursor reads can still fail on I/O errors. Release the cursor even after a read failure. `--stats` writes result count, initial spill runs and cumulative bytes written across all merge passes to stderr.

The [C tests](typed_test.c) cover ownership, prepared execution, typed NULLs and bounded cursor reads. The [CLI suite](expressions_test.py) compares low-budget runs with independent full results and forces temporary-file failures. The [profile fixtures](profiles.py) exercise both dialects against real engines.

## M8 typed inputs and disk joins

```sh
./build/teal query --input examples/readings.csv --amount-type timestamp \
  --lookup examples/locations.csv --lookup-type text \
  --sql "$(cat examples/visits.sql)" --spill --stats
```

### Input and output

The two CSV files independently accept `bigint` (default), `double`, `boolean`, `text` (also `utf8`), `date` or `timestamp` as the type of `amount`. Use `--amount-type` for the primary CSV and `--lookup-type` for a CSV lookup. On queries, omit the corresponding flag for native files and Parquet. Native queries read the [stored schema](../docs/STORAGE.md#binary-layout). Parquet still accepts only the documented INT64 columns. Both event IDs and all parameter bindings remain BIGINT.

| Type | CSV and SQL rules | C value |
| --- | --- | --- |
| TEXT | Up to 1 MiB of valid UTF-8 per value. No NUL, overlong sequences, surrogates or code points beyond U+10FFFF. SQL uses single quotes and doubles a literal apostrophe, as in `'it''s open'`. | `as.text`, NUL-terminated |
| DATE | Proleptic Gregorian dates from `0001-01-01` through `9999-12-31`. SQL uses `DATE '2024-02-29'`. | `as.days`, signed days since 1970-01-01 |
| TIMESTAMP | A date, `T` or a space, then `HH:MM:SS`. An optional fraction has 1–6 digits. Accept uppercase `Z`, a signed offset up to `±14:00` or no suffix (UTC). SQL uses `TIMESTAMP '2024-02-29T08:30:00+08:00'`. | `as.micros`, signed UTC microseconds since the Unix epoch |

Only a TEXT amount accepts CSV quotes. An unquoted empty field means NULL and `""` means a zero-length string. Commas, line breaks and double quotes require a quoted field with each internal double quote doubled. Text whitespace is significant. Query output quotes empty text and the literal string `NULL` so both differ from SQL NULL. Native export uses an empty field for SQL NULL. CSV batches end at 16,384 rows or once the text pool reaches 8 MiB, whichever comes first.

Reject leap seconds and UTC conversions outside the supported years. Output uses `YYYY-MM-DD` for dates and `YYYY-MM-DDTHH:MM:SS.ffffffZ` for timestamps. UTC normalization discards the input offset. There is no local time zone or daylight-saving conversion.

### Binding, ordering and ownership

Comparisons, CASE branches and COALESCE require matching text or temporal types, allowing NULL. MIN, MAX, COUNT, grouping and ordering support the new columns. Text compares by UTF-8 byte order with no case folding, normalization or locale handling. Dates and timestamps compare chronologically within each type. There is no string concatenation, temporal arithmetic or casting between these types. SUM and AVG still require numeric amounts.

The statement owns its literal strings after preparation. A typed table copies text and borrows IDs. Materialized result text survives both table and statement release until `teal_rows_destroy`. Cursor text remains valid until the next `teal_cursor_read` or `teal_cursor_close`. Reads may return fewer rows than requested to bound the temporary text pool. Continue until zero rows are returned. Recompile clients after updating the public header.

### External lookup and text spill

- With `--spill`, the CLI consumes a CSV or Parquet lookup in batches and writes a private disk index before scanning the primary input. This works for inner and left event-ID equijoins. Duplicate keys retain right input order, NULL keys never match and an unmatched left row has NULL lookup columns. A malformed row in either file prevents result publication.
- For prepared execution, use `teal_disk_lookup_open` to build an index once. Pass `teal_disk_lookup_table` only as the right side and release borrowing statements before `teal_disk_lookup_destroy`. Cursor execution with a resident table can build a temporary disk index when the memory index cannot fit alongside the minimum operator space. The resident table or native snapshot still occupies memory.
- `--spill --stats` adds `join_bytes` for the logical disk index size, including text payloads. `spill_bytes` measures cumulative output and merge writes separately. Temporary disk space, file buffers, one lookup probe value and fixed I/O workspace are outside the operator budget. A disk index can use two additional file descriptors.
- Unordered projections, including joined rows, spill length-prefixed text and release the flushed batch. Individual rows must fit. Text dictionaries for grouping, extrema and sorted top-K remain in memory and count toward the budget. Distinct values can exhaust the budget even with spill enabled.

The [C suite](schema_test.c) checks lifetimes, conversion and index reuse. The [CLI suite](schema_test.py) covers both pruning modes, independent join results, bad UTF-8, time boundaries, typed storage and damaged files. See the [lookup benchmark](../bench/disk_join.py) for resource costs.
