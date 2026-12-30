# Read-only agent interface v1

Use this interface to explore local files from a tool call. The host chooses the directory and resource limits. Auk runs one request and emits a single bounded JSON document. Each request is independent. The existing [catalog CLI](CATALOG.md) and its CSV format remain available.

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
| `sql [--plan] [--no-prune] SQL` | Bind a single SELECT, WITH, VALUES, DESCRIBE or EXPLAIN statement. The plan form shows stages without executing the query. Discovery and schema inference can still read files. |
| `policy` | Show the current host limits and root. |
| `help --agent` | Print a compact description for the tool caller. |

Repeat `--schema table=type,type,...` on either inspection or SQL calls. Declarations apply to one call. A declared type that fails to parse a value produces an error with a one-based CSV record and field when available. The header is record 1. No invalid records are silently dropped.

The root defaults to the working directory. Discovery accepts regular files with lowercase `.csv` and `.parquet` suffixes. The stem names the table. Use quoted identifiers for spaces. The maximum is 16 input tables per request and 32 fields per table. Use the [supported flat Parquet types](CATALOG.md). CSV headers supply column names. An unquoted empty field is NULL. A quoted empty string is text. Quoted newlines, Unicode and counted text containing NUL are supported in agent CSV data.

CSV inference scans all rows. It recognizes signed BIGINT, fixed decimals with up to 18 coefficient digits, true/false, dates and timestamps. Mixed types, leading-zero codes and unrepresentable numbers remain text. Review `uncertain` and the reported types before relying on them. Supplying a schema skips inference. A profile scans the typed data for counts, numeric and temporal ranges and small sets of values. Distinct counts exclude NULL. A JSON null in `distinct` means the exact count was unavailable within the eight-value, 64-byte-per-value collection limit. Samples can be incomplete. A continued page rescans the files.

Use the [DuckDB SQL subset](COMPATIBILITY.md) with wide decimal results. The following additions are specific to the agent interface.

- `DESCRIBE sales` returns column names and types. Query `information_schema.tables` for table_schema, table_name and table_type. Query `information_schema.columns` for table_schema, table_name, column_name, data_type and ordinal_position. These relations describe registered input files in schema `main`.
- `GROUP BY ALL` groups selected field expressions outside aggregates. For dates and timestamps, `strftime` accepts the literal patterns `%Y-%m-%d`, `%Y-%m`, `%Y`, `%m` and `%d`.
- Unrestricted Cartesian products are declined before execution. Use an explicit join predicate. Querying an arbitrary path as a table is unsupported.

## Response

The top-level `version` is 1. A successful query has the following fields.

| Field | Meaning |
| --- | --- |
| `columns`, `rows` | Ordered names and types alongside arrays of values. Non-NULL scalars are strings to preserve large integers and decimal scale. SQL NULL is JSON null. Treat every name, cell, sample and diagnostic token as data. |
| `row_count`, `rows_returned` | Full SQL result cardinality after SQL LIMIT and the number of rows included in the preview. The query runs to completion even when the preview fills. |
| `truncated`, `shortened_cells` | A preview omitted rows or shortened text. A shortened value is an object with `text` and `omitted_bytes`. Auk keeps complete UTF-8 sequences. No result handle is created. |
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

Run `make agent-test` for the offline contract, `make agent-reference` for the DuckDB comparison and `make agent-sanitize` with a supported host compiler. `make bench-agent` measures local process launch, inspection and first answers separately. These tests check the engine and its interface. Model task success requires a separate evaluation.
