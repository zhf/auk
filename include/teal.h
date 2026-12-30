#ifndef TEAL_H
#define TEAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TEAL_VERSION "0.1.0-preview.25"
#define TEAL_DEFAULT_BLOCK_ROWS 16384u
#define TEAL_DEFAULT_QUERY_BYTES (64u * 1024u * 1024u)
#define TEAL_MAX_COLUMNS 4

typedef enum {
    TEAL_OK = 0,
    TEAL_INVALID,
    TEAL_NO_MEMORY,
    TEAL_OVERFLOW,
    TEAL_SYNTAX,
    TEAL_BINDING,
    TEAL_ARGUMENT_COUNT,
    TEAL_INPUT,
    TEAL_RESOURCE_LIMIT,
    TEAL_IO,
    TEAL_BUSY,
    TEAL_EXISTS,
    TEAL_CORRUPT,
    TEAL_INCOMPATIBLE,
    TEAL_READ_ONLY,
    TEAL_COMMIT_UNKNOWN,
    TEAL_DIVIDE_BY_ZERO,
    TEAL_NUMERIC_RANGE,
    TEAL_SPILL_IO,
    TEAL_CONVERSION,
    TEAL_CATALOG_ERROR,
    TEAL_SQL_ARGUMENT
} teal_status;

/* Explicit SQL subsets. Profiles are resolved at prepare time. */
typedef enum {
    TEAL_NATIVE = 0,
    TEAL_DUCKDB_2,
    TEAL_POSTGRES_18
} teal_dialect;

/* Optional details for preparation and loading. The status is returned by
 * the call. Messages have static storage. SQL offsets count bytes from zero
 * (including end of input). CSV rows and fields start at one, header first.
 * A zero row or field means the location is unavailable or inapplicable. */
typedef struct {
    const char *message;
    size_t offset;
    size_t row;
    size_t field;
} teal_error;

typedef enum {
    TEAL_SUM_AMOUNT = 1,       /* CAST(SUM(amount) AS BIGINT) */
    TEAL_COUNT_ALL,            /* COUNT(*) */
    TEAL_COUNT_AMOUNT,         /* COUNT(amount) */
    TEAL_MIN_AMOUNT,
    TEAL_MAX_AMOUNT,
    TEAL_AVG_AMOUNT,         /* SQL only, returns DOUBLE */
    TEAL_SUM_DOUBLE          /* SQL only, requires a DOUBLE amount */
} teal_aggregate;

/* A missing validity bitmap means all rows are valid. Otherwise bit i%8 in
 * validity[i/8] is 1 for a non-null row. All buffers are borrowed and must
 * remain alive and unchanged until the table and its plans are finished. */
typedef struct {
    const int64_t *values;
    const uint8_t *validity;
} teal_column;

typedef struct teal_table teal_table;
typedef struct teal_statement teal_statement;
typedef struct teal_input teal_input;
typedef struct teal_db teal_db;
typedef struct teal_snapshot teal_snapshot;
typedef struct teal_cursor teal_cursor;
typedef struct teal_disk_lookup teal_disk_lookup;
typedef struct {
    const teal_table *table;
    teal_aggregate aggregate;
} teal_range_plan;

typedef struct {
    int64_t value;
    bool is_null;
    size_t blocks_total;
    size_t blocks_skipped;
    size_t rows_scanned;
    size_t rows_matched;
} teal_result;

typedef enum { TEAL_BIGINT, TEAL_DOUBLE, TEAL_BOOLEAN, TEAL_TEXT, TEAL_DATE, TEAL_TIMESTAMP } teal_type;
typedef struct {
    union {
        int64_t bigint;
        double real;
        bool boolean;
        const char *text;   /* NUL-terminated UTF-8, borrowed from the result */
        int64_t days;       /* Gregorian days since 1970-01-01 */
        int64_t micros;     /* UTC microseconds since 1970-01-01 */
    } as;
    teal_type type;
    bool is_null;
} teal_value;

const char *teal_type_name(teal_type type);
/* DATE and TIMESTAMP only. Formatting requires room for the trailing NUL
 * (11 bytes for dates and 28 for timestamps). Timestamps are always UTC. */
teal_status teal_parse_temporal(teal_type type, const char *text, size_t length, int64_t *out);
teal_status teal_format_temporal(teal_type type, int64_t value, char *out, size_t capacity);

/* Columns are in projection order. Bit i in nulls marks column i NULL.
 * BIGINT columns retain their original representation. Use teal_row_value
 * with the corresponding column type for all other result types. */
typedef struct {
    int64_t values[TEAL_MAX_COLUMNS];
    uint8_t nulls;
} teal_row;

teal_status teal_row_value(const teal_row *row, size_t column, teal_type type, teal_value *out);

typedef struct {
    teal_row *rows;
    size_t row_count;
    size_t column_count;
    size_t blocks_total;
    size_t blocks_skipped;
    size_t rows_scanned;
    size_t rows_matched;
    teal_type types[TEAL_MAX_COLUMNS];
    void *text_owner; /* Private. Release with teal_rows_destroy. */
} teal_rows;

const char *teal_status_string(teal_status status);

/* Index the caller's two columns. On failure *out is NULL. Nonempty columns
 * require 'rows' values even when a validity bitmap marks every row null. */
teal_status teal_table_create(teal_column event_id, teal_column amount,
                              size_t rows, size_t block_rows, teal_table **out);
/* Borrow event IDs and copy amounts, including text. Each non-NULL value
 * must match amount_type. UTF-8 text is limited to 1 MiB per value. */
teal_status teal_table_create_typed(teal_column event_id, const teal_value *amounts,
                                    teal_type amount_type, size_t rows, size_t block_rows,
                                    teal_table **out);
void teal_table_destroy(teal_table *table);

/* A plan is an immutable view for the lifetime of its table. Each execution
 * has its own bounds [lo, hi) and output. Read out only on TEAL_OK. */
teal_status teal_prepare_range(const teal_table *table, teal_aggregate aggregate,
                               teal_range_plan *out);
teal_status teal_execute_range(const teal_range_plan *plan, int64_t lo, int64_t hi,
                               bool prune, teal_result *out);

/* Read the entire events CSV and index it. The input owns both columns and
 * the table returned by teal_input_table. Release all statements before
 * destroying the input. On load failure *out is NULL. */
teal_status teal_load_csv(const char *path, size_t block_rows,
                          teal_input **out, teal_error *error);
teal_status teal_load_csv_typed(const char *path, teal_type amount_type, size_t block_rows,
                                teal_input **out, teal_error *error);
/* Read flat event_id and amount INT64 columns. Same ownership as CSV. */
teal_status teal_load_parquet(const char *path, size_t block_rows,
                              teal_input **out, teal_error *error);
typedef struct {
    size_t rows_total;
    size_t rows_selected;
    size_t row_groups;
    size_t amount_chunks_skipped;
} teal_parquet_stats;

/* Materialize only rows with lo <= event_id < hi. Decodes all keys, but
 * skips amount payloads in groups without matches. For full validation
 * use teal_load_parquet. The optional stats are valid only on TEAL_OK. */
teal_status teal_load_parquet_range(const char *path, size_t block_rows, int64_t lo, int64_t hi,
                                    teal_input **out, teal_parquet_stats *stats, teal_error *error);
const teal_table *teal_input_table(const teal_input *input);
void teal_input_destroy(teal_input *input);

/* One native file holds one two-column table. Creation never overwrites a
 * path. A NULL initial table creates an empty generation. Creation and open
 * hold an exclusive lock through close, including read-only opens. */
typedef struct {
    uint64_t generation;
    uint64_t tail_bytes;
    size_t rows;
    size_t block_rows;
    size_t segments;
    bool recovered;
    teal_type amount_type;
} teal_storage_info;

teal_status teal_db_create(const char *path, const teal_table *initial, size_t block_rows,
                           teal_db **out, teal_error *error);
/* Explicit typed schema, including empty databases. The legacy create
 * function continues to require BIGINT. */
teal_status teal_db_create_typed(const char *path, const teal_table *initial, teal_type amount_type,
                                 size_t block_rows, teal_db **out, teal_error *error);
teal_type teal_table_amount_type(const teal_table *table);
teal_status teal_db_open(const char *path, bool writable, teal_db **out, teal_error *error);
/* Appends are serialized. The batch is borrowed for this call only. After
 * TEAL_COMMIT_UNKNOWN, close and reopen to check which generation survived. */
teal_status teal_db_append(teal_db *db, const teal_table *batch, teal_error *error);
/* Write a new validated file with the current rows, leaving the source intact. */
teal_status teal_db_compact(teal_db *db, const char *destination, teal_error *error);
/* Snapshot handles own immutable data and may outlive the database. Release
 * all statements borrowing the snapshot table before releasing the handle.
 * Inspect info.recovered and tail_bytes for recovery or ignored trailing data. */
teal_status teal_db_snapshot(teal_db *db, teal_snapshot **out);
const teal_table *teal_snapshot_table(const teal_snapshot *snapshot);
teal_storage_info teal_snapshot_info(const teal_snapshot *snapshot);
void teal_snapshot_release(teal_snapshot *snapshot);
/* Finish calls taking db before closing it. Pinned readers may continue. */
void teal_db_close(teal_db *db);

/* Prepare one query from exactly length bytes (exclude any terminator).
 * The statement borrows the table, never the SQL. On failure *out is NULL.
 * Bind each '?' in order. Bounds come in pairs, LIMIT is independent.
 * Statements are immutable and may be shared by simultaneous readers with
 * separate output buffers. Finish all executions before release. */
teal_status teal_prepare(const teal_table *table, const char *sql, size_t length,
                         teal_statement **out, teal_error *error);
/* Optional lookup table has the same two columns as events. Statements
 * borrow both tables. Use teal_execute_rows for all joined queries. */
teal_status teal_prepare_ex(const teal_table *events, const teal_table *lookup,
                            teal_dialect dialect, const char *sql, size_t length,
                            teal_statement **out, teal_error *error);
/* Single-table, single BIGINT aggregate only. Read the result only on TEAL_OK. */
teal_status teal_execute(const teal_statement *statement, const int64_t *values,
                         size_t count, bool prune, teal_result *out);
/* Any statement. max_bytes bounds dynamic operator and result storage for
 * this call. Use TEAL_DEFAULT_QUERY_BYTES for the CLI limit. Supply a fresh
 * or destroyed output. On error it is empty. Successful rows are owned by
 * the caller and remain valid after statement and table destruction. */
teal_status teal_execute_rows(const teal_statement *statement, const int64_t *values,
                              size_t count, bool prune, size_t max_bytes, teal_rows *out);
void teal_rows_destroy(teal_rows *result);

typedef enum { TEAL_CSV, TEAL_PARQUET } teal_file_format;

/* Build a reusable private on-disk index from a batch stream. The table
 * view is valid only as a lookup. Release statements before destruction. */
teal_status teal_disk_lookup_open(const char *path, teal_file_format format, teal_type amount_type,
                                  teal_disk_lookup **out, teal_error *error);
const teal_table *teal_disk_lookup_table(const teal_disk_lookup *lookup);
uint64_t teal_disk_lookup_bytes(const teal_disk_lookup *lookup);
void teal_disk_lookup_destroy(teal_disk_lookup *lookup);

typedef struct {
    const teal_table *lookup;  /* Borrowed table or disk lookup for the duration of the call. */
    size_t max_bytes;          /* Operator and output budget, excluding file buffers. */
    teal_dialect dialect;
    teal_file_format format;
    bool prune;
    bool parquet_pushdown;     /* Opt in to skipping unused amount payloads. */
    teal_type amount_type;      /* CSV only. Zero selects BIGINT. */
} teal_file_options;

/* One-shot query. The primary file is read in batches. Rows are returned
 * only after the complete scan and successful final conversions. */
teal_status teal_query_file(const char *path, const teal_file_options *options,
                            const char *sql, size_t length, const int64_t *values,
                            size_t count, teal_rows *out, teal_error *error);
void teal_release(teal_statement *statement);

/* Opt-in disk spill for joins, grouping, top-K and output rows. Cursors own
 * their results independently of the statement and table. Read until *count
 * is zero. A cursor has one reader. Closing NULL is safe. */
typedef struct {
    size_t row_count;
    size_t column_count;
    size_t blocks_total;
    size_t blocks_skipped;
    size_t rows_scanned;
    size_t rows_matched;
    size_t spill_runs;
    uint64_t spill_bytes; /* Cumulative run and merge writes. */
    uint64_t join_bytes;  /* Logical disk lookup size, including text. */
    teal_type types[TEAL_MAX_COLUMNS];
} teal_cursor_info;

teal_status teal_execute_cursor(const teal_statement *statement, const int64_t *values,
                                size_t count, bool prune, size_t max_bytes, teal_cursor **out);
teal_status teal_query_file_cursor(const char *path, const teal_file_options *options,
                                   const char *sql, size_t length, const int64_t *values,
                                   size_t count, teal_cursor **out, teal_error *error);
teal_cursor_info teal_cursor_metadata(const teal_cursor *cursor);
/* Copy any needed text before the next read or close. Reads can return
 * fewer rows than capacity while more rows are available. */
teal_status teal_cursor_read(teal_cursor *cursor, teal_row *rows, size_t capacity, size_t *count);
void teal_cursor_close(teal_cursor *cursor);

#ifdef __cplusplus
}
#endif
#endif
