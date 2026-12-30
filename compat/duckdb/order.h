#ifndef TEAL_DC_ORDER_H
#define TEAL_DC_ORDER_H
#include "adapter.h"

/* Intermediate columns include hidden ORDER BY expressions. The row
 * permutation and serials are local to one invocation of the executor. */
typedef struct dc_order {
    const batch_query *q;
    size_t width, count, capacity, bytes;
    uint64_t keep, seen;
    int64_t *data;
    uint64_t *serial;
    uint32_t *rows;
    uint8_t *nulls;
    uint16_t roots[R_WIDTH];
    const dc_dictionary *dict[R_WIDTH];
    int64_t *upper[TEAL_FIELDS];
    bool windows;
} dc_order;

void dc_order_begin(dc_order *, const batch_query *);
bool dc_order_append(dc_order *, dc_vector *const *, size_t);
bool dc_order_finish(dc_order *, dc_vector *const *);
bool dc_permute(dc_order *, const sort_key *, unsigned, bool);
bool dc_windows(dc_order *);
void dc_order_clear(dc_order *);
#endif
