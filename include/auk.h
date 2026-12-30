#ifndef AUK_H
#define AUK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUK_HOMEPAGE "https://aukdb.com"
#define AUK_VERSION "0.1.0-preview.25"
#define AUK_DEFAULT_BLOCK_ROWS 16384u
#define AUK_DEFAULT_QUERY_BYTES (64u * 1024u * 1024u)
#define AUK_MAX_COLUMNS 4

typedef enum {
    AUK_OK = 0,
    AUK_INVALID,
    AUK_NO_MEMORY,
    AUK_OVERFLOW,
    AUK_SYNTAX,
    AUK_BINDING,
    AUK_ARGUMENT_COUNT,
    AUK_INPUT,
    AUK_RESOURCE_LIMIT,
    AUK_IO,
    AUK_BUSY,
    AUK_EXISTS,
    AUK_CORRUPT,
    AUK_INCOMPATIBLE,
    AUK_READ_ONLY,
    AUK_COMMIT_UNKNOWN,
    AUK_DIVIDE_BY_ZERO,
    AUK_NUMERIC_RANGE,
    AUK_SPILL_IO,
    AUK_CONVERSION,
    AUK_CATALOG_ERROR,
    AUK_SQL_ARGUMENT
} auk_status;

/* Explicit SQL subsets. Profiles are resolved at prepare time. */
typedef enum {
    AUK_NATIVE = 0,
    AUK_DUCKDB_2,
    AUK_POSTGRES_18
} auk_dialect;

/* Optional details for preparation and loading. The status is returned by
 * the call. Messages have static storage. SQL offsets count bytes from zero
 * (including end of input). CSV rows and fields start at one, header first.
 * A zero row or field means the location is unavailable or inapplicable. */
typedef struct {
    const char *message;
    size_t offset;
    size_t row;
    size_t field;
} auk_error;

typedef enum {
    AUK_SUM_AMOUNT = 1,       /* CAST(SUM(amount) AS BIGINT) */
    AUK_COUNT_ALL,            /* COUNT(*) */
    AUK_COUNT_AMOUNT,         /* COUNT(amount) */
    AUK_MIN_AMOUNT,
    AUK_MAX_AMOUNT,
    AUK_AVG_AMOUNT,         /* SQL only, returns DOUBLE */
    AUK_SUM_DOUBLE          /* SQL only, requires a DOUBLE amount */
} auk_aggregate;

/* A missing validity bitmap means all rows are valid. Otherwise bit i%8 in
 * validity[i/8] is 1 for a non-null row. All buffers are borrowed and must
 * remain alive and unchanged until the table and its plans are finished. */
typedef struct {
    const int64_t *values;
    const uint8_t *validity;
} auk_column;

typedef struct auk_table auk_table;
typedef struct auk_statement auk_statement;
typedef struct auk_input auk_input;
typedef struct auk_db auk_db;
typedef struct auk_snapshot auk_snapshot;
typedef struct auk_cursor auk_cursor;
typedef struct auk_disk_lookup auk_disk_lookup;
typedef struct {
    const auk_table *table;
    auk_aggregate aggregate;
} auk_range_plan;

typedef struct {
    int64_t value;
    bool is_null;
    size_t blocks_total;
    size_t blocks_skipped;
    size_t rows_scanned;
    size_t rows_matched;
} auk_result;

typedef enum { AUK_BIGINT, AUK_DOUBLE, AUK_BOOLEAN, AUK_TEXT, AUK_DATE, AUK_TIMESTAMP } auk_type;
typedef struct {
    union {
        int64_t bigint;
        double real;
        bool boolean;
        const char *text;   /* NUL-terminated UTF-8, borrowed from the result */
        int64_t days;       /* Gregorian days since 1970-01-01 */
        int64_t micros;     /* UTC microseconds since 1970-01-01 */
    } as;
    auk_type type;
    bool is_null;
} auk_value;

const char *auk_type_name(auk_type type);
/* DATE and TIMESTAMP only. Formatting requires room for the trailing NUL
 * (11 bytes for dates and 28 for timestamps). Timestamps are always UTC. */
auk_status auk_parse_temporal(auk_type type, const char *text, size_t length, int64_t *out);
auk_status auk_format_temporal(auk_type type, int64_t value, char *out, size_t capacity);

/* Columns are in projection order. Bit i in nulls marks column i NULL.
 * BIGINT columns retain their original representation. Use auk_row_value
 * with the corresponding column type for all other result types. */
typedef struct {
    int64_t values[AUK_MAX_COLUMNS];
    uint8_t nulls;
} auk_row;

auk_status auk_row_value(const auk_row *row, size_t column, auk_type type, auk_value *out);

typedef struct {
    auk_row *rows;
    size_t row_count;
    size_t column_count;
    size_t blocks_total;
    size_t blocks_skipped;
    size_t rows_scanned;
    size_t rows_matched;
    auk_type types[AUK_MAX_COLUMNS];
    void *text_owner; /* Private. Release with auk_rows_destroy. */
} auk_rows;

const char *auk_status_string(auk_status status);

/* Index the caller's two columns. On failure *out is NULL. Nonempty columns
 * require 'rows' values even when a validity bitmap marks every row null. */
auk_status auk_table_create(auk_column event_id, auk_column amount,
                              size_t rows, size_t block_rows, auk_table **out);
/* Borrow event IDs and copy amounts, including text. Each non-NULL value
 * must match amount_type. UTF-8 text is limited to 1 MiB per value. */
auk_status auk_table_create_typed(auk_column event_id, const auk_value *amounts,
                                    auk_type amount_type, size_t rows, size_t block_rows,
                                    auk_table **out);
void auk_table_destroy(auk_table *table);

/* A plan is an immutable view for the lifetime of its table. Each execution
 * has its own bounds [lo, hi) and output. Read out only on AUK_OK. */
auk_status auk_prepare_range(const auk_table *table, auk_aggregate aggregate,
                               auk_range_plan *out);
auk_status auk_execute_range(const auk_range_plan *plan, int64_t lo, int64_t hi,
                               bool prune, auk_result *out);

/* Read the entire events CSV and index it. The input owns both columns and
 * the table returned by auk_input_table. Release all statements before
 * destroying the input. On load failure *out is NULL. */
auk_status auk_load_csv(const char *path, size_t block_rows,
                          auk_input **out, auk_error *error);
auk_status auk_load_csv_typed(const char *path, auk_type amount_type, size_t block_rows,
                                auk_input **out, auk_error *error);
/* Read flat event_id and amount INT64 columns. Same ownership as CSV. */
auk_status auk_load_parquet(const char *path, size_t block_rows,
                              auk_input **out, auk_error *error);
typedef struct {
    size_t rows_total;
    size_t rows_selected;
    size_t row_groups;
    size_t amount_chunks_skipped;
} auk_parquet_stats;

/* Materialize only rows with lo <= event_id < hi. Decodes all keys, but
 * skips amount payloads in groups without matches. For full validation
 * use auk_load_parquet. The optional stats are valid only on AUK_OK. */
auk_status auk_load_parquet_range(const char *path, size_t block_rows, int64_t lo, int64_t hi,
                                    auk_input **out, auk_parquet_stats *stats, auk_error *error);
const auk_table *auk_input_table(const auk_input *input);
void auk_input_destroy(auk_input *input);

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
    auk_type amount_type;
} auk_storage_info;

auk_status auk_db_create(const char *path, const auk_table *initial, size_t block_rows,
                           auk_db **out, auk_error *error);
/* Explicit typed schema, including empty databases. The legacy create
 * function continues to require BIGINT. */
auk_status auk_db_create_typed(const char *path, const auk_table *initial, auk_type amount_type,
                                 size_t block_rows, auk_db **out, auk_error *error);
auk_type auk_table_amount_type(const auk_table *table);
auk_status auk_db_open(const char *path, bool writable, auk_db **out, auk_error *error);
/* Appends are serialized. The batch is borrowed for this call only. After
 * AUK_COMMIT_UNKNOWN, close and reopen to check which generation survived. */
auk_status auk_db_append(auk_db *db, const auk_table *batch, auk_error *error);
/* Write a new validated file with the current rows, leaving the source intact. */
auk_status auk_db_compact(auk_db *db, const char *destination, auk_error *error);
/* Snapshot handles own immutable data and may outlive the database. Release
 * all statements borrowing the snapshot table before releasing the handle.
 * Inspect info.recovered and tail_bytes for recovery or ignored trailing data. */
auk_status auk_db_snapshot(auk_db *db, auk_snapshot **out);
const auk_table *auk_snapshot_table(const auk_snapshot *snapshot);
auk_storage_info auk_snapshot_info(const auk_snapshot *snapshot);
void auk_snapshot_release(auk_snapshot *snapshot);
/* Finish calls taking db before closing it. Pinned readers may continue. */
void auk_db_close(auk_db *db);

/* Prepare one query from exactly length bytes (exclude any terminator).
 * The statement borrows the table, never the SQL. On failure *out is NULL.
 * Bind each '?' in order. Bounds come in pairs, LIMIT is independent.
 * Statements are immutable and may be shared by simultaneous readers with
 * separate output buffers. Finish all executions before release. */
auk_status auk_prepare(const auk_table *table, const char *sql, size_t length,
                         auk_statement **out, auk_error *error);
/* Optional lookup table has the same two columns as events. Statements
 * borrow both tables. Use auk_execute_rows for all joined queries. */
auk_status auk_prepare_ex(const auk_table *events, const auk_table *lookup,
                            auk_dialect dialect, const char *sql, size_t length,
                            auk_statement **out, auk_error *error);
/* Single-table, single BIGINT aggregate only. Read the result only on AUK_OK. */
auk_status auk_execute(const auk_statement *statement, const int64_t *values,
                         size_t count, bool prune, auk_result *out);
/* Any statement. max_bytes bounds dynamic operator and result storage for
 * this call. Use AUK_DEFAULT_QUERY_BYTES for the CLI limit. Supply a fresh
 * or destroyed output. On error it is empty. Successful rows are owned by
 * the caller and remain valid after statement and table destruction. */
auk_status auk_execute_rows(const auk_statement *statement, const int64_t *values,
                              size_t count, bool prune, size_t max_bytes, auk_rows *out);
void auk_rows_destroy(auk_rows *result);

typedef enum { AUK_CSV, AUK_PARQUET } auk_file_format;

/* Build a reusable private on-disk index from a batch stream. The table
 * view is valid only as a lookup. Release statements before destruction. */
auk_status auk_disk_lookup_open(const char *path, auk_file_format format, auk_type amount_type,
                                  auk_disk_lookup **out, auk_error *error);
const auk_table *auk_disk_lookup_table(const auk_disk_lookup *lookup);
uint64_t auk_disk_lookup_bytes(const auk_disk_lookup *lookup);
void auk_disk_lookup_destroy(auk_disk_lookup *lookup);

typedef struct {
    const auk_table *lookup;  /* Borrowed table or disk lookup for the duration of the call. */
    size_t max_bytes;          /* Operator and output budget, excluding file buffers. */
    auk_dialect dialect;
    auk_file_format format;
    bool prune;
    bool parquet_pushdown;     /* Opt in to skipping unused amount payloads. */
    auk_type amount_type;      /* CSV only. Zero selects BIGINT. */
} auk_file_options;

/* One-shot query. The primary file is read in batches. Rows are returned
 * only after the complete scan and successful final conversions. */
auk_status auk_query_file(const char *path, const auk_file_options *options,
                            const char *sql, size_t length, const int64_t *values,
                            size_t count, auk_rows *out, auk_error *error);
void auk_release(auk_statement *statement);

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
    auk_type types[AUK_MAX_COLUMNS];
} auk_cursor_info;

auk_status auk_execute_cursor(const auk_statement *statement, const int64_t *values,
                                size_t count, bool prune, size_t max_bytes, auk_cursor **out);
auk_status auk_query_file_cursor(const char *path, const auk_file_options *options,
                                   const char *sql, size_t length, const int64_t *values,
                                   size_t count, auk_cursor **out, auk_error *error);
auk_cursor_info auk_cursor_metadata(const auk_cursor *cursor);
/* Copy any needed text before the next read or close. Reads can return
 * fewer rows than capacity while more rows are available. */
auk_status auk_cursor_read(auk_cursor *cursor, auk_row *rows, size_t capacity, size_t *count);
void auk_cursor_close(auk_cursor *cursor);

#ifdef __cplusplus
}
#endif
#endif
