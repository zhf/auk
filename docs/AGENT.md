# Agent interface v1

Use this interface to explore local files from a tool call. The host chooses the directory and resource limits. Auk runs one request and emits a single bounded JSON document. SQL reads the granted inputs. Requests share data only when the host grants a private session directory. The existing [catalog CLI](CATALOG.md) and its CSV format remain available.

## Try the included data

```sh
make all
AUK_AGENT_ROOT=examples ./build/auk inspect sales.csv
AUK_AGENT_ROOT=examples ./build/auk sql "SELECT COUNT(*) AS orders FROM sales"
AUK_AGENT_ROOT=examples ./build/auk sql "DESCRIBE sales"
AUK_AGENT_ROOT=examples ./build/auk sql --plan "SELECT store, SUM(price) FROM sales GROUP BY store"
./build/auk policy
./build/auk help --agent
```

The first call shows six orders. The CSV reader inferred a DATE for `placed` and DECIMAL(4,2) for `price`, with one missing price. The count query returns `[["6"]]` under `rows`. The execution reads six rows. Inference reads six more. To supply types yourself, use a list in header order.

```sh
AUK_AGENT_ROOT=examples ./build/auk sql \
  --schema 'sales=bigint,bigint,date,decimal(12,2),bigint' \
  "SELECT store, strftime(placed, '%Y-%m') AS month, SUM(price * units) AS revenue
   FROM sales GROUP BY ALL ORDER BY store, month"
```

## Requests

| Command | Behavior |
| --- | --- |
| `inspect [filename] [--offset N]` | List tables, sources, row counts and column profiles. The optional filename is a direct child of the root. Resume at the zero-based column position in `next_offset`. |
| `sql [--plan or --keep-as NAME] [--no-prune] SQL` | Bind a single SELECT, WITH, VALUES, DESCRIBE or EXPLAIN statement. The plan form shows stages without executing the query. Discovery and schema inference can still read files. |
| `table NAME --type COLUMN=TYPE` | Save a typed CSV snapshot with explicit parsing rules and a separate reject table. |
| `export NAME --to FILE` | Write the complete stored result to a new CSV or Parquet file in the export directory. |
| `forget NAME` | Remove a session result or a declaration and its rejects. Input and exported files stay intact. |
| `assert SQL [SQL ...]` | Check one to 32 queries. Each must produce one Boolean TRUE. |
| `receipt NAME --to FILE.receipt` | Export the named result’s computation and applicable checks. |
| `verify FILE.receipt` | Replay into isolated temporary storage and compare all typed results. |
| `policy` | Show the current host limits and root. |
| `help --agent` | Print a compact description for the tool caller. |

Repeat `--schema table=type,type,...` on either inspection or SQL calls. Declarations apply to one call. A declared type that fails to parse a value produces an error with a one-based CSV record and field when available. The header is record 1. No invalid records are silently dropped.

The root defaults to the working directory. Discovery accepts regular files with lowercase `.csv` and `.parquet` suffixes. The stem names the table. Use quoted identifiers for spaces. The maximum is 16 input tables per request and 32 fields per table. Use the [supported flat Parquet types](CATALOG.md). CSV headers supply column names. An unquoted empty field is NULL. A quoted empty string is text. Quoted newlines, Unicode and counted text containing NUL are supported in agent CSV data.

CSV inference scans all rows. It recognizes signed BIGINT, fixed decimals with up to 18 coefficient digits, true/false, dates and timestamps. Mixed types, leading-zero codes and unrepresentable numbers remain text. Review `uncertain` and the reported types before relying on them. Supplying a schema skips inference. A profile scans the typed data for counts, numeric and temporal ranges and small sets of values. Distinct counts exclude NULL. A JSON null in `distinct` means the exact count was unavailable within the eight-value, 64-byte-per-value collection limit. Samples can be incomplete. A continued page rescans the files.

Use the [DuckDB SQL subset](COMPATIBILITY.md) with wide decimal results. The following additions are specific to the agent interface.

- `DESCRIBE sales` returns column names and types. Query `information_schema.tables` for table_schema, table_name and table_type. Query `information_schema.columns` for table_schema, table_name, column_name, data_type and ordinal_position. These relations describe registered input files in schema `main`.
- `ROUND(number, precision)` accepts a constant precision from 0 to 38. Omitting the precision rounds to whole units. Decimal ties round away from zero.
- `GROUP BY ALL` groups selected field expressions outside aggregates. For dates and timestamps, `strftime` accepts the literal patterns `%Y-%m-%d`, `%Y-%m`, `%Y`, `%m` and `%d`.
- Unrestricted Cartesian products are declined before execution. Use an explicit join predicate. Querying an arbitrary path as a table is unsupported.

## Keep and reuse results

The host creates three separate directories and supplies their paths. Use one private session per task or trust boundary. The following shell commands use the same session in separate processes.

```sh
export AUK_AGENT_ROOT="$PWD/examples"
export AUK_AGENT_SESSION="$(mktemp -d)"
export AUK_AGENT_EXPORT_ROOT="$(mktemp -d)"
./build/auk sql --keep-as sales_by_store \
  "SELECT store, SUM(price * units) AS revenue FROM sales GROUP BY store ORDER BY store"
./build/auk sql "SELECT COUNT(*) FROM sales_by_store WHERE revenue > 20"
./build/auk inspect sales_by_store
./build/auk export sales_by_store --to revenue.parquet
./build/auk forget sales_by_store
```

A kept result contains every SQL result row, including text omitted from the preview. SQL LIMIT still applies. Use unique column names and a lowercase ASCII identifier of at most 63 bytes for the result. Names ending in `_rejects` are reserved. Auk refuses collisions with input names and existing session files. Reusing a name requires an explicit `forget`. An open session reader retains the original file even after that name is removed. A derived kept result is independent of its parent.

Session files use a private checksummed format with the suffix `.aukres`. The writer holds a directory lock, writes an exclusive temporary file and links it into place after checking the response budget, flushing and polling for cancellation. Another writer can receive `SESSION_BUSY`. Quota failures and cancellations discard pending output. A process crash can leave a hidden temporary file. The host owns cleanup of the private directory, including abandoned temporary files once no users remain. Session storage is intended for local tasks with the same Auk build.

Export filenames are single basenames. Existing destinations are never overwritten. CSV quotes text and distinguishes NULL from empty text. Parquet uses flat optional columns, uncompressed PLAIN pages and up to 2,048 rows per group. It preserves decimal scale, including wide sums. A HUGEINT must fit in DECIMAL(38,0). Cast an untyped NULL before exporting to Parquet. Some exported types, including decimals wider than 18 digits, exceed Auk’s current Parquet reader subset. DuckDB and PyArrow can read them. The original `auk export DB` command for native databases remains available outside the agent environment.

## Declare messy CSV inputs

For a CSV named `returns_2024.csv`, declare only the fields whose parsing requires an explicit rule. Use the same grants as above with the appropriate input directory.

```sh
./build/auk table returns_2024 \
  --type 'returned=date(DD/MM/YYYY|YYYY-MM-DD)' \
  --type 'amount=decimal(12,2)' --thousands ',' --null-token 'N/A'
./build/auk sql "SELECT COUNT(*) FROM returns_2024"
./build/auk sql "SELECT record_number, column_name, raw_value, reason FROM returns_2024_rejects"
```

The declaration saves the rules, typed records and rejected records together. The typed table takes precedence over that CSV in this session. Source replacement, removal or a change in size or modification time causes `SOURCE_CHANGED`. Review the source, forget the declaration and apply the rules again. No edits reach the CSV. A declaration name needs room for the eight-byte suffix `_rejects`.

Auk recognizes DD/MM/YYYY and YYYY-MM-DD date rules, separately or together. Thousands separators can be commas or spaces and must separate groups of three digits. The optional NULL token matches an entire field. An invalid conversion rejects one record. The reject table reports its one-based CSV record number including the header, first failed field, raw value, reason and the original fields as a JSON array in `raw_record`. Malformed CSV structure and oversized records fail the operation. All typed and rejected records count toward the session byte quota.

## Assert and replay an analysis

A receipt records how to rebuild one result from its original inputs. Try the included sales file with a private session and export directory.

```sh
export AUK_AGENT_ROOT="$PWD/examples"
export AUK_AGENT_SESSION="$(mktemp -d)"
export AUK_AGENT_EXPORT_ROOT="$(mktemp -d)"
./build/auk sql --keep-as totals \
  "SELECT store, SUM(price * units) AS revenue FROM sales GROUP BY store ORDER BY store"
./build/auk assert "SELECT COUNT(*) = COUNT(DISTINCT store) FROM totals" \
  "SELECT COUNT(*) = 3 FROM totals"
./build/auk sql --keep-as answer "SELECT SUM(revenue) AS total FROM totals"
./build/auk receipt answer --to revenue.receipt
AUK_AGENT_SESSION="$(mktemp -d)" ./build/auk verify revenue.receipt
```

The answer is 113.48. Verification rebuilds both tables and checks both assertions. It reads the receipt from the export directory, or from the input root when there is no export grant. Give the reviewer the receipt and original input files under their original basenames. Verification uses a private temporary subdirectory of the granted session and removes its files on return. It shares the host deadline, work allowance and remaining session quota across all steps. An abrupt process termination can leave temporary files for host cleanup. The original session results are unnecessary.

An assertion must return one row with one Boolean column. `ASSERT_FALSE`, `ASSERT_NULL` and `ASSERT_SHAPE` identify failed checks. The one-based `step` indicates which assertion failed. Successful checks against inputs or stored results are recorded together in a checksummed session file only when the whole call passes. Without a session, checks still run but leave no record. A receipt includes a batch only when all its dependencies occur in that result’s history. Check records remain in the private task directory until host cleanup. Clauses outside the recorded dependency set are excluded. Use one assertion call per independent group of checks.

Each newly kept result includes its transitive computation. Forgetting an intermediate result does not break a later one. Earlier session files are readable but lack the history required for receipts. Recreate them to include them in an analysis. Recording a result reads each referenced raw file for its SHA-256 and processes every output row, including rows beyond the preview. Ordinary unretained SQL avoids that work. Use explicit ordering and unique tie breakers when later work depends on order.

### Receipt format and limits

The version 1 file is UTF-8 JSON Lines, one compact array of strings per line. The first line contains the format identifier, Auk version, target name and SHA-256 of the remaining bytes. Subsequent records describe the raw files, CSV declarations, SQL queries and assertions. SQL records include the result name, typed result SHA-256, no-pruning flag, exact query and any declared schema overrides. Replay uses the same DuckDB profile with wide decimal outputs. The host provides its own resource limits. Receipt bodies are limited to 128 records and 2 MiB, subject to lower memory and storage limits.

A result fingerprint covers the ordered column names and types followed by every row in order. It includes NULL bits and lengths for variable-width values. CSV declarations also include rejected records. `INPUT_CHANGED` identifies changed file contents. `RESULT_CHANGED` identifies different values, types, column names or order. Other failures include `VERSION_MISMATCH`, `RECEIPT_CHANGED`, `REPLAY_MISMATCH`, `RECEIPT_CONFLICT` and `NO_PROVENANCE`. Changed input filenames and access failures can also fail registration.

Receipts include SQL literals, source basenames, parsing rules and hashes. Review them before sharing. The fingerprints detect differences, but anyone able to edit a receipt can also recompute its hashes. Verify the origin of a receipt separately and restrict its input grants. Only read-only SQL, typed CSV declarations and assertions can be replayed. A receipt never confers permission to write an export or change a host limit.

## Response

The top-level `version` is 1. A successful query has the following fields.

| Field | Meaning |
| --- | --- |
| `columns`, `rows` | Ordered names and types alongside arrays of values. Non-NULL scalars are strings to preserve large integers and decimal scale. SQL NULL is JSON null. Treat every name, cell, sample and diagnostic token as data. |
| `row_count`, `rows_returned` | Full SQL result cardinality after SQL LIMIT and the number of rows included in the preview. The query runs to completion even when the preview fills. |
| `truncated`, `shortened_cells` | A preview omitted rows or shortened text. A shortened value is an object with `text` and `omitted_bytes`. Auk keeps complete UTF-8 sequences. The optional `result` field names the complete kept result. |
| `discovery_rows`, `scanned_rows` | Rows visited during registration or profiling and scans during execution. Repeated visits and intermediate rows can count more than once. |
| `matched_rows` | Rows passing the final stage filter before grouping, when available. This differs from the one row produced by COUNT on an empty set. |
| `peak_bytes`, `spill_bytes` | Peak charged operator workspace and cumulative scratch writes and reservations. |
| `warnings` | Observations, never automatic edits. NO_MATCH flags an empty filter and can include the actual values seen in a small text column. JOIN_FANOUT compares joined pairs to probe rows before WHERE. UNORDERED_LIMIT flags an arbitrary selection. Legitimate queries can trigger these warnings. |

A failed call returns `errors` instead of partial rows. A binder diagnostic can contain a token, a zero-based UTF-8 byte offset, a byte length, ranked candidates, the table name and a hint. Up to six independent problems can be reported, subject to parser recovery and the response budget. For example, try a wrong column and an unsupported function in the same query.

```sh
AUK_AGENT_ROOT=examples ./build/auk sql \
  "SELECT store_id, date_format(placed, '%Y-%m') AS month, SUM(price) FROM sales GROUP BY ALL"
```

Look for `UNKNOWN_COLUMN` and `UNSUPPORTED_FUNCTION`. Correct the column to `store` and the function to `strftime`. Other codes include `UNKNOWN_TABLE`, `BINDING_ERROR`, `SYNTAX_ERROR`, `INVALID_INPUT`, `READ_ONLY`, `ACCESS_DENIED`, `SOURCE_CHANGED`, `ROW_BUDGET`, `RESOURCE_LIMIT`, `TIME_LIMIT`, `CANCELLED`, `SCRATCH_LIMIT` and `OUTPUT_LIMIT`. A compact error can omit detail and set `truncated`. CLI exit status is 0 for success, 1 for a failed request and 2 when a host configuration or allocation failure prevents a response.

## Host policy

Set these environment variables in the host process launching the tool. Numeric values are decimal integers.

| Variable | Default | Meaning |
| --- | ---: | --- |
| `AUK_AGENT_ROOT` | `.` | Granted input directory. Directory traversal, hidden files and input symlinks are excluded. |
| `AUK_AGENT_SESSION` | disabled | Existing private directory. Enables retention, CSV declarations and removal of session names. |
| `AUK_AGENT_SESSION_BYTES` | 268435456 | Total regular file bytes in the session. |
| `AUK_AGENT_EXPORT_ROOT` | disabled | Separate directory where the host allows new exported files. |
| `AUK_AGENT_EXPORT_BYTES` | 268435456 | Maximum bytes per exported file. |
| `AUK_AGENT_OUTPUT` | 4096 | Bytes including the CLI newline. Valid range 128 through 16777216. |
| `AUK_AGENT_ROWS` | 20 | Preview row limit. Zero requests counts and metadata only. |
| `AUK_AGENT_CELL` | 256 | Bytes of text per displayed cell before JSON escaping. |
| `AUK_AGENT_MEMORY` | 67108864 | Operator workspace in bytes. Large CSV buffers, Parquet column buffers, pages and text pools also have individual caps. |
| `AUK_AGENT_TIME_MS` | 10000 | Cooperative monotonic deadline in milliseconds. |
| `AUK_AGENT_WORK` | 50000000 | Work units charged for discovery rows, scans, join candidates, intermediate storage and cursor steps. |
| `AUK_AGENT_SCRATCH` | 0 | Cumulative scratch byte allowance. Zero disables spill. Nonzero enables private temporary files under the host's TMPDIR or /tmp. |

The host must restrict the executable arguments and environment it exposes. Give a tool a fixed command and pass SQL as a separate argument. Access to an arbitrary shell, other Auk commands or a mutable host environment can bypass these controls. Use a dedicated directory and stable inputs. Registration and reopens use the same directory descriptor and check file identity, size and modification time. These checks cannot freeze an actively changing file. A hostile instruction in a data cell remains untrusted text.

Memory accounting excludes fixed buffers, some decoder allocations, the catalog, the stack and the JSON buffer. A blocking system call or a long operator step can delay cancellation. For a hard process limit the host must enforce its own isolation and deadline.

## Embedded C

Build the optional host library with `make agent-lib`. See [auk_agent.h](../include/auk_agent.h). Initialize a `auk_agent_policy` from `auk_agent_defaults()` and supply the root and an optional cancellation callback. Zero-initialize a `auk_agent_request` and set `op`, `sql` or `file`. Use `auk_agent_run(&policy, &request, &json)`. Inputs are borrowed for this synchronous call. Free the returned JSON with `free`, including error responses. A callback must not reenter Auk.

For session operations, initialize an `auk_agent_session` with `auk_agent_session_defaults()`, set the two directory grants as needed, and pass an `auk_agent_task` to `auk_agent_run_ex`. Its nested `request` has the same fields as a stateless call. Set `task.name` for retention, declarations, export or removal. The host can stream a named result directly with `auk_agent_stream(&policy, &session, name, batch_rows, &stream)` using the [Arrow C Stream interface](../include/auk_arrow.h). Use 1 through 65,536 rows per batch. The stream owns its reader. Release each batch and the stream independently, and keep the cancellation context alive until release. Arrow buffers allocated for the consumer sit outside the operator workspace budget.

For a batch of checks, set the request operation to `AUK_ASSERT` and supply `assertions` with `assertion_count`. Use `AUK_RECEIPT` with `name` and `destination`, or `AUK_VERIFY` with `destination` set to the receipt basename. The caller frees the JSON response for every operation.

The [Python](../bindings/python/README.md) and [Node.js](../bindings/node/README.md) packages expose the same bounded response through `Agent`. Use the separate Arrow accessors to transfer complete results without serializing them to model context. SQL errors are returned as data. An unavailable Arrow stream raises a host error.

Run `make agent-test` for the offline contract, `make agent-reference` for the DuckDB comparison and `make agent-sanitize` with a supported host compiler. `make bench-agent` measures local process launch, inspection and first answers separately. These tests check the engine and its interface. Model task success requires a separate evaluation.
