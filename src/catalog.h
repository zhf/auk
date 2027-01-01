#ifndef AUK_CATALOG_INTERNAL_H
#define AUK_CATALOG_INTERNAL_H
#include "auk_catalog.h"
#include "internal.h"
#include "file.h"
#include "input.h"
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

#define KIND(k) ((auk_dtype){(k), 0, 0})
enum {
    R_WORKERS = 16,
    R_TABLES = 16,
    R_STAGES = 16,
    R_PARAMS = 32,
    R_NODES = 256,
    R_BYTES = 16384,
    R_SOURCE = 32,
    R_WIDTH = 4 * AUK_FIELDS,
    R_WINDOWS = 32,
    R_KEYS = AUK_FIELDS,
    R_DEPTH = 32
};
typedef auk_datum cell;
typedef auk_dtype dtype;
typedef struct {
    char name[AUK_NAME];
    auk_schema schema;
} relation;
typedef enum { R_CSV, R_PACK, R_MEMORY, R_ARROW, R_PARQUET, R_STREAM, R_DB, R_STORED, R_META, R_KEPT, R_DUCKFILE } source_kind;
typedef struct df_table df_table;
typedef struct {
    uint64_t length;
    size_t buffered;
    int fd;
    uint8_t *bytes;
} spool;
typedef auk_status (*visitor)(void *, const cell *);
typedef struct scan_filter scan_filter;
struct read_window;
struct column_store;
typedef struct batch_query batch_query;
typedef struct {
    relation spec;
    source_kind kind;
    char *path;
    const auk_table *table;
    /* Optional in-memory provider. The writer owns the columns and keeps
     * them immutable for the whole execution. */
    struct column_store *store;
    auk_status (*scan_columns)(const struct column_store *, visitor, void *, const scan_filter *);
    auk_status (*batch)(const batch_query *, bool *);
    void (*parallel)(unsigned, void *(*)(void *), void *, size_t);
    /* Distinct non-NULL keys in an existing index, zero if unavailable. */
    size_t (*indexed_keys)(const struct column_store *, int);
    const struct ArrowArray *array;
    spool *file;
    uint64_t rows;
    auk_db *reader;
    df_table *duck;
    auk_storage_info info;
} source;
enum { R_MACROS = 8, R_MACRO_ARGS = 8 };
typedef struct {
    char name[AUK_NAME], args[R_MACRO_ARGS][AUK_NAME], body[2048];
    int count;
} r_macro;
struct auk_catalog {
    int n, macro_count;
    r_macro macros[R_MACROS];
    unsigned workers;
#ifdef AUK_AGENT
    source entries[R_TABLES + 2]; /* Space for the virtual metadata tables. */
#else
    source entries[R_TABLES];
#endif
};
void r_remove_source(auk_catalog *catalog, size_t slot);
source *r_find(const auk_catalog *, const char *);
auk_status r_register(auk_catalog *, const char *, source *);
unsigned r_csv_split(const source *, unsigned, uint64_t *, visitor, void *, size_t);
auk_status r_csv_range(const source *, uint64_t, uint64_t, visitor, void *);
#ifdef AUK_AGENT
void ag_samples(const void *, const cell *);
auk_status ag_kept_scan(const source *, visitor, void *);
struct ag_reader;
auk_status ag_reader_next(struct ag_reader *, const cell **);
void ag_reader_free(struct ag_reader *);
auk_status ag_reader_output(struct ag_reader *, const auk_schema *, auk_output **);
auk_status ag_metadata(const source *, visitor, void *);
#endif
void df_release(df_table *);
void r_parallel(unsigned, void *(*)(void *), void *, size_t);
auk_status df_visit(const source *, visitor, void *, auk_error *, const scan_filter *);
auk_status r_scan(const source *, visitor, void *, auk_error *, const scan_filter *);
auk_status r_parquet(const char *, auk_schema *, visitor, void *);
auk_status r_scan_arrow(const source *, visitor, void *);
auk_status r_valid(dtype, cell);
bool r_type(dtype);
const char *r_type_name(dtype, char *decimal);
const char *r_detail(const char *, ...);
auk_status r_attach_sql(const char *sql, char *path, size_t capacity, char *alias, const char **query);
auk_status r_check_program(const auk_catalog *, const auk_program *, const char **);
bool r_same(dtype, dtype);
bool r_schema(const auk_schema *, bool);
bool r_equal_schema(const auk_schema *, const auk_schema *);
int64_t r_power(int);
int r_compare(cell, cell, dtype);

spool *r_temp(void);
void r_drop(spool *);
auk_status r_seal(spool *);
auk_status r_publish(const char *, auk_status (*)(FILE *, void *), void *);

/* Pointer-free instructions use one-based indices. A stage can reference
 * catalog tables or previous materialized stages, never its own output. */
typedef enum {
    OP_FIELD = 1,
    OP_LIT,
    OP_PARAM,
    OP_NEG,
    OP_PLUS,
    OP_MINUS,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_EQ,
    OP_NE,
    OP_LT,
    OP_LE,
    OP_GT,
    OP_GE,
    OP_AND,
    OP_OR,
    OP_NOT,
    OP_NULL,
    OP_NONNULL,
    OP_COALESCE,
    OP_CASE,
    OP_CAST,
    OP_COUNT,
    OP_SUM,
    OP_MIN,
    OP_MAX,
    OP_AVG,
    OP_DISTINCT,
    OP_NOT_DISTINCT,
    OP_YEAR,
    OP_OUTER,
    OP_SCALAR,
    OP_EXISTS,
    OP_IN,
    OP_WINDOW,
    OP_ROW_NUMBER,
    OP_RANK,
    OP_DENSE_RANK,
    OP_LAG,
    OP_LEAD,
    OP_LIKE,
    OP_SUBSTRING,
    OP_SERIES,
    OP_ABS,
    OP_IDIV,
    OP_FIRST,
    OP_LAST,
    OP_STDDEV_SAMP,
    OP_STDDEV_POP,
    OP_PARENT_AGG,
    OP_ROUND
} opcode;

static inline bool r_compare_int(unsigned op, __int128 x, __int128 y) {
    /* Bit 0 is less, bit 1 equal, bit 2 greater. Different comparisons
     * often alternate on every row of a range or a join. */
    static const uint8_t accept[] = {[OP_EQ] = 2, [OP_NE] = 5, [OP_LT] = 1,
                                     [OP_LE] = 3, [OP_GT] = 4, [OP_GE] = 6};
    return op <= OP_GE && ((accept[op] >> (1 + (x > y) - (x < y))) & 1);
}
typedef struct {
    int64_t val;
    uint32_t length;
    uint16_t op, a, b, c;
    dtype type;
    uint8_t missing;
} ins;
typedef struct {
    uint8_t index, desc, first;
} sort_key;
/* The first two values preserve the original inner/left flag in saved plans. */
enum { R_INNER, R_LEFT, R_FULL, R_SEMI, R_ANTI };
typedef struct {
    uint16_t left, right, lo, hi, filter, having, limit;
    uint8_t outer, distinct, concat, ngroup, norder, lkey, rkey;
    uint8_t groups[R_KEYS];
    sort_key order[R_KEYS];
    uint16_t values[AUK_FIELDS];
    uint16_t extra[R_KEYS];
    uint8_t hidden;
    auk_schema schema;
} stage;
/* Extensions live after the v2 image. All node and stage references are
 * indices. Each window key is an expression, in partition then order order. */
typedef enum { FRAME_PARTITION, FRAME_PEERS, FRAME_RUNNING, FRAME_BOUNDED } frame_mode;
typedef struct {
    uint32_t preceding, following, distance;
    uint16_t roots[R_KEYS];
    uint8_t flags[R_KEYS]; /* descending bit 0, nulls first bit 1 */
    uint8_t partition, keys, frame;
} window_spec;

typedef struct {
    uint16_t group[R_KEYS];
    uint16_t offset, value_rows;
    uint16_t parent; /* one-based enclosing SELECT for a correlated subquery */
} stage_options;
typedef struct {
    uint16_t predicate;
    uint8_t nested;
} join_clause;
struct auk_program {
    uint32_t tables, stages, params, nodes, bytes, explain;
    relation refs[R_TABLES];
    dtype args[R_PARAMS];
    stage steps[R_STAGES];
    ins code[R_NODES + 1];
    char literals[R_BYTES];
    /* Appended after the complete v1 image. Zero preserves native semantics. */
    uint64_t features;
    stage_options options[R_STAGES];
    window_spec windows[R_WINDOWS];
    uint32_t window_count;
    /* VALUES roots start at the first node number of the owning stage. */
    uint16_t tuples[R_NODES + 1];
    /* Begin at the padded end of the v3 image. */
    _Alignas(8) join_clause joins[R_STAGES];
    /* Version 5 adds only the declared names of positional parameters. */
    _Alignas(8) char param_names[R_PARAMS][AUK_NAME];
};
enum { R_DUCK = 1, R_NULL_DIV = 2, R_WIDE_DECIMAL = 4, R_SCALAR_FIRST = 8, R_DUCK_TYPES = 16, R_SCRATCH = 96 };
static inline bool r_agg_op(int op) {
    return (op >= OP_COUNT && op <= OP_AVG) || (op >= OP_FIRST && op <= OP_STDDEV_POP);
}
static inline bool r_real(dtype t) { return t.id == AUK_DOUBLE || t.id == AUK_FLOAT; }
static inline bool r_timestamp(dtype t) { return t.id == AUK_TIMESTAMP || t.id == AUK_TIMESTAMP_TZ; }
/* Counted vector and row data can contain a zero byte. Keep validation
 * at native C string and external input boundaries separate. */
static inline auk_status r_valid_span(dtype t, cell x) {
    if (r_timestamp(t) && !x.is_null && r_type(t))
        return x.as.i > INT64_MIN + 1 && x.as.i < INT64_MAX ? AUK_OK : AUK_INPUT;
    if (t.id == AUK_TEXT && !x.is_null && r_type(t))
        return auk_valid_utf8(x.as.text, x.length) ? AUK_OK : AUK_INPUT;
    return r_valid(t, x);
}
auk_status r_float(double value, cell *out);
static inline bool r_wide_decimal(dtype t) { return t.id == AUK_DECIMAL && t.precision > 18; }
static inline __int128 r_pow128(unsigned digits) {
    if (digits <= 18) return r_power((int)digits);
    __int128 e18 = INT64_C(1000000000000000000);
    return digits <= 36 ? e18 * r_power((int)digits - 18) : e18 * e18 * r_power((int)digits - 36);
}
static inline bool r_span(dtype t) { return t.id == AUK_TEXT || t.id == AUK_HUGEINT || r_wide_decimal(t); }
/* Literals borrow program storage. Parameters borrow the current binding.
 * The caller must copy either one before retaining it in a result. */
static inline cell r_value(const auk_program *p, const cell *args, const ins *n) {
    if (n->op == OP_PARAM) return args[n->val];
    cell v = {.as.i = n->val, .is_null = n->missing};
    if (r_span(n->type)) {
        v.as.text = p->literals + n->val;
        v.length = n->length;
    }
    return v;
}
static inline bool r_integer(dtype t) {
    return t.id == AUK_BIGINT || t.id == AUK_INTEGER || t.id == AUK_HUGEINT || t.id == AUK_SMALLINT;
}
/* Only side-effect-free integer bounds. Leave negation of parameters and
 * potentially overflowing expressions to the ordinary evaluator. */
static inline bool r_integer_bound(const ins *code, unsigned id, const cell *args, cell *out) {
    const ins *n = code + id;
    if (n->type.id != AUK_BIGINT && n->type.id != AUK_INTEGER) return false;
    if (n->op == OP_PARAM) *out = args[n->val];
    else if (n->op == OP_LIT) *out = (cell){.as.i = n->val, .is_null = n->missing};
    else if (n->op == OP_NEG && code[n->a].op == OP_LIT && code[n->a].val >= 0)
        *out = (cell){.as.i = -code[n->a].val, .is_null = code[n->a].missing};
    else return false;
    return true;
}
bool r_parse_wide(const char *, size_t, __int128 *);
__int128 r_wide(cell, dtype);
void r_wide_cell(__int128, cell *, char *);
auk_status r_narrow(__int128, dtype, cell *, char *);
auk_status r_cast(cell, dtype, dtype, cell *, char *, bool);
const auk_schema *r_fields(const auk_program *, int);
bool r_same_expr(const auk_program *, unsigned, unsigned);
auk_status r_values_type(const auk_program *, const stage *, unsigned, dtype *, bool *);
auk_status r_union_schema(const auk_program *, const stage *, auk_schema *);
auk_status r_infer(const auk_program *, const stage *, ins *);
auk_status r_verify(const auk_catalog *, const auk_program *);
auk_status r_load_plan(const auk_catalog *, const char *, auk_program **, const char **);
bool r_param_name(const char *);
auk_status r_convert(cell, dtype, dtype, cell *, char *);
auk_status r_eval_op(const auk_program *, const ins *, cell, cell, cell *, char *);
bool r_aggregate(const auk_program *, const stage *);
bool r_simple_exists(const auk_catalog *, const auk_program *, const stage *);

typedef struct {
    uint32_t size, crc;
    uint64_t serial;
    cell v[];
} record_row;
static inline cell r_cell_at(const record_row *r, int i, dtype t) {
    cell v = r->v[i];
    if (!v.is_null && r_span(t)) v.as.text = (const char *)r + v.as.i;
    return v;
}
/* Text offsets are relative to record_row. Pointers exist only on decode. */
typedef struct {
    size_t used, peak, max;
    bool spill;
    auk_run_stats stats;
} workspace;

/* Callers check sizes before arithmetic. Transient allocations can set a
 * high-water mark without changing the live charge. */
static inline size_t r_available(const workspace *w) { return w->max - w->used; }
static inline void r_peak(workspace *w, size_t extra) {
    if (w->peak < w->used + extra) w->peak = w->used + extra;
}
static inline void r_charge(workspace *w, size_t bytes) {
    w->used += bytes;
    r_peak(w, 0);
}
static inline void *r_reserve(workspace *w, size_t bytes) {
    if (bytes > r_available(w)) return NULL;
    void *p = calloc(1, bytes);
    if (p) r_charge(w, bytes);
    return p;
}
static inline void r_release(workspace *w, void *ptr, size_t bytes) {
    if (ptr) {
        w->used -= bytes;
        free(ptr);
    }
}

/* A single-row expression context for the writable catalog adapter. */
typedef struct r_projection r_projection;
auk_status r_projection_open(const auk_catalog *, const auk_program *, const cell *, workspace *, auk_error *,
                             r_projection **);
auk_status r_project_row(r_projection *, const cell *, const cell *, bool *, cell *);
void r_projection_close(r_projection *);

typedef struct row_store {
    workspace *work;
    dtype types[R_WIDTH];
    sort_key key[R_WIDTH];
    int width, keys;
    bool distinct, radix;
    uint64_t count, limit, runs, skip, top, sequence;
    const struct row_store *ties;
    record_row **list;
    size_t n, capacity;
    spool *file;
} row_store;
typedef struct {
    const row_store *store;
    uint64_t position, offset, emitted, skipped;
    record_row *owned;
    struct read_window *window;
    cell row[R_WIDTH];
} row_iter;
typedef struct {
    __int128 sum;
    double real;
    int64_t count;
    cell best;
    char *text;
    row_store *unique;
} total;

/* While projecting completed groups, an independent scalar reduction can
 * read the same unfinalized totals. IDs address aggregate instructions. */
typedef struct {
    const total *states;
    const uint16_t *ids;
    size_t groups;
    unsigned stride;
} group_view;

/* Origin = input ordinal * AUK_FIELDS + source column. Preserve the
 * ordinal to distinguish separate occurrences in a self join. */
enum { R_DERIVED = R_TABLES * AUK_FIELDS };
typedef struct {
    const source *tables[R_TABLES];
    const stage *projection; /* Optional expression layer immediately before GROUP BY. */
    uint16_t parent_key[R_TABLES], key[R_TABLES];
    uint16_t field[R_NODES + 1], slots[2 * AUK_FIELDS], filters[R_STAGES];
    unsigned count, steps;
} input_path;
bool r_input_path(const auk_catalog *, const auk_program *, const stage *, input_path *);
bool r_share_totals(const auk_catalog *, const auk_program *, const stage *, const group_view *, const stage *,
                    total *);

typedef struct {
    total *state;
    struct distinct_key *distinct;
    uint32_t *packed;
    size_t size, used;
    uint32_t *slots;
    uint64_t *hashes;
    size_t bytes, capacity;
    uint16_t ids[R_NODES], count;
    bool ordered, defer_distinct;
} group_map;
void r_group_reserve(group_map *, row_store *, size_t, size_t);
auk_status r_count_distinct(group_map *, workspace *, total *, int64_t);
bool r_union_packed(group_map *, size_t, workspace *, const group_map *const *, const size_t *, unsigned, size_t,
                    void (*)(unsigned, void *(*)(void *), void *, size_t));
auk_status r_merge_distinct(group_map *, workspace *, const group_map *);
auk_status r_group_merge_row(group_map *, row_store *, const record_row *, uint64_t, total **);
auk_status r_store_copy(row_store *, const record_row *);
void r_group_drop(group_map *, workspace *);
auk_status r_group_find(group_map *, row_store *, const cell *, total **);
/* An optional execution-local index for a correlated equality scan.
 * Its storage is one allocation, never attached to the immutable program. */
typedef struct {
    void *data;
    size_t bytes, mask, blocks;
    uint64_t base;
    const uint32_t *heads;
    const struct column_store *table;
    const struct dc_index *index;
    uint64_t proven[(R_NODES + 63) / 64];
    int column;
    bool attempted, has_null, dense, filtered, unique, cached;
} correlation;
static inline bool r_in_bitmap(const correlation *idx, int64_t key) {
    uint64_t pos = (uint64_t)key - idx->base;
    return pos <= idx->mask && (((const uint64_t *)idx->data)[pos >> 6] & (UINT64_C(1) << (pos & 63)));
}
/* A chain of single-use field projections. Each consumer reads the
 * preceding stage's output as its left input. */
typedef struct input_filter {
    const auk_program *program;
    const auk_catalog *catalog;
    const cell *args;
    const stage *step;
    const struct input_filter *consumer;
} input_filter;
struct scan_filter {
    const input_filter *conditions;
    size_t from_row, until_row;
    const correlation *required, *future;
    const correlation *subset;
    const bool *stop;
    /* Resident scans can populate the consumer's field slots directly.
     * For a join, a NULL visitor requests index construction only. */
    cell *target;
    correlation *seek;
    workspace *work;
    int64_t value, other;
    int64_t low, high;
    auk_run_stats *stats;
    /* A provider may fill scalar totals instead of emitting individual rows
     * only when the complete predicate is known and all aggregates qualify. */
    const stage *step;
    const ins *code;
    total *totals;
    unsigned workers;
    int column, key, required_field, subset_column, future_field, second;
    uint8_t fields[AUK_FIELDS], count;
    bool join, require_seek, unequal;
};

/* An adapter can supply its own column destination for a final projection.
 * The ordinary public API always returns a row iterator. */
struct column_sink;
auk_status r_run_into(const auk_catalog *, const auk_program *, const cell *, size_t, const auk_run_options *,
                      auk_output **, auk_error *, struct column_sink *);

/* A declined batch runs the original stage from the beginning. */
struct batch_query {
    group_view *completed;
    const row_store *output;
    const input_path *path;
    const struct column_store *left, *right;
    const auk_program *program;
    const stage *step;
    const stage_options *options;
    const stage *right_filter;
    unsigned workers;
    const cell *args;
    const scan_filter *filter;
    workspace *work;
    cell *fields;
    total *totals;
    struct column_sink *sink;
    uint64_t skip, limit;
    auk_status (*project)(void *);
    void *context;
};

bool r_mergeable(const ins *, const ins *);
auk_status r_merge_total(total *, const total *, const ins *);
auk_status r_accumulate(workspace *, total *, const ins *, dtype, cell);
auk_status r_answer(const total *, const ins *, dtype, cell *, char *);
void r_window_init(const auk_program *, const stage *, const row_store *, row_store *);
auk_status r_windows(const auk_program *, const stage *, row_store *, row_store *);

auk_status r_encode(const cell *, const dtype *, int, uint64_t, record_row **);
auk_status r_decode(const record_row *, const dtype *, int, cell *);
auk_status r_sequential(FILE *, record_row **);
auk_status r_read(int, uint64_t *, record_row **);
#ifdef AUK_AGENT
auk_status ag_read_record(int, uint64_t *, record_row **, size_t, struct read_window **, uint64_t);
#endif
auk_status r_write(FILE *, record_row *);
auk_status r_spool_record(spool *, record_row *);
bool r_top_candidate(const row_store *, const cell *, unsigned);
auk_status r_store_add(row_store *, const cell *);
auk_status r_finish(row_store *);
auk_status r_flush(row_store *);
void r_clean(row_store *);
auk_status r_next(row_iter *, const cell **);
void r_end_iter(row_iter *);
int r_cmp_rows(const row_store *, const record_row *, const record_row *);
int r_cli(int, char **);
#endif
