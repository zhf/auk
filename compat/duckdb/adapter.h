#ifndef AUK_DUCKDB_ADAPTER_H
#define AUK_DUCKDB_ADAPTER_H
#define _POSIX_C_SOURCE 200809L
#include "auk_duckdb.h"
#include "catalog.h"
#include <pthread.h>
#include <stdatomic.h>
#include <math.h>
#include <inttypes.h>

enum { DC_MESSAGE = 384, DC_CHUNK = 2048 };
typedef struct {
    size_t max_bytes;
    auk_compile_options sql;
    unsigned workers;
    bool read_only, explicit_write;
} dc_options;
/* One-based text codes are local to a table. Zero never denotes a value,
 * including the empty string. A table's write lock protects growth. */
typedef struct {
    char *data;
    uint32_t length, hash;
} dc_word;
/* The first 256 entries stay directly addressable. Later pages begin as
 * mutable word arrays and can be sealed once full. */
enum { DC_WORDS = 256 };
typedef struct {
    void *data;
    uint32_t packed_bytes, stride;
} dc_page;
typedef struct {
    dc_word *words;
    dc_page *pages;
    uint32_t *slots;
    size_t count, capacity;
} dc_dictionary;

void dc_parallel(unsigned, void *(*)(void *), void *, size_t);
uint32_t dc_find_word(const dc_dictionary *, cell);
uint32_t dc_translate_word(const dc_dictionary *, const dc_dictionary *, uint32_t);
auk_status dc_intern(dc_dictionary *, const dc_dictionary *, workspace *, cell, uint32_t *);
void dc_end_words(dc_dictionary *, const dc_dictionary *, workspace *, bool);
static inline cell dc_text(const dc_dictionary *d, uint32_t code) {
    size_t i = code - 1;
    const dc_word *word;
    if (i < DC_WORDS) {
        word = d->words + i;
    } else {
        const dc_page *p = d->pages + i / DC_WORDS - 1;
        i %= DC_WORDS;
        if (p->packed_bytes) {
            const char *data = p->data;
            if (p->stride) return (cell){.as.text = data + p->stride * i, .length = p->stride};
            const uint32_t *ends = p->data;
            uint32_t start = i ? ends[i - 1] : DC_WORDS * sizeof(uint32_t);
            return (cell){.as.text = data + start, .length = ends[i] - start};
        }
        word = (const dc_word *)p->data + i;
    }
    return (cell){.as.text = word->data, .length = word->length};
}

/* A bulk span column uses end offsets into its own byte buffer. There
 * are no borrowed pointers into that buffer until the block is published. */
typedef struct {
    size_t capacity;
    unsigned char bytes[];
} dc_pool;

/* A block owns its descriptors, initial vectors and validity bits.
 * An expanded vector has a separate allocation, charged to the block. */
typedef struct {
    auk_block index;
    void *data;
    uint8_t *valid;
    dc_pool *pool;
    bool narrow, tiny, expanded;
    uint8_t kind;
    uint8_t recent[4];
} dc_column;

typedef struct dc_block {
    struct dc_block *next;
    bool bulk;
    size_t count, capacity, bytes;
    dc_column columns[];
} dc_block;

/* Immutable dense integer indexes for bulk-loaded tables. A locator packs
 * a block number and an offset; zero denotes an absent key. Non-unique
 * keys chain through ordinal positions in the original input order. */
typedef struct {
    const dc_block *block;
    size_t start;
} index_block;
typedef struct dc_index {
    size_t bytes, blocks, slots;
    uint64_t base;
    uint32_t *heads, *next;
    uint32_t distinct;
    index_block dir[];
} dc_index;

static inline bool integral(dtype t) { return t.id == AUK_INTEGER || t.id == AUK_BIGINT; }

static inline bool dc_compare_i64(unsigned op, int64_t x, int64_t y) {
    return op == OP_EQ   ? x == y
           : op == OP_NE ? x != y
           : op == OP_LT ? x < y
           : op == OP_LE ? x <= y
           : op == OP_GT ? x > y
                         : x >= y;
}

static inline bool dc_interval(unsigned op, int64_t value, uint64_t *start, uint64_t *limit) {
    /* Use a single unsigned distance test for every comparison.
     * NE accepts the circular interval starting just after the bound. */
    uint64_t low = (uint64_t)INT64_MIN, high = INT64_MAX;
    switch (op) {
    case OP_LT:
        if (value == INT64_MIN) return false;
        high = (uint64_t)value - 1;
        break;
    case OP_LE: high = (uint64_t)value; break;
    case OP_GT:
        if (value == INT64_MAX) return false;
        low = (uint64_t)value + 1;
        break;
    case OP_GE: low = (uint64_t)value; break;
    case OP_EQ: low = high = (uint64_t)value; break;
    case OP_NE:
        low = (uint64_t)value + 1;
        high = (uint64_t)value - 1;
        break;
    default: return false;
    }
    *start = low;
    *limit = high - low;
    return true;
}

static inline bool present(const dc_column *col, size_t i) { return (col->valid[i / 8] >> (i % 8)) & 1u; }

typedef struct column_store {
    workspace *work;
    size_t n;
    uint64_t identity, revision;
    size_t shares;
    struct dc_block *first, *last;
    dc_dictionary dict;
    struct dc_index *access[AUK_FIELDS];
    auk_catalog *catalog;
    int width;
    dtype types[AUK_FIELDS];
    uint32_t plain, wide;
    bool coded, indexed;
} column_store;

static inline bool dc_coded(const column_store *t, unsigned j) {
    return t->coded && t->types[j].id == AUK_TEXT && !(t->plain & (UINT32_C(1) << j));
}
/* Physical width is local to a block. Code zero is reserved for NULL.
 * The caller checks validity before using a code to retrieve text. */
static inline uint32_t dc_code(const dc_column *col, size_t i) {
    return col->tiny ? ((const uint8_t *)col->data)[i] : ((const uint32_t *)col->data)[i];
}

/* Read signed slots at their declared SQL scale, regardless of width. */
static inline int64_t dc_number(const dc_column *col, size_t i) {
    return col->narrow ? ((const int32_t *)col->data)[i] : ((const int64_t *)col->data)[i];
}

/* A proof for every subscript in this block, including negative base keys. */
static inline bool dc_in_domain(const dc_column *col, uint64_t base, size_t last) {
    const auk_block *r = &col->index;
    return r->has_key && !r->has_null && (uint64_t)r->min - base <= last && (uint64_t)r->max - base <= last;
}

static inline size_t dc_lower(const dc_column *col, size_t lo, size_t hi, int64_t value) {
    if (!col->narrow) return auk_lower_bound(col->data, lo, hi, value);
    const int32_t *keys = col->data;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (keys[mid] < value) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static inline size_t dc_next(const dc_column *col, size_t i, size_t end, uint64_t low, uint64_t width) {
    const uint8_t *valid = col->index.has_null ? col->valid : NULL;
    if (!col->narrow) return next_match((auk_column){col->data, valid}, i, end, low, width);
    const int32_t *keys = col->data;
    if (valid) {
        while (i < end && (!present(col, i) || (uint64_t)keys[i] - low >= width)) ++i;
    } else {
        while (i < end && (uint64_t)keys[i] - low >= width) ++i;
    }
    return i;
}
static inline cell dc_read(const column_store *t, const dc_column *col, unsigned j, size_t i) {
    if (!present(col, i)) return (cell){.is_null = 1};
    if (dc_coded(t, j)) return dc_text(&t->dict, dc_code(col, i));
    if (col->pool) {
        const uint32_t *ends = col->data;
        uint32_t start = i ? ends[i - 1] : 0;
        return (cell){.as.text = (const char *)col->pool->bytes + start, .length = ends[i] - start};
    }
    if (r_span(t->types[j])) return ((const cell *)col->data)[i];
    return (cell){.as.i = dc_number(col, i)};
}
/* Zero is an unconditional match. Other nodes form a bounded tree of
 * comparisons over a single input's columns. */
typedef struct {
    const ins *op;
    cell bound;
    uint64_t mask;
    int a, b;
    uint32_t word;
    uint16_t conjunct;
    uint32_t literal;
    bool invert, coded, simple;
} dc_test;
typedef struct {
    const auk_program *p;
    dc_test tests[R_NODES + 1];
    unsigned count;
    int root;
    bool exact, safe, local;
} dc_guard;
bool dc_constant(const auk_program *, const cell *, const ins *, cell *);
void dc_prepare_guard(dc_guard *, const input_filter *, int, const column_store *);
size_t dc_filter_rows(const dc_guard *, int, const column_store *, const dc_column *, uint16_t *, size_t);
bool dc_like_block(const dc_guard *, const column_store *, const dc_block *, uint8_t *);
bool dc_accept(const dc_guard *, int, const column_store *, const dc_column *, size_t);
size_t dc_sorted_blocks(const column_store *, int);
auk_status dc_assign(cell, dtype, dtype, cell *, char *);
typedef struct {
    const void *data;
    const uint64_t *valid;
} dc_chunk_input;
bool dc_chunk_columns(duckdb_data_chunk, const column_store *, dc_chunk_input *);
auk_status dc_stage_vectors(column_store *, const dc_dictionary *, const dc_chunk_input *, size_t);
auk_status dc_read_chunk(duckdb_data_chunk, idx_t, idx_t, dtype, cell *, char *);
auk_status dc_append(column_store *, const dc_dictionary *, const cell *);
void dc_seal_block(column_store *);
auk_status dc_promote(column_store *, dc_block *, int, size_t);
auk_status dc_bulk_row(column_store *, const cell *, const dc_dictionary *);
auk_status dc_import(column_store *, const source *, const auk_program *, auk_error *);
bool dc_recode_blocks(column_store *, column_store *, const dc_dictionary *);
bool dc_link_staged(column_store *, column_store *);
void dc_truncate(column_store *, size_t);
void dc_index_columns(column_store *);
void dc_free_columns(column_store *);
unsigned dc_aggregate_mask(const scan_filter *, int *);
auk_status dc_run_sums(const batch_query *, unsigned, bool *);
typedef struct dc_chain dc_chain;
unsigned dc_cost_order(const uint16_t *, unsigned, const unsigned *, unsigned, uint8_t *);
size_t dc_estimated_rows(const dc_chain *);
dc_chain *dc_build_chain(const batch_query *, bool, uint64_t *);
void dc_drop_chain(dc_chain *);
bool dc_chain_dependent(const batch_query *);
bool dc_chain_restore(const dc_chain *, int64_t, cell *);
size_t dc_select_chain(const dc_chain *, const dc_block *, size_t *, uint16_t *, uint32_t *);
auk_status dc_batch(const batch_query *, bool *);
auk_status dc_scan(const column_store *, visitor, void *, const scan_filter *);

typedef struct dc_connection dc_connection;
typedef struct dc_snapshot dc_snapshot;
typedef enum { DC_IDLE, DC_ACTIVE, DC_ABORTED } dc_state;
typedef enum {
    DC_NONE,
    DC_BEGIN,
    DC_COMMIT,
    DC_ROLLBACK,
    DC_IMMEDIATE,
    DC_NULLS,
    DC_MACRO,
    DC_CHECKPOINT,
    DC_ATTACH
} dc_command;
typedef struct {
    struct _duckdb_database handle;
    atomic_size_t refs;
    pthread_rwlock_t lock;
    auk_catalog *catalog;
    workspace memory;
    dc_options options;
    uint64_t generation, revision;
    dc_snapshot *snapshots;
    struct dc_disk *disk;
    bool immediate;
} dc_database;
struct dc_connection {
    struct _duckdb_connection handle;
    dc_database *db;
    atomic_size_t refs;
    dc_snapshot *snapshot;
    uint64_t epoch;
    dc_state state;
    bool disconnected;
};

auk_status dc_disk_open(dc_database *, const char *, auk_error *);
void dc_disk_close(dc_database *);
auk_status dc_disk_write(dc_database *, const auk_catalog *);
column_store *dc_new_store(dc_database *, const auk_schema *);
auk_status dc_register_store(auk_catalog *, const char *, const auk_schema *, column_store *);
auk_status dc_copy_rows(column_store *dest, const column_store *src);
void dc_move_blocks(column_store *dest, column_store *src);
void dc_discard_rows(column_store *);
auk_status dc_auto_begin(dc_connection *, bool *);
duckdb_error_type dc_auto_end(dc_connection *, bool, bool);
void dc_session_retain(dc_connection *);
void dc_session_release(dc_connection *);
auk_catalog *dc_view(dc_connection *);
auk_status dc_pin(dc_connection *);
void dc_rollback(dc_connection *);
bool dc_conflict(dc_connection *, const char *, bool);
auk_status dc_writable(source *);
column_store *dc_empty_like(const column_store *);

typedef struct {
    cell value;
    char *owned;
    dtype type, hint;
    char name[AUK_NAME];
    bool bound, typed, conflicting;
} dc_param;
typedef struct {
    struct _duckdb_prepared_statement handle;
    dc_database *db;
    dc_connection *session;
    dc_command command;
    auk_program *program;
    char *sql;
    const char *body;
    char *projection, *return_sql;
    auk_program *returning;
    unsigned return_slots;
    uint8_t expression[AUK_FIELDS];
    uint64_t generation;
    duckdb_statement_type kind;
    duckdb_error_type error;
    char message[DC_MESSAGE];
    char target[AUK_NAME];
    auk_schema schema;
    dc_param param[R_PARAMS];
    /* Spelling of a direct cast alias in the owned, normalized SQL. */
    const char *cast_name[R_PARAMS];
    uint8_t count, slots, map[R_PARAMS], columns[AUK_FIELDS];
    uint32_t width;
    bool conditional, direct, unknown_columns;
} dc_statement;

enum { DC_LANES = 256 };

/* Limit each pass to the remaining output space. This keeps the per-key
 * loop independent of the number of matches so far. */
static inline size_t dc_pass_end(size_t pos, size_t end, size_t used) {
    size_t limit = pos + DC_LANES - used;
    return limit < end ? limit : end;
}

static inline size_t dc_range_rows(const int32_t *data, size_t *pos, size_t end, uint64_t low, uint64_t width,
                                   uint16_t *rows) {
    size_t i = *pos, n = 0;
    while (i < end && n < DC_LANES) {
        size_t limit = dc_pass_end(i, end, n);
        for (; i < limit; ++i) {
            rows[n] = (uint16_t)i;
            n += (uint64_t)data[i] - low < width;
        }
    }
    *pos = i;
    return n;
}

/* Stored vectors use the raw 64-bit representation of a scalar. Decimal
 * values are signed coefficients, doubles retain their IEEE bits. */
typedef struct {
    const int64_t *data;
    int64_t *upper; /* High limbs for an integer window SUM. */
    const dc_dictionary *dict;
    int64_t values[DC_LANES];
    uint8_t nulls[DC_LANES];
    bool nullable;
} dc_vector;

void dc_chain_gather(const dc_chain *, const uint32_t *, unsigned, dc_vector *, size_t);

static inline double dc_real(int64_t bits) {
    double x;
    memcpy(&x, &bits, sizeof(x));
    return x;
}
static inline int64_t dc_bits(double x) {
    int64_t bits;
    memcpy(&bits, &x, sizeof(bits));
    return bits;
}

typedef struct column_sink {
    const dc_statement *stmt;
    duckdb_result result;
    struct dc_order *order;
    size_t budget;
} column_sink;

bool dc_arithmetic(const auk_program *, const ins *, const dc_vector *, const dc_vector *, dc_vector *, size_t);
bool dc_start_columns(column_sink *, size_t);
bool dc_write_columns(column_sink *, const dc_vector *const *, size_t, size_t);

static inline dc_statement *dc_stmt(duckdb_prepared_statement h) { return h ? h->internal_ptr : NULL; }
static inline dc_connection *dc_conn(duckdb_connection h) { return h ? h->internal_ptr : NULL; }
static inline __int128 dc_unpack(duckdb_hugeint value) {
    return (__int128)value.upper * ((__int128)1 << 64) + value.lower;
}
static inline duckdb_hugeint dc_pack(__int128 value) {
    return (duckdb_hugeint){.lower = (uint64_t)value, .upper = (int64_t)(value >> 64)};
}
static inline const auk_schema *dc_output_schema(const auk_program *p) {
    return &p->steps[p->stages - 1].schema;
}

char *dc_copy(const char *s, size_t length);
void dc_retain(dc_database *);
void dc_release(dc_database *);
duckdb_error_type dc_error_type(auk_status);
duckdb_state dc_fail(duckdb_result *, duckdb_error_type, const char *);
duckdb_state dc_status(duckdb_result *, auk_status, const auk_error *);
duckdb_type dc_type(dtype);
const char *dc_column_label(duckdb_result *, idx_t, char *);
duckdb_logical_type dc_logical(dtype);
auk_status dc_bind_sql(dc_statement *, const char *, auk_error *);
auk_status dc_compile(dc_statement *, bool, auk_error *);
auk_status dc_result(duckdb_result *, const dc_statement *, auk_output *, idx_t);
duckdb_state dc_execute(dc_statement *, duckdb_result *);
auk_status dc_modify_rows(dc_statement *, duckdb_result *, auk_error *);
auk_status dc_return_start(duckdb_result *, const dc_statement *);
auk_status dc_return_row(duckdb_result *, const cell *);
duckdb_state dc_control(dc_statement *, duckdb_result *);
#endif
