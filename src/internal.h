#ifndef TEAL_INTERNAL_H
#define TEAL_INTERNAL_H

#include "teal.h"
#include "number.h"
#include "types.h"
#include <stdatomic.h>

#define TRY(x)                                      \
    do {                                            \
        teal_status r_status_ = (x);                \
        if (r_status_ != TEAL_OK) return r_status_; \
    } while (0)

/* Shared by hash joins, grouping, DISTINCT and spill indexes. The caller
 * chooses a power-of-two capacity and always checks the complete key. */
static inline uint64_t teal_hash(uint64_t x) {
    x = (x ^ (x >> 33)) * UINT64_C(0xff51afd7ed558ccd);
    return x ^ (x >> 33);
}

static inline size_t teal_bucket(int64_t key, size_t mask) { return (size_t)teal_hash((uint64_t)key) & mask; }

typedef struct {
    int64_t min;
    int64_t max;
    bool has_key;
    bool has_null;
    bool ordered; /* Proven on flat input only. */
} teal_block;

/* Native snapshots share completed blocks. Values are followed by the two
 * bitmaps. Borrowed and imported tables retain their flat column layout. */
typedef struct {
    atomic_size_t refs;
    void *texts;
    size_t rows;
    int64_t values[];
} teal_chunk;

struct teal_table {
    teal_column keys;
    teal_column amounts;
    size_t rows;
    size_t block_rows;
    size_t blocks;
    teal_block *index;
    teal_chunk **chunks;
    void *owned_amounts;
    void *texts;
    const struct teal_disk_lookup *disk;
    teal_type amount_type;
};

static inline bool valid_at(teal_column col, size_t i) {
    return !col.validity || ((col.validity[i / 8] >> (i % 8)) & 1u) != 0;
}

static inline size_t block_end(const teal_table *t, size_t start) {
    size_t left = t->rows - start;
    return start + (left < t->block_rows ? left : t->block_rows);
}

typedef struct {
    teal_column keys;
    teal_column amounts;
    size_t start;
    size_t end;
} teal_view;

static inline teal_view view_block(const teal_table *t, size_t b) {
    if (t->chunks) {
        const teal_chunk *chunk = t->chunks[b];
        size_t n = chunk->rows;
        const uint8_t *bits = (const uint8_t *)(chunk->values + 2 * n);
        return (teal_view){{chunk->values, bits}, {chunk->values + n, bits + (n + 7) / 8}, 0, n};
    }
    size_t start = b * t->block_rows;
    return (teal_view){t->keys, t->amounts, start, block_end(t, start)};
}

/* Only discard a key bitmap after the entire logical block was indexed. */
static inline teal_view scan_block(const teal_table *t, size_t b) {
    teal_view v = view_block(t, b);
    if (!t->index[b].has_null) v.keys.validity = NULL;
    return v;
}

/* For random access on the build side of a join. */
static inline teal_column column_at(const teal_table *t, bool amount, size_t *row) {
    if (!t->chunks) return amount ? t->amounts : t->keys;
    size_t b = *row / t->block_rows;
    *row -= b * t->block_rows;
    teal_view v = view_block(t, b);
    return amount ? v.amounts : v.keys;
}

static inline void index_key(teal_block *block, int64_t key) {
    if (!block->has_key || key < block->min) block->min = key;
    if (!block->has_key || key > block->max) block->max = key;
    block->has_key = true;
}

static inline bool outside_range(const teal_block *block, int64_t lo, int64_t hi) {
    return lo >= hi || !block->has_key || block->max < lo || block->min >= hi;
}

/* Unsigned distance makes a half-open signed range a single comparison,
 * including ranges crossing zero. Give empty/reversed ranges width zero. */
static inline uint64_t range_width(int64_t lo, int64_t hi) { return lo < hi ? (uint64_t)hi - (uint64_t)lo : 0; }

static inline size_t teal_lower_bound(const int64_t *keys, size_t lo, size_t hi, int64_t target) {
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (keys[mid] < target) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Call after recording the whole candidate block in the scan metrics.
 * Only a proven non-null range can skip the per-row predicate. */
static inline bool teal_block_range(teal_view *v, const teal_block *block, const int64_t *bounds, bool prune) {
    if (!prune || v->keys.validity) return false;
    if (block->min >= bounds[0] && block->max < bounds[1]) return true;
    if (!block->ordered) return false;
    if (block->min < bounds[0]) v->start = teal_lower_bound(v->keys.values, v->start, v->end, bounds[0]);
    if (block->max >= bounds[1]) v->end = teal_lower_bound(v->keys.values, v->start, v->end, bounds[1]);
    return true;
}

static inline size_t next_match(teal_column keys, size_t i, size_t end, uint64_t start, uint64_t width) {
    if (!keys.validity) {
        while (i < end && end - i >= 8) {
            if ((uint64_t)keys.values[i] - start < width) return i;
            if ((uint64_t)keys.values[i + 1] - start < width) return i + 1;
            if ((uint64_t)keys.values[i + 2] - start < width) return i + 2;
            if ((uint64_t)keys.values[i + 3] - start < width) return i + 3;
            if ((uint64_t)keys.values[i + 4] - start < width) return i + 4;
            if ((uint64_t)keys.values[i + 5] - start < width) return i + 5;
            if ((uint64_t)keys.values[i + 6] - start < width) return i + 6;
            if ((uint64_t)keys.values[i + 7] - start < width) return i + 7;
            i += 8;
        }
        while (i < end && (uint64_t)keys.values[i] - start >= width) ++i;
    } else {
        while (i < end && (!valid_at(keys, i) || (uint64_t)keys.values[i] - start >= width)) ++i;
    }
    return i;
}

/* A total is valid across any number of input batches. Only finalization
 * converts a requested sum to BIGINT, allowing intermediate cancellation. */
typedef struct {
    union {
        __int128 sum;
        double real_sum;
    };
    int64_t min, max;
    size_t count, nonnull;
} teal_total;

#define TEAL_TEXT_EXTREMA (1u << 11)
#define TEAL_FLOATING_SUM (1u << 10)
#define TEAL_AGG_BIT(a) (1u << (a))

static inline void total_add(teal_total *total, int64_t value, bool missing, unsigned mask) {
    ++total->count;
    if (missing) return;
    if (mask & TEAL_FLOATING_SUM) total->real_sum += decode_double(value);
    else if (mask & (TEAL_AGG_BIT(TEAL_SUM_AMOUNT) | TEAL_AGG_BIT(TEAL_AVG_AMOUNT))) total->sum += value;
    if (mask & (TEAL_AGG_BIT(TEAL_MIN_AMOUNT) | TEAL_AGG_BIT(TEAL_MAX_AMOUNT))) {
        bool text = (mask & TEAL_TEXT_EXTREMA) != 0;
        if (!total->nonnull || slot_order(value, total->min, text) < 0) total->min = value;
        if (!total->nonnull || slot_order(value, total->max, text) > 0) total->max = value;
    }
    ++total->nonnull;
}

teal_status teal_final_value(const teal_total *total, teal_aggregate op, int64_t *val, bool *null);
void teal_scan_total(const teal_table *t, unsigned mask, bool filtered, const int64_t bounds[2], bool prune,
                     teal_total *total, teal_result *metrics);
teal_status teal_scalar(const teal_range_plan *plan, bool filtered, const int64_t bounds[2], bool prune,
                        teal_result *out);

typedef enum { CMP_NONE, CMP_EQ, CMP_NE, CMP_LT, CMP_LE, CMP_GT, CMP_GE } teal_comparison;

static inline bool teal_compare(teal_comparison op, __int128 x, __int128 y) {
    switch (op) {
    case CMP_EQ: return x == y;
    case CMP_NE: return x != y;
    case CMP_LT: return x < y;
    case CMP_LE: return x <= y;
    case CMP_GT: return x > y;
    case CMP_GE: return x >= y;
    default: return false;
    }
}

typedef enum { SCALAR, GROUPED, TOP_K, JOIN_ROWS, JOIN_AGG, PROJECT } query_kind;
typedef enum { EVENT_ID, EVENT_AMOUNT, LOOKUP_ID, LOOKUP_AMOUNT } field_id;

struct teal_statement {
    struct teal_expression *expr;
    void *texts;
    teal_range_plan plan;
    const teal_table *lookup;
    size_t parameters;
    int64_t bounds[2];
    int64_t divisor;
    size_t aggregate_count;
    int64_t limit;
    int64_t threshold;
    size_t projection_count;
    field_id projection[TEAL_MAX_COLUMNS];
    field_id group_field;
    field_id aggregate_field;
    query_kind kind;
    teal_aggregate aggregates[TEAL_MAX_COLUMNS];
    teal_type types[TEAL_MAX_COLUMNS];
    unsigned aggregate_mask;
    teal_comparison comparison;
    teal_aggregate having;
    bool filtered;
    bool left_join;
    bool descending;
    bool nulls_first;
    bool tie_descending;
    bool tie_nulls_first;
    bool limit_parameter;
    bool threshold_parameter;
};

typedef struct {
    size_t *heads;
    size_t *next;
    size_t buckets;
    uint64_t first;
    bool direct;
} teal_join_index;

teal_status teal_build_join(const teal_table *right, size_t *budget, teal_join_index *index);
size_t teal_find_join(const teal_join_index *index, const teal_table *right, int64_t key, size_t previous);

/* A source lends each pair of columns for just one call to emit. */
typedef teal_status (*teal_emit)(void *state, teal_column ids, teal_column amounts, size_t rows);
typedef teal_status (*teal_source)(void *source, teal_emit emit, void *state);
teal_status teal_execute_source(const teal_statement *s, const int64_t *values, size_t count, bool prune,
                                size_t budget, teal_source read, void *source, teal_rows *out,
                                teal_cursor *cursor);

#endif
