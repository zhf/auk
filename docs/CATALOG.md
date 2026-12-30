# Named tables and saved plans

The developer preview exposes a catalog through [auk_catalog.h](../include/auk_catalog.h) and the CLI. Use `--table` to register named inputs or omit input options for scalar SQL. Existing `--input` and `--lookup` queries keep the [range and SQL contract](../tests/SQL.md) and their dialect flags.

## Scalar queries and profiles

A SELECT without FROM starts with one implicit row. It scans no physical columns. WHERE can discard that row. A scalar aggregate over the resulting empty input still returns one row. Use an empty `auk_catalog` for the same behavior in C.

```sh
./build/auk query --sql 'SELECT 42 AS n, n+1 AS successor' --header
./build/auk query --sql 'SELECT COUNT(*), SUM(2) WHERE FALSE'
./build/auk query --dialect duckdb --sql 'SELECT ?, NULL IS DISTINCT FROM 5' --bind integer:7
```

The last two queries print `0,NULL` and `7,true`. A table-free projection can reuse an earlier alias. A bare `*` needs a table. Table-free SELECTs work inside CTEs, unions and saved plans.

| Behavior | Native catalog | DuckDB catalog |
| --- | --- | --- |
| Selection | Default or `--dialect native` | `--dialect duckdb` |
| Integral literals | BIGINT | INTEGER when it fits, then BIGINT and HUGEINT |
| SUM of INTEGER or BIGINT | BIGINT with a checked final cast | HUGEINT |
| Explicit scale-reducing decimal cast | Exact | Nearest with ties away from zero |
| Decimal division | Exact at the result scale | DOUBLE |
| Non-integer constant sort keys | Accepted | Rejected unless `--allow-constant-order` is set |

Both profiles accept `CAST(value AS type)` and postfix `value::type` for supported conversions. Numeric operations use checked bounds. `YEAR` and `EXTRACT(YEAR FROM ...)` use the UTC date. Timestamps cast to VARCHAR use a space separator with unnecessary trailing fractional zeros removed. Normal timestamp output keeps the UTC form. The DuckDB profile accepts `==`, integer operands for Boolean logic and SQL timestamp literals with an omitted seconds field. It rejects chained comparisons and reports a conversion failure when narrowing a wide sum outside BIGINT.

Use `--null-order first` or `--null-order last` to set the default for ORDER BY. An explicit `NULLS FIRST` or `NULLS LAST` takes precedence on each key. By default, dividing by zero is an error. `--null-on-division-by-zero` returns NULL for division or remainder by zero. Auk accepts finite FLOAT and DOUBLE values only and does not implement all DuckDB floating-point or cast semantics.

In C, `auk_compile` uses native defaults. Initialize a `auk_compile_options` struct to zero and choose `dialect`, `nulls_first`, `allow_non_integer_order` and `null_on_division_by_zero` as needed. Pass it to `auk_compile_ex`. The runtime reads the resolved decisions from each program. Inspect the returned `auk_status` and `auk_error`. `auk_catalog_error_class` supplies a diagnostic category including parser, binder, catalog, conversion and range errors.

```sh
dir=$(mktemp -d)
./build/auk compile --dialect duckdb --param bigint \
  --sql 'WITH amounts AS (SELECT ? AS v UNION ALL SELECT 1) SELECT SUM(v), MIN(v) FROM amounts' \
  --output "$dir/total.plan"
./build/auk-runtime run --plan "$dir/total.plan" --bind 9223372036854775807
```

This prints `9223372036854775808,1`. Use `::BIGINT` on the sum to require a signed 64-bit result. The explicit conversion fails on this input. The [compatibility guide](COMPATIBILITY.md#sql-coverage) covers SQL behavior. Use the native API or the optional [DuckDB C adapter](../compat/duckdb/README.md). The adapter has [separate client tests](../tests/duckdb_api/compare.py).

## Revenue by city

From the project root, run `make doctor`, then `make all runtime`. In a full release archive the two executables are already in `bin/`. Substitute `./bin/` for `./build/` in these examples.

```sh
./build/auk query \
  --table sales=examples/sales.csv --schema 'sales=bigint,bigint,date,decimal(12,2),bigint' \
  --table stores=examples/stores.csv --schema stores=bigint,text \
  --sql "$(cat examples/revenue.sql)" --bind date:2026-01-01 --header
```

[The query](../examples/revenue.sql) joins orders and stores by store ID. It includes orders placed on or after the supplied date. One Tokyo order has no price, so it contributes to the order count and leaves the total unchanged.

```text
city,total,orders
Singapore,55.98,2
"Paris, France",18.50,1
東京,15.00,2
```

## Declare input schemas

Each `--table NAME=PATH` registers one table. Names and aliases compare case-insensitively for ASCII. A CSV header defines field names in order. Quote a SQL identifier such as `"unit price"` with double quotes and double any embedded double quote. Use single quotes for SQL strings. A catalog can hold 16 tables, each with 1–32 fields. Names must be valid, nonempty UTF-8 and at most 63 bytes. Field names must be unique within each input.

| File or API | Schema and lifetime |
| --- | --- |
| CSV | Supply `--schema NAME=TYPE,...` in header order. Without a list all fields default to BIGINT. Each execution reopens the path, verifies the header and validates all rows. |
| `.parquet` | The flat file schema supplies names, types and nullability. The reader rechecks the schema and decodes one row group at a time. |
| `.auk` | The [format-1 or format-2 database](STORAGE.md) supplies `event_id` and `amount`. Registration holds the exclusive file lock and verified manifest through catalog destruction. Execution decodes one physical segment at a time. |
| `.aukpack` | An immutable, checksummed snapshot of a named table's schema and rows. Execution validates each record while streaming. A new file can replace the input between executions if it has the same schema. |
| `auk_catalog_table` | Borrow a range-engine table or a pinned native snapshot table. Release the catalog before releasing the underlying table. |
| `auk_catalog_arrow` | Borrow one flat Arrow record batch. Keep the array and backing buffers unchanged and alive until catalog destruction. Auk copies field names and descriptors at registration. |
| `auk_catalog_stream` | Read a stream into a private temporary file. Auk releases each incoming batch. The caller releases the stream. This table supports repeated scans. |

The catalog CSV reader processes data in 64 KiB blocks. For records contained in one block it can borrow field spans directly and decode common numeric and ISO date fields as it scans. It validates text in eight-byte groups for ordinary ASCII and checks non-ASCII text with the UTF-8 validator. The general reader handles records split across blocks, escaped quotes and malformed fields. Both paths preserve the difference between an unquoted empty field (NULL) and a quoted empty string.

On file registration omit the CSV type list for self-describing files. Supplying a list selects the CSV reader. Use different table names for different files. A self-join can reuse a registration under two SQL aliases. Keep paths and file contents stable during a call.

The catalog CSV reader accepts quoted fields, doubled quotes, embedded newlines and LF or CRLF record endings. An unquoted empty field is NULL. A quoted empty field is a zero-length string and fails numeric conversion. Text must be valid UTF-8 without NUL and has a 1 MiB limit. IDs and ordinary column names have no reserved type. CLI output uses CSV quoting, `NULL` for a missing value and `"NULL"` for that literal string. Request a header with `--header`.

### Values and parameters

Each `?` has its own type and position in textual order. For example, `--bind date:2026-01-01 --bind text:東京 --bind 10` supplies DATE, TEXT and BIGINT. Use `--null TYPE` for a typed NULL. An unprefixed value is BIGINT. A saved plan takes exactly the declared parameter types, precision and scale.

| Catalog type | Representation |
| --- | --- |
| `integer` | Signed 32-bit integer, also `int` or `int32` |
| `bigint` | Signed 64-bit integer |
| `hugeint` | Signed 128-bit integer, also `int128` |
| `float` | Finite binary32, also `real` or `float4` |
| `double` | Finite binary64 |
| `boolean` | `true` or `false` |
| `text` | UTF-8 in byte order, without locale-aware collation |
| `date` | Proleptic Gregorian days since 1970-01-01 |
| `timestamp` | UTC microseconds since 1970-01-01. An absent offset means UTC. See [calendar syntax](../tests/SQL.md#m8-typed-inputs-and-disk-joins). |
| `timestamptz` | UTC microseconds since 1970-01-01. SQL also accepts `TIMESTAMP WITH TIME ZONE` in casts. |
| `decimal(p,s)` | Exact signed coefficient with 1 ≤ p ≤ 18 and 0 ≤ s ≤ p. For example `--bind 'decimal(8,2):12.30'` supplies 1,230 hundredths. |

A `auk_datum` holds the coefficient, INTEGER, BIGINT, date, timestamp or Boolean (0 or 1) in `as.i`, a FLOAT or DOUBLE in `as.real` or a text span in `as.text` and `length`. Inspect `is_null` first. Use `auk_dtype_parse` and `auk_datum_parse` to convert arguments. A NULL input pointer creates a typed NULL. HUGEINT uses `as.text` and `length` for a canonical base-10 span from −2¹²⁷ through 2¹²⁷−1. Zero is `0`. Use no leading zeroes, plus sign or negative zero. This keeps the public slot at 16 bytes and avoids a compiler-specific type in the C header. A parsed TEXT or HUGEINT datum borrows the input string. The numeric evaluator uses checked 128-bit arithmetic. Summing HUGEINT fails if an intermediate total exceeds that range.

For FLOAT, `as.real` holds a binary32 value widened exactly to binary64. Casts and arithmetic round at binary32 precision unless a DOUBLE operand widens the expression. SUM and AVG return DOUBLE. The C adapter exposes actual four-byte FLOAT vectors.

TIMESTAMPTZ stores an instant. DuckDB-profile string casts accept a date alone, a timestamp with no offset, a trailing `Z`, or a numeric offset such as `+05:30`, `+0530` or `-04`. An absent offset means UTC. The display zone is fixed at UTC and casts to VARCHAR end in `+00`. Named zones and daylight-saving rules are unsupported. File input uses the existing stricter timestamp grammar. Recompile with a matching runtime to use the new scalar types in version 4 saved plans.

In native mode decimal literals with a point have the written scale and precision 18. Decimal addition, subtraction and division use the greater operand scale. Multiplication adds scales. The result precision is 18. Excess fractional digits, inexact decimal division, precision overflow and scales above 18 fail. A cast that reduces scale must be exact. Use explicit DOUBLE conversion for approximate calculations with decimals. BIGINT division yields DOUBLE. BIGINT and DECIMAL sums use signed 128-bit accumulation with a final range check. AVG returns DOUBLE.

### DuckDB expression types and macros

For `--dialect duckdb`, SQL decimal literals, casts, arithmetic and sums can use up to 38 digits. SUM widens to DECIMAL(38, scale). Precision 19 through 38 uses a canonical base-ten **coefficient** span in `auk_datum.as.text` and `length`, with a separate scale. The typed CLI input grammar and native decimal columns retain their 18-digit limit. The compatibility C library has its own [configuration](../compat/duckdb/README.md#connections-and-tables). The two language bindings enable wider decimal expressions by default.

The DuckDB profile supports SMALLINT casts, TIME in microseconds, untyped NULL results and AVG(DATE) in Unix nanoseconds. A SQL timestamp literal can use BC notation or a year longer than four digits within the finite microsecond range. Native input files keep the strict calendar contract. Use `typeof(expr)` to inspect the type. Aliases on either branch of a UNION can name a sort key. A correlated expression may refer to a complete computed grouping key.

Use a scalar macro to give a repeated expression a name.

```sh
./build/auk query --dialect duckdb --macro 'CREATE MACRO square(x) AS x*x' \
  --sql 'SELECT square(i+1) FROM range(3) t(i)'
```

The full C catalog API accepts the definition through `auk_catalog_macro`. Up to eight scalar macros can each take eight arguments and a body shorter than 2,048 bytes. Expansion uses the caller's typed expressions at compile time. Recursion and SELECT bodies are unsupported. Saved programs contain the expanded instructions. A runtime-only build needs no macro registry or parser. Copy a formatted diagnostic before starting another catalog operation on the same thread.

## Integer series

Use `range(stop)`, `range(start, stop)` or `range(start, stop, step)` in FROM. The first form starts at zero, and the default step is one. A range excludes its stop. The same forms of `generate_series` include the stop when the step reaches it. Each yields one BIGINT column named after the function. A table alias and column name can override the default.

```sh
./build/auk query --dialect duckdb --sql 'SELECT i, i // 2 AS half FROM generate_series(5,-1,-2) AS t(i)'
```

The bounds can be integer expressions or parameter slots and must fit BIGINT. A NULL bound produces no rows. Zero steps are errors. The generator streams rows to its consumer and can skip directly to an offset for a plain projection. Sorting, grouping and joins can still require workspace. Temporal series and references to preceding FROM columns are unsupported.

## Connected joins and predicates

The compiler can turn a comma-separated FROM list into a chain of binary equijoins. Each additional relation needs an equality to a previously joined relation. The compiler can reorder the joins, carry only referenced fields between stages and apply simple filters on intermediate stages. The original WHERE remains in the final stage. An equality under OR must be required by every branch to supply a join key. Disconnected lists and pure inequality joins are rejected. The limits of 16 stages, 32 fields per intermediate result and 256 expression nodes still apply.

```sql
SELECT stores.city, SUM(sales.units * products.price) AS revenue
FROM sales, stores, products
WHERE sales.store_id = stores.id
  AND sales.product_id = products.id
  AND stores.city IN ('Paris', 'Tokyo')
GROUP BY stores.city
ORDER BY revenue DESC
```

When several join keys have equal priority, the compiler favors the smaller known input on the build side. A single-use field projection can feed its consumer as each row arrives. This avoids storing a copy of every intermediate row. Shared stages, ordered or limited inputs, and spill execution retain their materialization rules. Use explicit ORDER BY expressions with tie breakers when the sequence matters.

The ON condition determines which input pairs match. NULL and false both reject the pair. A LEFT or RIGHT JOIN emits a NULL-extended row if no pair matched the preserved input. WHERE runs after this step. RIGHT JOIN preserves the column order of SELECT * as written. The nested loop retains its right input once and can replay it from a private spool with `--spill`.

An extra right-only predicate in a LEFT JOIN is applied before unmatched left rows are extended with NULLs. Moving that predicate to WHERE can change the result. Use explicit aliases for repeated relations and qualify ambiguous field names.

Both catalog profiles accept inclusive `BETWEEN`, `NOT BETWEEN`, `IN` and `NOT IN` expression lists, `LIKE` and `NOT LIKE`. Membership retains three-valued SQL logic. LIKE is case-sensitive, with `%` matching zero or more characters and `_` matching one UTF-8 code point. No ESCAPE clause is supported. `SUBSTRING(s FROM start FOR length)` and `substr(s, start, length)` use a positive one-based constant start and an optional nonnegative constant length. They count UTF-8 code points. Searched CASE selects the first true arm and evaluates only the selected result.

The DuckDB profile allows arithmetic and comparisons between DECIMAL and DOUBLE using floating-point semantics. For a decimal product whose declared precision would exceed the active coefficient limit, the compiler can remove redundant trailing fractional zeros from literal operands. This can reduce the reported result scale without losing value. An exact product that still exceeds Auk’s coefficient range fails. The [TPC-H runner](../bench/tpch.py) records decimal metadata differences.

## Supported SQL

- `FROM` is optional for expressions without input fields. Select `*` from a table or up to 32 expressions, optionally naming each with `AS`. The compiler resolves field names, alias qualifications, parameter slots and output types. A SELECT can use one explicit INNER, LEFT, RIGHT, FULL, SEMI, ANTI or CROSS JOIN. A leading equality on matching types or two signed integer widths can use a hash join. Other supported ON expressions use a nested loop, which may compare every input pair. For a keyed LEFT or RIGHT join, an additional AND term must filter the build input. Connected comma-separated relations can be joined through WHERE equalities. Chain nonrecursive CTEs for additional explicit joins. NULL keys never match. A left join preserves unmatched left rows with NULL right fields. FULL JOIN preserves unmatched rows on both sides. SEMI JOIN returns each left row once if any right row satisfies ON. ANTI JOIN returns it once if none do. Only left columns are visible after ON in these last two forms. Matches are decided before WHERE. For example, `SELECT a FROM l ANTI JOIN r ON l.a = r.b` retains a left NULL even if the right side contains NULLs.
- In a scalar subquery, an aggregate whose only field references belong to the enclosing SELECT is evaluated for that outer group. For example, `SELECT (SELECT SUM(x)) FROM (VALUES (3), (4)) t(x)` returns one row with 7 in the DuckDB profile. An aggregate with local fields stays in the subquery.
- Expressions support literals, arithmetic, remainder on integers, comparisons, three-valued Boolean logic, `IS [NOT] NULL`, `IS [NOT] DISTINCT FROM`, Boolean truth tests, two-argument `COALESCE`, multi-branch searched `CASE` and numeric casts. Conditional branches evaluate only the selected scalar arm. Aggregates are evaluated for each group.
- `WHERE` filters rows. `GROUP BY` accepts source fields, expressions, select aliases and one-based positions. `COUNT(*)`, `COUNT(expr)`, `SUM`, `MIN`, `MAX` and `AVG` support independent expressions. `HAVING` accepts a Boolean expression over grouped fields and aggregates. An ungrouped aggregate over no input emits one row with zero counts and NULL for other aggregates.
- `SELECT DISTINCT` treats NULLs as equal for duplicate removal. `UNION` removes duplicates and `UNION ALL` preserves multiplicity. Branches must have equal widths. Corresponding fields can have equal types, differing signed integer widths or an untyped NULL. The DuckDB profile can also promote mixed integers and text to text. `ORDER BY` on a union uses output names or one-based positions. On a SELECT, sort by output name, position or source expression, with independent directions and NULL placement. DISTINCT ordering requires projected fields. NULLs default to last. `LIMIT` and `OFFSET` accept nonnegative integer literals, integer parameters or scalar subqueries. Use explicit tie breakers for deterministic SQL.
- `EXPLAIN` returns one line per execution stage without scanning the rows for execution. Registration can still read headers, file metadata and native payloads for recovery. `--stats` prints rows, scanned input and intermediate rows, skipped native or memory blocks, peak charged bytes, runs, cumulative spill writes and disk lookup size.
- A program supports 16 stages, 32 parameters, 256 expression nodes, depth 32, 16 KiB of literal storage and up to 2,046 tokens. CTEs, derived tables, subqueries, union branches and QUALIFY consume stages. The native catalog accepts read queries. The optional C adapter adds limited in-memory table creation, insertion and removal. Recursive queries and arbitrary DDL remain unsupported. The PostgreSQL profile applies to the original range interface only.

### Additional expressions

- `ABS` accepts signed numeric values. `//` performs integer division truncated toward zero. Division by zero follows the selected profile setting. A result outside its signed type is an overflow.
- `CASE expression WHEN value THEN result ... END` compares each value using SQL equality. A NULL operand does not match a NULL arm. Searched CASE remains available.
- In the DuckDB profile, DATE plus or minus an INTEGER moves by whole days. Subtracting two DATEs returns a BIGINT day count. Native SQL retains its previous date arithmetic restrictions.
- The DuckDB profile accepts integer conditions, reuse of earlier scalar select-list aliases and `ORDER BY ALL` with a common direction and NULL placement. Parentheses can delimit a UNION branch containing a local WITH clause.

## Analytical queries

### Derived tables and subqueries

```sql
SELECT city, revenue
FROM (SELECT city, SUM(amount) AS revenue FROM orders GROUP BY city) totals
WHERE revenue >= (SELECT AVG(amount) FROM orders)
ORDER BY revenue DESC, city
LIMIT (SELECT 10) OFFSET 0
```

- A nested SELECT, nonrecursive WITH or VALUES list can supply a table in FROM or either side of an equality join. Use `AS t(x,y)` to rename columns in the local scope. CTEs also accept a column name list. All VALUES rows must have the same width. A VALUES list uses one stage and consumes expression nodes for its cells.
- A scalar subquery requires one column. Zero rows produce NULL. Multiple rows produce `AUK_SQL_ARGUMENT`. The same cardinality rule applies to scalar LIMIT and OFFSET. A NULL subquery bound leaves the limit unbounded or the offset at zero. A negative value is an error. Offset is applied after duplicate removal and sorting, before the requested row count.
- `EXISTS` checks for any row. `IN` and `NOT IN` accept single-column subqueries. A matching value wins over a NULL candidate. With no match, a nonempty set containing NULL produces NULL, as does a NULL left operand against a nonempty set. An empty set always produces false for IN and true for NOT IN.
- A scalar, EXISTS or IN subquery can reference columns of its immediate enclosing SELECT. Inner names take precedence, so use table aliases to make correlation explicit. For example, `SELECT o.id FROM orders o WHERE EXISTS (SELECT 1 FROM sales s WHERE s.order_id=o.id)`. FROM subqueries are independent. LATERAL, references across multiple enclosing levels and correlated set operations are unsupported.
- Independent subqueries can execute on first use or before a parallel resident scan. An integer IN subquery can build a bitmap or hash index over its result, retaining whether it contained NULL. A leading equality on a non-null integer key can use an index on a correlated subquery’s input, including a materialized join. DISTINCT, OFFSET, LIMIT, nullable keys and memory pressure can require ordinary scans. Correlated stages still evaluate the remaining conditions for each qualifying outer row or group. No answers or temporary indexes survive a new execution.

### Filtered and ordered-input aggregates

```sql
SELECT COUNT(*) FILTER (WHERE i % 2 = 0) AS evens,
       SUM(i) FILTER (i > 2) AS large_sum,
       FIRST(i) AS first_value, LAST(i) AS last_value
FROM range(6) t(i)
```

This returns `3,12,0,5`. Each aggregate processes its own qualifying rows. NULL conditions are skipped. FIRST and LAST include NULL input values and return NULL on empty input. Use a sorted derived table for a deterministic input order. An ORDER BY on the final result only sorts output rows. DISTINCT and window forms of FIRST and LAST are unsupported.

`STDDEV_SAMP` (also `STDDEV`) and `STDDEV_POP` use an incremental DOUBLE calculation and ignore NULL input values. Sample deviation needs two values and population deviation needs one. AVG of dates or timestamps returns a microsecond timestamp. DuckDB can report nanosecond precision for AVG of dates.

### Grouping and distinct values

```sql
SELECT order_id % 3 AS bucket, COUNT(DISTINCT store) AS stores,
       SUM(DISTINCT units) AS units_sold
FROM sales
GROUP BY bucket
HAVING stores >= 2
ORDER BY bucket
```

GROUP BY resolves an input field before a same-named select alias. An alias must be a complete grouping term. An ordinal refers to a projected expression. Auk checks bound expression trees, so grouping by `x % 3` allows selecting `(x % 3) + 1`, while selecting the ungrouped `x` fails. HAVING can reference a projected aggregate alias. NULL keys form one group.

Each of COUNT, SUM, AVG, MIN and MAX accepts DISTINCT on one expression. NULLs are ignored. COUNT returns zero for an empty set, while SUM, AVG, MIN and MAX return NULL. The ordinary row executor uses a separate sorted set per DISTINCT argument for COUNT, SUM and AVG, resetting it between groups. MIN and MAX are unaffected by repeated values. `COUNT(DISTINCT *)` and multiple DISTINCT arguments within one aggregate are rejected.

### Windows and QUALIFY

```sql
SELECT order_id, store, units,
       ROW_NUMBER() OVER (PARTITION BY store ORDER BY placed DESC, order_id) AS rn,
       SUM(units) OVER (PARTITION BY store ORDER BY placed, order_id
                        ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) AS recent_units
FROM sales
QUALIFY rn <= 2
ORDER BY store, rn
```

| Function | Behavior |
| --- | --- |
| `ROW_NUMBER()` | One-based sequence within each partition |
| `RANK()` and `DENSE_RANK()` | Ties share a rank. RANK leaves gaps. DENSE_RANK keeps ranks consecutive. |
| `LAG(expr [, n])` and `LEAD(expr [, n])` | Read a neighboring row within the same partition. Default distance is one. A missing neighbor returns NULL. |
| `COUNT`, `SUM`, `AVG`, `MIN`, `MAX` | Aggregate the current frame using the ordinary type and overflow rules |

Each function is a projected expression followed by `OVER (...)`. PARTITION BY and ORDER BY support multiple expressions. Sort direction and NULL placement apply to each order key. Rows with equal keys retain input order. Use a unique tie breaker when order matters. The final SELECT order is controlled separately.

An unordered aggregate window uses its entire partition. With ORDER BY, the default RANGE frame extends from the start of the partition through the current row and its ties. `ROWS UNBOUNDED PRECEDING` counts only through the current row. Use `BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING` for the whole partition. A bounded ROWS frame can start at `n PRECEDING` or `CURRENT ROW` and end at `CURRENT ROW` or `m FOLLOWING`. Distances must be nonnegative 32-bit integer literals. Bounded frames replay their included rows and can cost more for large distances.

HAVING runs before window evaluation. QUALIFY filters the projected columns, including window aliases, before SELECT DISTINCT, final ordering, OFFSET and LIMIT. Use a derived table to do further calculations on window results. Named windows, nested windows, DISTINCT inside a window, arbitrary RANGE offsets and a third default-value argument for LAG or LEAD are unsupported.

A program can have up to 32 window functions. The combined projected columns, hidden order keys, window keys and internal ordinal of a stage must fit in 128 slots. The ordinary window executor uses the in-memory or external sorter. The [resident adapter](../compat/duckdb/README.md#distinct-aggregates-and-windows) can instead order column indices and maintain sliding frame state. Consecutive windows with the same ordering can reuse the sorted sequence. Different orders can require additional spill passes. [The ranking example](../examples/ranked_sales.sql) combines a derived join, DISTINCT count, grouped revenue, DENSE_RANK and QUALIFY.

## Persist and run without a SQL compiler

```sh
dir=$(mktemp -d)
./build/auk pack --table sales=examples/sales.csv \
  --schema 'sales=bigint,bigint,date,decimal(12,2),bigint' --output "$dir/sales.aukpack"
./build/auk pack --table stores=examples/stores.csv \
  --schema stores=bigint,text --output "$dir/stores.aukpack"
./build/auk compile --table sales="$dir/sales.aukpack" --table stores="$dir/stores.aukpack" \
  --sql "$(cat examples/revenue.sql)" --param date --output "$dir/report.plan"
./build/auk-runtime run --table sales="$dir/sales.aukpack" --table stores="$dir/stores.aukpack" \
  --plan "$dir/report.plan" --bind date:2026-01-01 --header --spill --memory-limit 512
```

The runtime accepts a saved program and table bindings. It contains no SQL parser. The full CLI supports the same `run` command. Use `--param TYPE` once per placeholder during compilation. Both `pack` and `compile` refuse to overwrite a destination. Their writers sync a completed temporary file and atomically link it into place. These artifacts are rebuildable. Retain source data and SQL. Use [native commits](STORAGE.md) for durable batch append and recovery.

`AUK_PK01` stores a checksummed schema and row count, followed by length-bounded records with per-record CRCs, sequential ordinals, fixed slots, NULL flags and inline text. Positional `AUK_PLAN` files use version 4. Named plans use version 5 and include the declared parameter names. Both formats store typed instructions, schema requirements, execution flags, stage dependencies, grouping expressions, window specifications and join conditions. The loader accepts versions 1 through 3 with their original settings. Use a matching runtime for versions 4 and 5. Preview.20 adds join kinds and a parent aggregate instruction that older runtimes reject. Recompile older SQL containing FULL, SEMI or ANTI joins or aggregates over enclosing fields. An older compiler could interpret a join keyword as an alias or assign an aggregate to the wrong SELECT. Recompile plans for Parquet INT32 fields previously exposed as BIGINT. A saved plan contains no file paths, machine pointers or SQL source. It encodes runs of zero bytes and literal bytes, and checks the decoded length, layout, version and CRC. Loading validates references, expression arity, types, depth, grouping and schema compatibility. Additional rows can reuse a plan. Renaming, reordering or retyping a referenced table's fields requires recompilation. Treat both formats as experimental little-endian 64-bit layouts. Checksums detect accidental damage and do not authenticate data.

## Memory and concurrency

For a bounded query use `--memory-limit BYTES --spill`. The default is 64 MiB per execution. Rows retained for sort, grouping, CTEs and output, aggregate text extrema and in-memory join indexes share a budget. A single retained row must fit. Spilling writes sorted runs or ordered projections to immediately unlinked files under `TMPDIR` or `/tmp`. For sufficiently large runs with fixed-width sort keys, the sorter uses stable byte passes on a second budgeted pointer vector. Small runs and keys with variable-length spans use the comparison sorter. External merging combines up to eight runs at once with one 8 KiB read buffer per input and a heap of run heads. Each output or intermediate cursor has its own 8 KiB read buffer when reading a spill file. Checked records keep their checksum when copied unchanged. Active scratch writers use private 8 KiB buffers and positioned writes. Groups are processed in key order. Disk-backed joins store right rows and an index of offsets, verify hash collisions and retain duplicate matches. Ensure local scratch space for the input, indexes and merge output.

For eligible in-memory reductions the executor uses a hash table to store one representative and fixed-size aggregate state per group. When the output already orders by all grouping keys it can skip the intermediate sort. Otherwise it preserves group-key order for ties. Grouped COUNT(DISTINCT integer) can use independent exact sets per aggregate. A single-use computed projection can feed these groups without materializing a derived table. The sorted reduction remains available for spill, unsupported DISTINCT combinations, variable-width extrema and the unpruned control. The [resident adapter](../compat/duckdb/README.md#parallel-aggregates) can also partition eligible scans.

For ordered, non-DISTINCT output with a positive LIMIT and LIMIT plus OFFSET at most 4,096, the in-memory executor can retain just the best candidates in a bounded heap. It still evaluates later rows for errors. For larger in-memory sorts the executor can merge runs of row pointers when workspace permits. The ordinary heap sort remains available at a smaller budget.

The operator limit excludes the catalog, plans, call stack, transient record and group-key buffers, input decoders, native manifests, fixed I/O windows and exported Arrow buffers. Native database open checks all live payloads once for recovery. A catalog scan reads them again, validating each segment before use. The manifest and largest segment must fit in memory. The original `auk_db_snapshot` API still materializes all blocks. Inspect `auk_catalog_info` for recovery and ignored tail bytes.

A `auk_budget` shares a reservation pool across executions. Set `auk_run_options.shared` and `max_bytes`. Admission reserves the requested amount atomically and returns `AUK_RESOURCE_LIMIT` if unavailable. Failure or `auk_output_destroy` releases it. Keep the pool alive until the last output closes. Catalog registration is single-threaded. Programs and completed catalogs can serve multiple readers with independent parameters and outputs.

### Embedded execution

```c
#include "auk_catalog.h"

auk_status active_orders(const char *path, auk_output **out) {
    auk_catalog *catalog = NULL;
    auk_program *program = NULL;
    const auk_dtype type = {AUK_DATE, 0, 0};
    const auk_datum since = {.as.i = 0};
    auk_status rc = auk_catalog_create(&catalog);
    *out = NULL;
    if (rc == AUK_OK)
        rc = auk_catalog_file(catalog, "sales", path, NULL, NULL);
    if (rc == AUK_OK)
        rc = auk_compile(catalog, "SELECT COUNT(*) FROM sales WHERE placed >= ?",
                          &type, 1, &program, NULL);
    if (rc == AUK_OK)
        rc = auk_run(catalog, program, &since, 1, NULL, out, NULL);
    auk_program_destroy(program);
    auk_catalog_destroy(catalog);
    return rc;
}
```

Pass a packed sales table to this example. `auk_output_schema` describes projections. Read with `auk_output_next` until the row pointer is NULL. Copy needed text and rows before advancing. A completed output owns its data independently of the program and catalog. Always call `auk_output_destroy`. Use `auk_program_save` and `auk_program_load` to move preparation to build time.

### Arrow and Parquet

[auk_arrow.h](../include/auk_arrow.h) exposes the Arrow C Data and Stream interfaces. The zero-copy input path borrows flat record batches, including slices. It checks layout and reads validity bits and input buffers without copying columns. It requires trusted buffers of sufficient length. The C ABI carries pointers without buffer sizes. Auk copies retained values into owned query results. `auk_output_arrow` exports remaining rows into one independently owned batch and schema. Release both. `auk_output_stream` takes output ownership on success and returns bounded batches. Release each batch and the stream independently.

Supported Arrow fields are int32, int64, float32, float64, Boolean, UTF-8 with 32-bit offsets, date32, microsecond timestamp with UTC or absent zone and decimal128 through precision 18. TIMESTAMPTZ exports as microseconds with UTC. Existing Arrow timestamp imports map to TIMESTAMP. HUGEINT maps to Arrow decimal128(38,0) in both directions. A signed 128-bit value with 39 digits fails Arrow export explicitly. No dictionary arrays or nullable parent structs. Typed Parquet preserves flat signed INT32 and INT64 widths and accepts DOUBLE, BOOLEAN, annotated UTF-8, DATE, microsecond TIMESTAMP and supported decimals in integer or up to eight fixed bytes. Timezone-free timestamps are interpreted as UTC. Parquet reads all fields, allows uncompressed or Snappy pages and reuses the existing PLAIN, dictionary and validity decoders. Row groups are limited to 16,777,216 rows and 33,554,432 total cells. Large groups and text pools can dominate RSS.

Use `make catalog-contract`, `make headers` and `make interchange` for the [CLI](../tests/catalog_test.py), C++ headers and [independent reference cases](../tests/interchange.py). The latter uses optional development dependencies. See the [C tests](../tests/catalog_test.c) for Arrow lifetimes, concurrent readers and budget exhaustion.

## Checked examples and watches

The [sales watch](../examples/watch.sql) lists stores with more than a specified number of orders since a cutoff date. The example below checks its [expected CSV](../examples/watch.csv) before publishing the plan.

```sh
dir=$(mktemp -d)
./build/auk compile --table sales=examples/sales.csv \
  --schema 'sales=bigint,bigint,date,decimal(12,2),bigint' \
  --sql "$(cat examples/watch.sql)" \
  --param since:date --param threshold:bigint --output "$dir/watch.plan" \
  --example since=2026-01-01 --example threshold=1 --header --expect examples/watch.csv

./build/auk-runtime run --table sales=examples/sales.csv \
  --schema 'sales=bigint,bigint,date,decimal(12,2),bigint' \
  --plan "$dir/watch.plan" --bind threshold=1 --bind since=2026-01-01 \
  --header --exit-code-if-rows
```

This example returns two rows and exits with **3**. Set the threshold to 2 to get an empty result with exit **0**. The header alone never triggers an alert. An execution, input, plan, binding or comparison error exits with **1**. Check all three codes explicitly in a scheduler, especially when a shell normally aborts on a nonzero exit. Without the flag, successful runs return 0 as usual. The host owns scheduling. A run observes its supplied input files and does not pin a snapshot for a later investigation.

Use one `--param NAME:TYPE` per positional question mark in SQL order. Names are case-insensitive ASCII identifiers up to 63 bytes and must be unique. Bind names in any order with `--bind NAME=VALUE`. Do not mix named and positional parameters in a plan. The original positional `--param TYPE` and `--bind TYPE:VALUE` still work. Use `--example VALUE` for each positional example.

When compiling with `--expect FILE`, supply one example for every parameter. Auk compares the complete emitted CSV in order, byte for byte, including quoting, final newline and any requested header. A failed check leaves the destination untouched. Successful checks emit a summary to stderr. Recheck the plan later with the same `run` command, replacing `--exit-code-if-rows` with `--expect examples/watch.csv`. Checked runs suppress the CSV on stdout. Keep the SQL, example arguments and expected file with the application. The saved program stores parameter names and types without embedding the SQL, example values or expected rows.

A schema mismatch at load time reports `PLAN_INCOMPATIBLE` with the missing table or the first affected column when available. Recompile using the new schema after reviewing the change.
