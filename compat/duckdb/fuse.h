#ifndef TEAL_DUCKDB_FUSE_H
#define TEAL_DUCKDB_FUSE_H
#include "adapter.h"

/* Small fixed-width reductions. The first lane of every group counts
 * rows, remaining lanes hold sums shared by SUM and AVG. */
enum { DC_FOLD_GROUPS = 256, DC_FOLD_VALUES = 7, DC_FOLD_OPS = 24 };

typedef struct {
    const ins *test;
    cell bound;
    uint32_t bound_code;
} dc_condition;

typedef struct {
    int64_t factor_a, factor_b;
    uint64_t limit;
    uint16_t id, a, b, op;
} dc_operation;

typedef struct {
    dc_operation ops[DC_FOLD_OPS];
    struct {
        uint64_t low, span;
        unsigned column;
    } tests[R_KEYS];
    unsigned nops, ntests, nsums;
    uint16_t values[DC_FOLD_VALUES];
    uint8_t slot[DC_FOLD_VALUES + 1];
    bool coded[2];
} dc_fold;

typedef struct {
    int64_t lanes[DC_FOLD_VALUES + 1];
} dc_partial;
typedef struct {
    dc_partial groups[DC_FOLD_GROUPS + 1];
    uint16_t row[DC_FOLD_GROUPS + 1];
} dc_partials;

bool dc_plan_fold(dc_fold *, const batch_query *, const uint16_t *, unsigned, const uint16_t *, unsigned,
                  const uint16_t *, const dc_condition *, unsigned);
unsigned dc_fold_block(const dc_fold *, const batch_query *, const dc_block *, dc_vector *const *, dc_partials *);
#endif
