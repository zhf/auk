# Auk’s DuckDB C API subset

[aukdb.com](https://aukdb.com)

The optional `libauk_duckdb` library implements 151 functions from the DuckDB 2.0.1 C header. It runs SQL through Auk’s own compiler and catalog using the DuckDB SQL profile. It has no DuckDB runtime dependency. `duckdb_library_version()` identifies Auk.

Use this library for clients whose calls are declared in the supplied `duckdb.h`. Rebuild the client and select one provider at link time. Both libraries define the same C symbols. Avoid loading them together, mixing handles, replacing a system library or relying on the full DuckDB ABI. DuckDB’s C++ classes, extensions, database format and language bindings are outside this interface.

## Run the example

From the Auk source tree, `make duckdb-example` compiles the complete C17 example with FTLC. `make duckdb-libs` builds conventional static and shared libraries using the host C compiler. For static linking from the source tree, run

```sh
cc -std=c17 -Icompat/duckdb examples/duckdb_client.c \
  build/compat/libauk_duckdb.a -pthread -lm -o build/client
./build/client
```

From an extracted `auk-duckdb-c` archive, run

```sh
cc -std=c17 -Iinclude examples/duckdb_client.c lib/libauk_duckdb.a -pthread -lm -o client
./client
```

For shared linking, replace the archive argument with `-Llib -lauk_duckdb -Wl,-rpath,"$PWD/lib"` in the extracted directory. The example creates an in-memory table, inserts three rows and reuses a grouped query with two different cutoffs. It prints

```text
1 Paris 5
1 Tokyo 10
6 Tokyo 7
```

## Connections and tables

- Open an empty shared in-memory catalog with `duckdb_open(NULL, &db)`. An empty string and `:memory:` work too. Connections see completed changes from other connections on the same database. Use a separate connection and statement per thread. Readers can run concurrently. Table changes hold an exclusive lock.
- `duckdb_open_ext` accepts a config. Supported settings are `auk_wide_decimals` (true or false, default false), `threads=1`, `auk_workers` (1 through 16), `access_mode` (automatic, read_only or read_write), `default_null_order` (nulls_first or nulls_last) and `memory_limit` (bytes, KB, MB, GB, KiB, MiB or GiB). Unknown settings fail. The default 64 MiB limit applies separately to each query workspace and to all resident table rows combined. Parameter copies, output arrays, metadata and fixed buffers use additional memory.
- A path ending in `.aukdb` creates or reopens a writable [Auk catalog directory](../../docs/STORAGE.md#multi-table-catalogs). Close all connections and outstanding handles to release its lock. For multiple clients use one database and separate connections.
- A single-table path must point to an existing Auk `.auk` or `.aukpack` file. This opens a read-only table named `events`, regardless of the configured access mode. The adapter rejects native files with a recovery warning or uncommitted tail. Inspect the latter with `auk info` before deciding how to recover.
- A `.duckdb` path opens an existing [DuckDB checkpoint](../../docs/DUCKDB_FILES.md) read-only. Explicit `READ_WRITE` fails. On an idle, writable in-memory catalog, use a separate `ATTACH 'analytics.duckdb' AS analytics (READ_ONLY)` statement to register its tables under an alias. The attachment remains visible to connections sharing the database until the database is released.
- The optional `auk_duckdb.h` extension registers an immutable file on the shared catalog. For example, `auk_duckdb_register_file(conn, "events", "events.csv", "bigint,bigint", &error)` reads column names from a header. Pass NULL for the type list for self-describing Parquet, packed and native files. Keep source files available and unchanged. Use `duckdb_free(error)` to release a supplied error message.

## Parallel aggregates

The default is one worker per request. To opt in, set the Auk-specific `auk_workers` option on the config before opening the database. For example, given a `duckdb_config config` returned by `duckdb_create_config`, call

```c
duckdb_state status = duckdb_set_config(config, "auk_workers", "8");
```

Check the return value, pass the config to `duckdb_open_ext`, then destroy the config. Use this setting only with Auk. The DuckDB-compatible `threads` setting still accepts only `1`. A worker count is an upper bound per executing query, including the caller. Multiple connections can run their own teams at the same time. Start with one worker for many simultaneous readers.

Eligible resident scans divide complete column blocks among workers. The read lock keeps data and shared join indexes stable. Each worker owns its expression buffers and partial groups. For order-independent batch reductions, workers take the next available block as they finish. Ordered runs retain contiguous partitions. The caller merges partials, finishes aggregate conversions and applies HAVING, final sorting and limits. Eligible operations include COUNT, fixed-width MIN and MAX, integer and decimal SUM and AVG, and some grouped multi-table joins. A count grouped by an ordered integer join key can count matches on the build side before probing.

The row executor can also split eligible grouped COUNT(DISTINCT integer) queries. Each worker deduplicates its own values. The caller assigns final group numbers. With a single compact integer distinct count, at least 65,536 worker-local entries and at most 65,535 output groups, workers use the local counts to place compact values in private slices by final group. The last pass tags each value by group number so that repeated values across partitions count once. When there are enough groups and values, workers count disjoint ranges of groups. Each needs a private 128 KiB tag table. The count runs serially if the extra tables would exceed the workspace budget. No shared hash table or atomic increment is needed. Multiple aggregates, wider values and limited workspace retain the serial union. Independent resident subqueries can share read-only membership sets for this execution. A large probe can use a bitmap of up to 8 MiB, subject to the remaining workspace. The scanner can skip an ordered non-null block if the bitmap contains no candidates within its bounds. NULLs in the set disable this pruning. Eligible scalar aggregates reuse scratch buffers but reset totals for every outer row. Ordered SUM groups with a selective HAVING comparison keep both partition edges for the final merge. If any worker would exceed the buffer for surviving groups, Auk runs the ordinary ordered reduction.

For a single non-null integer grouping column with a small observed range, workers can address aggregate state by key and merge occupied slots. Other eligible grouped joins can reuse worker groups when the keys are already in order. Equal keys on opposite sides of a partition boundary still contribute to a single group. A small set of repeated ORDER BY values can use stable counting passes. Larger domains fall back to comparison sorting with the original tie order.

General parallel query scans require at least 65,536 rows and use at most one worker per 32,768 input rows. The grouped join-count path considers the size of the build input. Small inputs, insufficient workspace, some DISTINCT aggregates, floating-point sums and averages, order-dependent functions, windows, complex subqueries and spill can use serial execution. The worker buffers and partial groups share one query budget. The adapter can retry serially after a declined optimization or evaluation error. As with other queries, operating-system thread stacks are outside the operator budget.

## SQL and binding

Use one statement per call, up to 1 MiB. The catalog supports SELECT, WITH, VALUES and EXPLAIN within Auk’s SQL subset. Table setup supports `CREATE TABLE [IF NOT EXISTS]` with typed columns or `AS SELECT`, `INSERT INTO` with an optional column list and VALUES or a query, and `DROP TABLE [IF EXISTS]`. An insert either appends every row or leaves the prior rows intact. In-memory tables live for the life of the database. A `.aukdb` catalog persists committed changes. Constraints and general schema management remain unsupported.

Use `BEGIN`, `COMMIT` and `ROLLBACK` as SQL commands. The [transaction guide](../../docs/COMPATIBILITY.md#transaction-contract) covers snapshots, table-level write conflicts, prepared execution and handle lifetimes. UPDATE and DELETE support WHERE, RETURNING and one additional resident FROM or USING table. The single-target tuple assignment form evaluates all expressions using the original row. Errors while evaluating a later row also discard earlier work.

The database supports scalar `CREATE MACRO`, `SET default_null_order`, `SET immediate_transaction_mode` and `CHECKPOINT`. The latter rotates the manifest for a durable database outside a transaction.

Use up to 16 tables and 32 columns per table. Names are limited to 63 bytes. Prefer explicit aliases for computed columns. Generated names can differ between providers. Use one style of parameter per statement, with at most 32 occurrences.

| SQL | Binding |
| --- | --- |
| `SELECT ?::INTEGER + ?::INTEGER` | Bind slots 1 and 2 in order |
| `SELECT $2, $1, $2` | Numbering must start at 1 without gaps. Repeated numbers share a value |
| `SELECT $city::VARCHAR` | Look up `"city"` using `duckdb_bind_parameter_index` |

Bindings are one-based. Row, column and chunk indices are zero-based. Bind all parameters before execution. Bound strings are copied. Values survive repeated executions until rebound or cleared. Explicit casts help when the parameter type is ambiguous. An unresolved projection reports one column named `unknown` of type `DUCKDB_TYPE_INVALID`. Casts nested around a parameter report the innermost target. Conflicting direct casts of one unbound parameter leave its type invalid even if the result type is known. Inspect the executed result for actual output types. A type or catalog change may cause recompilation.

Auk represents BOOLEAN, SMALLINT, INTEGER, BIGINT, signed HUGEINT, finite FLOAT and DOUBLE, DATE, TIME, TIMESTAMP and TIMESTAMPTZ (microseconds), DECIMAL with precision up to 18 by default or 38 with `auk_wide_decimals=true`, UTF-8 VARCHAR up to 1 MiB and SQL NULL. Small and unsigned integer bindings widen to supported signed types. FLOAT binds and fetches as binary32. Use `duckdb_bind_timestamp_tz` with a `duckdb_timestamp` containing UTC microseconds. TIMESTAMPTZ vectors use the same physical layout and retain logical type `DUCKDB_TYPE_TIMESTAMP_TZ`. Text output uses UTC. Named time zones and session zone changes are unsupported. For a DECIMAL column with precision above 18, read each coefficient from a `duckdb_hugeint` in the data vector. DATE averages have TIMESTAMP_NS metadata. Casts, overflow errors, SQL syntax, date ranges and implicit conversions follow Auk’s limits.

## Buffered appends

The example in `examples/duckdb_appender.c` uses the standard C API to append a nullable column and query the result. Run `make duckdb-appender` in the source tree. In an extracted C adapter package use the same compiler command as the first example with `examples/duckdb_appender.c`.

1. Create the destination table. Call `duckdb_appender_create(conn, NULL, "readings", &writer)`. The default schema is `main`. The extended entry point also accepts the in-memory catalog name `memory`. Only writable resident tables are eligible.
2. For each row, append one typed value per active column and call `duckdb_appender_end_row`. The begin call is optional. Use `duckdb_append_null` for a missing value. Auk tables have no declared defaults, so `duckdb_append_default` also inserts NULL. Text is copied. A rejected input leaves the current slot available for correction.
3. Call `duckdb_appender_flush` to publish complete rows. In autocommit, other connections see the batch after the write lock is released. Inside an explicit transaction, flush publishes into the private snapshot. Complete and close the handle before the transaction ends. A pending batch cannot cross a transaction boundary. A failure during publication rolls back the entire batch and invalidates the handle. A dropped and recreated destination also invalidates outstanding writes. An incomplete row must be completed or cleared before flushing.
4. Call `duckdb_appender_close` to flush and finish, then `duckdb_appender_destroy`. Destroy also attempts to close an open handle. Always destroy a non-NULL handle, even after a failed create. Check the borrowed message from `duckdb_appender_error` before destruction, or take an owned copy with `duckdb_appender_error_data` and release it with `duckdb_destroy_error_data`.

Each Appender owns a private staging buffer with its own memory limit, initialized from `memory_limit`. Flush regularly to bound memory. The adapter has no background flush. `duckdb_appender_clear` discards the partial row and all unpublished rows. Changing the active column list flushes previous rows. Use `duckdb_appender_add_column` to select and reorder columns. Unselected columns receive NULL. Use `duckdb_appender_clear_columns` to restore the full schema. Use a single thread per Appender.

The row API can store a matching Boolean or integer directly. Narrowing conversions remain checked. Switching to a partial column list clears earlier values so omitted columns remain NULL.

For an empty destination with compatible storage and enough resident budget, the Appender transfers its private blocks and dictionary to the table under the write lock. When a populated table receives at least 16,384 rows of fixed-width or dictionary-encoded data, the Appender can translate the incoming dictionary codes and link its blocks in input order. Translation finishes before publication and any existing row-location indexes are invalidated. If translation or the block reservation fails, Auk rolls back dictionary growth before trying the transactional copy. Small batches and plain text use the copy path on populated tables. Small strings are copied into the pending row before the caller can change their bytes.

### Writable chunks

`duckdb_vector_assign_string_element_len` and `duckdb_append_varchar_length` copy the specified byte count, including leading and embedded NUL bytes. The versions without a length stop at the first NUL. Use `duckdb_string_t_length` with `duckdb_string_t_data` to read the full vector value. Invalid UTF-8 still fails validation. Auk's existing `duckdb_bind_varchar_length` contract rejects embedded NULs in prepared bindings.

Use `duckdb_create_data_chunk` with an array of logical types from the supported scalar subset. You can release the type handles after creation. Fill each vector using its physical type, use the string assignment functions for VARCHAR and set NULLs through the validity mask. Auk allocates that mask with every vector. Set the row count with `duckdb_data_chunk_set_size`, up to `duckdb_vector_size()` rows.

`duckdb_append_data_chunk` copies the selected columns in order. For complete chunks of matching INTEGER, BIGINT and dictionary-encoded VARCHAR fields, it fills each destination vector directly. A failed chunk also rolls back new dictionary entries. It accepts owned chunks and chunks fetched from a result produced by this library. A failed conversion discards the entire incoming chunk and leaves earlier buffered rows intact. Reset an owned chunk for reuse with `duckdb_data_chunk_reset` or free it with `duckdb_destroy_data_chunk`. Treat chunks borrowed from a result as read-only. Do not pass handles between different libraries.

## Loading registered files

For `CREATE TABLE target AS SELECT * FROM source` and plain column selections from a registered file, the adapter can build private column blocks as records arrive. The same path supports a reordered selection and column aliases. It validates all source fields, including unselected ones. Only a successful scan publishes the table. Failed imports free the partial table and its dictionary. The optimization does not apply to general expressions, filters, sorting, limits or self-inserts.

Regular CSV files of at least 512 KiB can use the configured `auk_workers` cap. Each partition gets at least 256 KiB of input on average. Workers use the normal typed parser, private dictionaries and a share of the remaining resident budget. The caller merges dictionary entries in input order. Workers translate the codes in their own blocks in parallel. The caller then links the blocks in file order. If a physical line break splits a quoted field, or if any partition or merge fails, Auk discards the private data and retries serially. This preserves record and field diagnostics. Keep the input unchanged until the import finishes. Other registered formats and direct queries over CSV still use their existing readers.

For eligible CSV imports, Auk samples up to 512 rows to choose a representation for each text column. Repeated labels can share dictionary codes. For columns with many distinct values, the importer appends bytes to a buffer per block and column. Each row stores a four-byte end offset. The validity bitmap distinguishes NULL from an empty string. Completed blocks shed spare buffer capacity before publication when possible. This choice affects memory use and eligibility for dictionary operations. A sampled prefix with a different distribution from later rows can give a poor estimate. Subsequent inserts use fresh blocks with owned spans for plain text and keep dictionary codes for encoded columns.

Bulk CSV blocks initially store eligible INTEGER and BIGINT values and fixed-point coefficients in signed 32-bit slots. A value outside that range widens the column in its block before the write. That worker uses 64-bit slots for the column in later blocks. Low-cardinality dictionary columns start with byte codes and widen to 32-bit codes when needed, including during dictionary merging. A block keeps its initial allocation and any widened vector until the block is released. The resident budget covers both.

Column widths can vary within one table. Readers widen values on access. SQL types, precision, NULL handling and durable file formats are unchanged. Incremental writes and tables reopened from a durable catalog use their usual physical layout.

## Resident integer indexes

At the end of CREATE TABLE AS SELECT the adapter can build row-location indexes for non-null INTEGER or BIGINT columns. This is part of load time. A table needs at least 8,192 rows and fewer than 2³²−1 rows. The implementation considers observed key spans from 32 to four times the row count, subject to the number of blocks, duplicates and available memory. The indexes for a new table can consume at most one eighth of the remaining resident budget. They contain only positions and links. Duplicate positions retain input order.

A writer discards the destination’s indexes before appending. It can reclaim other tables’ indexes under memory pressure. Queries retain the existing execution-local hash and scan alternatives when an index is absent. Reusing a prepared statement after an insert sees the new rows. These optional indexes are not stored in native files or saved plans.

## In-memory scans

The adapter stores resident tables in column blocks. DATE columns use signed 32-bit day counts. Wide bulk imports can use up to 1 MiB of vector data per block when budget permits. Incremental writes retain the 256 KiB target. A table starts with space for up to 16 rows. Each new block grows the table’s capacity toward the next power of four until it reaches a full block boundary. Later blocks hold up to 16,384 rows, with smaller capacities for wide tables and small budgets. The table memory limit includes allocated vector capacity, validity maps, per-block indexes and owned text and HUGEINT bytes. A partially filled block can reserve more space than the values it currently holds. Failed inserts release new blocks and copied strings and restore the original tail block’s index.

For an INTEGER or BIGINT column, the predicate `k >= ? AND k < ?` can skip blocks whose bounds exclude the range. Either bound can be an integer literal or a bound parameter. Use the same column on both sides and bind matching integer types. Blocks track NULLs and whether their keys are ordered. An ordered, non-NULL block can use binary search to find the matching slice for an aggregate.

Queries without a filter or with the supported range can compute COUNT(*), COUNT, SUM, MIN, MAX and AVG together when their arguments all read one INTEGER or BIGINT column directly. Auk evaluates the final expressions, casts and HAVING through the usual catalog executor. Scattered keys can make every block overlap a narrow range. There is no requirement to sort before inserting.

## Multiple tables and correlated predicates

The catalog compiler accepts connected comma joins with WHERE equality keys. Explicit INNER, LEFT, RIGHT, FULL, SEMI, ANTI and CROSS joins are supported. Non-equality predicates can require a nested loop. On a keyed LEFT or RIGHT join an additional AND condition can use both inputs. It must reference the build input. Two-table comma joins with non-equality comparisons can use nested loops. Expression lists in IN and NOT IN, BETWEEN, LIKE, UTF-8 substring extraction and simple or searched CASE are available within the existing program limits.

Resident integer joins can index row locations in immutable column blocks and read only referenced fields. A missing key can eliminate a probe before the remaining fields are read. Dense key ranges use direct offsets. Sparse keys use hash buckets and verify collisions. Duplicates retain input order.

For a filtered unique index, Auk can reuse the original row locations and allocate one byte per key slot to mark eligible rows. The selection belongs to one execution. Rebinding a parameter builds a new selection. A multi-table join can omit individual bounds checks when a block has no NULL keys and both endpoints lie inside the lookup range. Missing keys within that range still reject the row.

The [predicate evaluator](vector/predicate.c) can test local conditions before an inner join. For an OR, every branch must imply a restriction on the same input. Partial tests keep UNKNOWN candidates and the executor evaluates the original WHERE on surviving rows. Expressions that could raise errors restrict how far predicates can move. A right-only ON condition can filter a batch join’s build input when the entire condition is supported. This preserves NULL extension for unmatched left rows.

When a grouped inner join probes a unique index with repeated adjacent keys, Auk can reuse the build row and group slot if every grouping key comes from that row. ON, WHERE and aggregate arguments still run for each probe. An eligible count over a filtered join can search a packed text block for a required literal between percent wildcards. It checks row boundaries and evaluates the full LIKE pattern for candidate rows.

An in-memory aggregate used as the build input of an eligible equality join can supply immutable records directly. Limits, offsets, hidden fields and spill can require a separate copy. A scalar MIN or MAX over a materialized result can read just the requested fixed-width field.

For eligible inner joins with two dense integer lookups, a worker can sample the first sufficiently large block to decide which lookup to try first. The smaller directory goes first only when it rejects more sampled rows. Full predicates and joins still determine the result.

A correlated subquery with a leading equality between an integer field and an outer integer can use a temporary index on a non-null resident key. For an ordered column Auk searches a directory of block bounds, including duplicate runs that cross blocks. Other eligible keys use a direct or hashed lookup. Simple EXISTS checks can stop on the first match. NULL bounds, nullable inner keys and insufficient workspace can require ordinary scans. A compatible resident index can supply positions directly. A point lookup pushed through an eligible inner join uses the existing index and checks the remaining conditions downstream. A scalar aggregate with a single outer integer reference and a fixed-width result can reuse completed lookups in up to 2,048 slots per execution partition. Only an exact key match is reused. NULL keys, additional outer references and tight memory budgets retain ordinary evaluation. Filtered lookup tables and membership sets belong to the current execution. Inserts and new parameter bindings are visible on the next call.

A second integer equality or inequality immediately after the leading correlated equality can reject index hits before the engine copies row values. Each worker binds the inner and outer columns once per execution. The executor skips comparisons proved by an actual index hit. An unknown comparison keeps the row for normal SQL evaluation, including errors from later expressions. For scalar queries with repeated first keys, each worker may retain up to 64 candidate positions and their secondary keys. Longer chains use the normal iterator. Ordered lookups remember the start of the last search, including when a matching run crosses multiple blocks. A decreasing search key restarts the binary search.

After the first group evaluates a decimal SUM comparison in HAVING, Auk can align the scales of the aggregate and a constant, parameter or independent scalar threshold once per execution. Final range checks still apply to rejected groups. Correlated thresholds retain ordinary evaluation.

For an unfiltered single table grouped by one direct integer field, Auk checks the order within and across blocks. A non-null ascending key allows eligible fixed-width aggregates to finish one group at a time. A decrease or a NULL disables this optimization before any result is emitted.

## Shared reductions and join order

The row and batch executors can share repeated aggregate expressions across SELECT, HAVING and ORDER BY. For example, a matching global total can also come from completed groups.

```sql
SELECT category, SUM(cost) AS stock
FROM inventory
GROUP BY category
HAVING SUM(cost) > (SELECT SUM(cost) * 0.01 FROM inventory)
ORDER BY stock DESC;
```

When the scalar subquery is first needed, Auk checks the underlying resident inputs, join edges, filters, aggregate arguments and parameters. A compatible scalar aggregate merges wide states from **all** groups, including groups that HAVING or LIMIT will remove. COUNT and weighted AVG retain their non-NULL counts. This optimization requires one mergeable scalar aggregate. Correlated queries, DISTINCT reductions, floating-point SUM and AVG, incompatible projections and spill retain separate execution. Nothing is cached across executions.

When compiling a connected comma join, Auk prefers filtered inputs. For two competing indexed edges, it estimates output rows per incoming row as build rows divided by the larger available distinct key count. Without comparable counts, key position and table size break ties. This step fixes the connected join order at preparation time.

For eligible chains of at least three resident inputs, the batch executor resolves field projections to the original columns. Each inner join needs an integer equality key. Auk builds membership tables from the leaves. At each level, the executor samples up to 1,024 evenly spaced probe rows and records which independent lookups and local predicates each row passes. This measures correlations between filters and lookups with the current data and parameter values.

The [cost model](vector/cost.c) estimates work for each possible first step and the rows that will reach the next step. For up to eight tests it uses dynamic programming over subsets to minimize total estimated work. With nine to sixteen it greedily chooses the greatest additional rejection per unit of work. Lookup costs depend on memory footprint, key order and whether a second key must be compared. The estimated survivor count also informs the choice between dense and hashed group storage. Workers evaluate the complete conditions on actual rows. Estimates are recomputed each execution and never decide membership.

## Joined values and grouping

The adapter processes up to 256 qualifying rows per batch. Queries that need only membership can use compact tables of matching keys. When a query needs values from the joined tables, workers carry row positions for each input and gather selected columns. When the first test is a direct lookup, each worker collects up to 256 matching row positions before applying later tests. As rows drop out, the worker compacts those positions in the same buffers, preserving input order. A compatible unfiltered integer index can supply positions directly. Otherwise Auk builds a private lookup for the query. It can filter unique indexed build rows in parallel. The scan counter excludes point lookups on reused indexes.

For non-null blocks, the adapter can apply a range or a text dictionary comparison while populating a filtered unique index. A second lookup can collect candidate positions in batches before checking the other join key. The executor compares adjacent keys together only when the index links prove they are consecutive.

A scan with a compact range or a dense key filter can collect matching row positions before reading the remaining columns. Each eligible condition narrows that list in place. Nullable comparisons and complex expressions retain scalar evaluation where necessary to preserve SQL's three-valued logic.

Supported shapes include comparisons to valid constant date bounds, literal or parameter LIKE patterns, integer equalities between joined inputs, and grouping or arithmetic over fixed-width columns and dictionary text. A final projection before aggregation can compute measures and year keys. For example, the following query assumes integer equality keys, a dictionary-encoded region and fixed-width numeric measures.

```sql
SELECT region, yr, SUM(amount) AS revenue
FROM (
    SELECT r.name AS region, EXTRACT(YEAR FROM o.placed) AS yr,
           l.price * l.quantity AS amount
    FROM lines l, orders o, regions r
    WHERE l.order_id = o.id AND o.region_id = r.id
      AND o.placed >= CAST('2024-01-01' AS DATE)
) sales
GROUP BY region, yr
ORDER BY region, yr;
```

A repeated primary key on an indexed leaf can use a second equality against the probe input. Auk checks every candidate in the primary key's chain. If any probe has more than one qualifying match, Auk discards the partial reduction and runs the ordinary join, preserving the multiplicity of the matches. Sparse ranges, unsupported expressions and insufficient workspace can also require ordinary execution.

The first GROUP BY field can identify a whole group if it is a unique build key, or a probe key matched to one, and determines every remaining grouping field. Auk can recover dependent fields from the joined rows during final projection. For a bounded result ordered first by an aggregate, the heap can reject a strictly worse group before reading its other fields. Ties still use the complete list of sort keys. The aggregate still undergoes final conversion, including overflow checks. This optimization requires direct fields for the remaining outputs and no HAVING clause.

A non-null ascending integer grouping key on the probe input permits contiguous group storage and a merge of equal keys across worker boundaries. Unsorted inputs can still use ordinary group maps. These optimizations leave the saved-plan representation intact.

When a single consumer groups by a subquery's count and computes `COUNT(*)`, Auk can feed group counts directly into the outer aggregation. It stores frequencies for counts from 0 through 255 in a fixed array and uses the ordinary group map for larger counts. This includes zero counts from unmatched rows in a left join with `COUNT(right_column)`. Shared subqueries and inputs with ordering, limits, DISTINCT or HAVING retain their usual execution paths.

## Text dictionaries

A resident table can share a dictionary across its VARCHAR columns. In an encoded column, each non-NULL slot stores a 32-bit code, and each distinct UTF-8 value has an owned byte string. Code zero is reserved. NULL, the empty string and the literal `'NULL'` remain distinct. Tables created with less than 6 KiB left in the resident budget keep ordinary text spans. The dictionary grows from 16 entries. Growth and copies count against the resident budget, and a failing insert restores the original dictionary and releases new entries.

Text equality can resolve a parameter or literal once per execution. Group keys compare codes within a column. For an equality join, Auk translates the right table’s codes through the left table’s dictionary so insertion order need not agree. Text ordering, MIN and MAX use the original bytes. Text comparison is case-sensitive and does not perform locale collation or Unicode normalization.

The first 256 distinct labels stay individually accessible. Later pages start as individually allocated values. Once a page of 256 entries fills, the adapter can pack it into contiguous bytes, using a common width for equal-length labels and an offset table otherwise. Packing preserves the codes. If the temporary copy would exceed the budget, the original page stays valid. Partly filled pages and the hash index still consume space, so storage depends on the number and lengths of distinct labels. The dictionary is private to the in-memory adapter and does not change native file formats.

## Batch execution

On resident adapter tables, Auk can process up to 256 rows at a time. Eligible aggregate inputs include INTEGER, BIGINT, finite DOUBLE and DECIMAL expressions. The executor supports COUNT(*), COUNT, SUM, AVG, MIN and MAX, including aggregates on different columns. It can group by one or more integer or DECIMAL columns or expressions, and by dictionary-encoded text fields. COUNT, MIN and MAX also accept these text fields. It accumulates totals in a hash table and sorts the completed groups.

A single-table filter can compare a non-null block directly against a fixed-width bound and compact the surviving offsets in input order. Eligible SUM and AVG calls on the same expression share a sum and non-null count. Each function still converts the final value to its own result type. DISTINCT aggregates retain separate state.

Eligible arithmetic includes addition, subtraction, multiplication, negation, numeric casts, integer remainder and division with a DOUBLE result. Decimal coefficients stay exact through multiplication and scale alignment. Sums use a signed 128-bit intermediate for integer and decimal inputs. DOUBLE sums apply additions in input order across batch boundaries. Arithmetic, conversion and precision limits follow the catalog SQL rules.

An inner or left equality join between resident integer keys or between dictionary-encoded text keys can feed these aggregates or a direct projection. The lookup is built once per execution. If the build keys are dense and unique, each input batch can be matched directly. Repeated keys retain all matches in input order, and sparse keys use hash buckets. A NULL key never matches. A left row with no match contributes one NULL-extended row. A WHERE predicate on the right table runs after that extension.

A query can use the half-open range above on the left input, a simple integer or text column comparison against a literal or parameter, a NULL test on either type, or no filter. For example, after loading the orders table in the example, try

```sql
SELECT units % 2 AS parity, SUM(units * 3 + 1) AS weighted
FROM orders
WHERE units >= 3
GROUP BY units % 2
ORDER BY parity
```

The workspace budget includes batch vectors, group state, distinct sets, window columns and the join index. When a batch cannot fit, Auk releases its temporary data and tries the ordinary executor under the same limit. The ordinary executor also handles arithmetic errors, unsupported expressions, subqueries, file-backed inputs and spill execution. SQL support is unchanged.

## Fused grouped reductions

For a resident scan with one or two direct grouping fields, Auk can combine multiple SUM, AVG and COUNT computations. The group keys can be integers, decimals or dictionary-encoded text. This example assumes that the two text fields use dictionary codes and that the measures use fixed-point types.

~~~sql
SELECT region, status, SUM(units), SUM(price * units),
       AVG(price), COUNT(*)
FROM sales
WHERE placed <= CAST('2026-01-01' AS DATE)
GROUP BY region, status
ORDER BY region, status;
~~~

Auk checks each block independently. The product of the key ranges must fit 256 slots. Text ranges use the final table dictionary after CSV workers have translated their codes. A local count is shared by all non-null aggregate inputs. Up to seven sums use adjacent 64-bit slots. After processing a block, Auk merges those partials into the usual signed 128-bit accumulators. It converts each requested result to its SQL type at finalization.

Only blocks whose bounds prove all intermediate expressions and partial sums safe can use this path. The proof includes rows that the predicate will reject. If a rejected row might overflow, Auk uses the ordinary evaluator, which tests the filter before evaluating arithmetic. Nullable inputs, wide key ranges, unsupported expressions, DISTINCT aggregates, joins and insufficient workspace can also select the ordinary path. Eligible and ordinary blocks can contribute to the same result.

The implementation uses C17 loops. The compiler and target determine which loops use SIMD instructions.

## DISTINCT aggregates and windows

For grouped COUNT(DISTINCT integer) in the row executor, each set entry can use one 32-bit word while both the aggregate slot number and the nonnegative value fit 16 bits. The set widens if either exceeds those bounds. Each worker's set is merged using the final group numbers.

The batch path tracks distinct values separately for each group and aggregate. COUNT(DISTINCT ...) supports eligible integer, decimal, double and dictionary text inputs and ignores NULLs. SUM and AVG with DISTINCT can use the same path for integers and decimals. MIN and MAX are unaffected by duplicates. Floating-point DISTINCT sums and averages use ordinary evaluation to retain the original sorted addition order.

Single-stage, ungrouped resident projections can compute ROW_NUMBER, RANK, DENSE_RANK, LAG, LEAD and aggregate windows. Consecutive functions can reuse a row permutation. A change of ordering starts from the original input positions. Window ordering alone does not reorder the final result. OFFSET and LIMIT apply after all required frames have been evaluated.

Running and bounded integer and decimal sums keep signed 128-bit state. Bounded extrema retain potential minima or maxima in a deque. Integer SUM results preserve both limbs of the DuckDB HUGEINT representation. Bounded floating-point SUM and AVG use ordinary evaluation to avoid changing rounding through subtraction. So do queries that sort by a HUGEINT output, combine grouping and windows, require multiple stages such as QUALIFY, or exceed the batch workspace.

## Direct column results

A single-stage SELECT over resident tables can write columns directly into its materialized result, including eligible joins, LIMIT and OFFSET. This covers numeric expressions and plain BOOLEAN, DATE, TIMESTAMP and dictionary-encoded VARCHAR fields. A direct text result copies referenced values into its own storage once per distinct value per output column. Treat borrowed strings and vector data as read-only. Equal strings can share storage. The client still owns the result and can access it after destroying the prepared statement or closing the database. A chunk retains its backing arrays until the chunk is destroyed.

The direct path checks the vector and output capacity against the query budget. On a declined batch it discards the private output before retrying. Projections with SELECT DISTINCT, text conversions or general HUGEINT inputs, and queries needing unsupported expressions use the ordinary materialization path. There is no requirement to enable a new setting.

## Sorting and top-K

An eligible single-stage projection can use ORDER BY on supported columns and expressions, including keys that are absent from the output. Multiple keys can use different directions and NULL placements. Auk keeps scan order for exact ties. Include a unique final key if the ordering must also be deterministic across database providers.

A full sort keeps columns in memory and sorts row indices using stable radix passes. A dictionary key is ranked by its UTF-8 bytes. The rank table can be expensive for a large vocabulary. With LIMIT and OFFSET, the selector retains at most their sum in candidate rows. Large offsets can therefore require substantial memory. Expressions still run for the full qualifying input. Only the requested rows are copied into the returned columns.

The query budget covers sort columns, row indices, temporary ranks and output capacity. On insufficient workspace, the ordinary executor retries the query with the same budget. Window projections retain their full input until the frame calculations finish. Grouped output and spill execution use the ordinary sorter.

## Results and ownership

Each execution produces a materialized result. Choose either column/scalar access or chunks on a given result. The adapter provides no streaming cursor, nested value API or prepared statement cancellation.

- Check `duckdb_value_is_null` before reading a scalar. Use matching typed getters. A zero value can also indicate a failed conversion or invalid index. Legacy column arrays and NULL masks belong to the result.
- For chunks, call `duckdb_fetch_chunk` until it returns NULL, or use indexed access. Each chunk contains at most 2,048 rows. Check the validity bitmap before reading each value. A NULL bitmap means all rows are valid. For VARCHAR vectors use `duckdb_string_t_data` with `duckdb_string_t_length`. Vector strings need no terminating NUL. Destroy each chunk with `duckdb_destroy_data_chunk`. Vector pointers belong to that chunk.
- Release strings from `duckdb_value_varchar`, the data from `duckdb_value_string`, names from `duckdb_parameter_name` and `duckdb_prepared_statement_column_name`, and errors from `duckdb_open_ext` with `duckdb_free`. Internal getters, `duckdb_column_name`, result and prepare errors, config flag strings and version strings return borrowed pointers.
- Destroy logical type and error data handles with their corresponding destroy functions. Always destroy the result and prepared statement, including after a failed operation. Check `duckdb_result_error` or `duckdb_prepare_error` before cleanup. Disconnect each connection and close the database. Results own their data independently of the statement.

The compatibility declarations and standalone upstream tests are derived from DuckDB under the MIT license. See `DUCKDB-LICENSE`.
