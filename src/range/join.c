#include "internal.h"

#include <stdlib.h>

/* A narrow key domain can use an exact slot per key. Unsigned differences
 * handle negative minima without overflowing even at the BIGINT endpoints. */
static size_t domain(const teal_table *t, size_t words, uint64_t *first) {
    teal_block keys = {0};
    for (size_t b = 0; b < t->blocks; ++b) {
        if (!t->index[b].has_key) continue;
        index_key(&keys, t->index[b].min);
        index_key(&keys, t->index[b].max);
    }
    if (!keys.has_key) return 0;
    *first = (uint64_t)keys.min;
    uint64_t range = (uint64_t)keys.max - *first;
    return range < words ? (size_t)range + 1 : 0;
}

/* Reverse insertion preserves duplicate order. Zero ends each one-based chain. */
static bool populate(const teal_table *right, teal_join_index *index) {
    for (size_t b = right->blocks; b; --b) {
        teal_view v = view_block(right, b - 1);
        for (size_t i = v.end; i > v.start; --i) {
            if (!valid_at(v.keys, i - 1)) continue;
            int64_t key = v.keys.values[i - 1];
            size_t slot =
                index->direct ? (size_t)((uint64_t)key - index->first) : teal_bucket(key, index->buckets - 1);
            size_t row = right->chunks ? (b - 1) * right->block_rows + i : i;
            if (index->next) index->next[row - 1] = index->heads[slot];
            else if (index->heads[slot]) return false;
            index->heads[slot] = row;
        }
    }
    return true;
}

teal_status teal_build_join(const teal_table *right, size_t *budget, teal_join_index *index) {
    if (!right->rows) return TEAL_OK;
    size_t buckets = 1;
    while (buckets < right->rows) buckets *= 2;
    /* Keep the original chained index as the upper bound on memory. */
    size_t words = buckets + right->rows;
    uint64_t first = 0;
    size_t slots = domain(right, words, &first);
    if (slots && slots <= *budget / sizeof(size_t)) {
        size_t *direct = calloc(slots, sizeof(*direct));
        if (!direct) return TEAL_NO_MEMORY;
        *index = (teal_join_index){direct, NULL, slots, first, true};
        if (populate(right, index)) {
            *budget -= slots * sizeof(size_t);
            return TEAL_OK;
        }
        free(direct);
        *index = (teal_join_index){0};
    }
    if (words > *budget / sizeof(size_t)) return TEAL_RESOURCE_LIMIT;
    size_t *heads = calloc(words, sizeof(size_t));
    if (!heads) return TEAL_NO_MEMORY;
    *budget -= words * sizeof(size_t);
    *index = (teal_join_index){heads, heads + buckets, buckets, 0, false};
    populate(right, index);
    return TEAL_OK;
}

size_t teal_find_join(const teal_join_index *index, const teal_table *right, int64_t key, size_t previous) {
    if (!index->buckets) return 0;
    if (index->direct) {
        uint64_t slot = (uint64_t)key - index->first;
        return !previous && slot < index->buckets ? index->heads[slot] : 0;
    }
    size_t row = previous ? index->next[previous - 1] : index->heads[teal_bucket(key, index->buckets - 1)];
    while (row) {
        size_t i = row - 1;
        teal_column keys = column_at(right, false, &i);
        if (keys.values[i] == key) break;
        row = index->next[row - 1];
    }
    return row;
}
