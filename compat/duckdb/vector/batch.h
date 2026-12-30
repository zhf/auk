#ifndef TEAL_BATCH_H
#define TEAL_BATCH_H
#include "order.h"
#include "fuse.h"
#include <limits.h>

enum { LANES = DC_LANES, SLOTS = R_NODES + R_KEYS + 1 };
_Static_assert(TEAL_DEFAULT_BLOCK_ROWS <= UINT16_MAX, "lane offsets must fit");

typedef struct {
    const dc_block *block;
    int64_t key;
    uint32_t offset, next;
} entry;

typedef struct {
    entry *entries;
    uint32_t *heads;
    uint64_t base;
    size_t slots, bytes;
    bool dense, unique;
} lookup;

typedef struct {
    const cell *key;
    const dc_block *block;
    const dc_dictionary *const *dicts;
    uint32_t left, right, index, width;
} group;

typedef struct {
    total *states;
    group *groups;
    cell *keys;
    unsigned width;
    uint32_t *slots;
    size_t count, capacity, bytes;
} grouping;

/* A distinct bucket covers a run of 64 values for one aggregate in one
 * group. Zero bits denote an empty slot, so every signed key is usable. */
typedef struct {
    uint64_t owner, block, bits;
} distinct_slot;

typedef struct {
    const batch_query *q;
    distinct_slot *distinct;
    size_t used_slots, slot_capacity;
    uint16_t ops[SLOTS], aggregates[R_NODES + 1], key[R_KEYS];
    uint16_t accumulator[R_NODES + 1], outputs[R_NODES + 1];
    uint16_t reuse[R_NODES + 1];
    unsigned nops, nagg, ntests, nout;
    dc_condition tests[R_KEYS];
    const dc_dictionary *key_dicts[R_KEYS];
    dc_vector *v[SLOTS];
    dc_vector *vectors;
    size_t vector_bytes;
    lookup join;
    dc_chain *chain;
    const dc_fold *fold;
    grouping map;
    uint64_t first_key;
    size_t domain;
    unsigned prefix;
    bool runs, dependent, carry;
    const dc_block *block;
    uint16_t rows[LANES];
    uint32_t matches[LANES], ids[LANES];
    size_t n;
    dc_order *order;
    uint64_t scanned, skipped, offset, remaining;
} batch;

static inline const dc_dictionary *dictionary(const batch_query *q, unsigned column) {
    const column_store *t = q->left;
    if (q->path) {
        t = q->path->tables[column / TEAL_FIELDS]->store;
        column %= TEAL_FIELDS;
    } else if (column >= (unsigned)t->width) {
        column -= t->width;
        t = q->right;
    }
    return dc_coded(t, column) ? &t->dict : NULL;
}

bool dc_plan_batch(batch *);
void dc_compact_states(batch *);
#endif
