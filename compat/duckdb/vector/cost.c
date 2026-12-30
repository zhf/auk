#include "adapter.h"

/* A sample mask records every condition satisfied by the SAME probe row.
 * Pricing the next lookup against the survivors of the entire prefix
 * preserves correlations that a product of marginal rates loses. */
enum { EXACT = 8, STATES = 1 << EXACT };
_Static_assert(R_TABLES <= 16, "a sample must fit a mask");

static unsigned survivors(const uint16_t *sample, unsigned n, unsigned mask) {
    unsigned count = 0;
    for (unsigned i = 0; i < n; ++i) count += (sample[i] & mask) == mask;
    return count;
}

static unsigned greedy(const uint16_t *sample, unsigned n, const unsigned *cost, unsigned width, uint8_t *order) {
    unsigned prefix = 0, remaining = n;
    for (unsigned i = 0; i < width; ++i) {
        unsigned best = width, after = remaining;
        for (unsigned j = 0; j < width; ++j) {
            if (prefix & (1u << j)) continue;
            unsigned next = survivors(sample, n, prefix | (1u << j));
            if (best == width ||
                (uint64_t)(remaining - next) * cost[best] > (uint64_t)(remaining - after) * cost[j]) {
                best = j;
                after = next;
            }
        }
        order[i] = (uint8_t)best;
        prefix |= 1u << best;
        remaining = after;
    }
    return remaining;
}

/* For small sets enumerate all subsets, not all permutations. The cost of
 * an action is paid only by rows surviving earlier actions. Return the
 * observed cardinality of the intersection for sizing the reduction. */
unsigned dc_cost_order(const uint16_t *sample, unsigned n, const unsigned *cost, unsigned width, uint8_t *order) {
    if (width > EXACT) return greedy(sample, n, cost, width, order);
    unsigned counts[STATES] = {0};
    uint64_t best[STATES];
    uint8_t choice[STATES];
    unsigned all = (1u << width) - 1;
    for (unsigned i = 0; i < n; ++i) counts[sample[i]]++;
    for (unsigned bit = 1; bit <= all; bit <<= 1)
        for (unsigned mask = 0; mask <= all; ++mask)
            if (!(mask & bit)) counts[mask] += counts[mask | bit];
    best[all] = 0;
    for (unsigned mask = all; mask--;) {
        best[mask] = UINT64_MAX;
        for (unsigned j = 0; j < width; ++j) {
            if (mask & (1u << j)) continue;
            uint64_t work = (uint64_t)counts[mask] * cost[j] + best[mask | (1u << j)];
            if (work < best[mask]) {
                best[mask] = work;
                choice[mask] = (uint8_t)j;
            }
        }
    }
    unsigned prefix = 0;
    for (unsigned i = 0; i < width; i++) {
        order[i] = choice[prefix];
        prefix |= 1u << order[i];
    }
    return counts[all];
}
