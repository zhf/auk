#ifndef TEAL_HEAP_H
#define TEAL_HEAP_H
#include <stddef.h>
#include <stdbool.h>

/* A max heap retains the earliest k records. Each user supplies its own
 * strict order (including NULL placement and tie breakers). Specialize
 * for rows, group states, pointers or row numbers without indirect calls. */
#define TEAL_HEAP(Context, Item, before)                                      \
    static void heap_sift(Context ctx, Item *items, size_t n, size_t i) {     \
        Item saved = items[i];                                                \
        while (i < n / 2) {                                                   \
            size_t j = i * 2 + 1;                                             \
            if (j + 1 < n && before(ctx, items[j], items[j + 1])) ++j;        \
            if (!before(ctx, saved, items[j])) break;                         \
            items[i] = items[j];                                              \
            i = j;                                                            \
        }                                                                     \
        items[i] = saved;                                                     \
    }                                                                         \
    static void heap_build(Context ctx, Item *items, size_t n) {              \
        for (size_t i = n / 2; i; --i) heap_sift(ctx, items, n, i - 1);       \
    }                                                                         \
    static void heap_finish(Context ctx, Item *items, size_t n, bool built) { \
        if (!built) heap_build(ctx, items, n);                                \
        while (n > 1) {                                                       \
            Item tail = items[--n];                                           \
            items[n] = items[0];                                              \
            items[0] = tail;                                                  \
            heap_sift(ctx, items, n, 0);                                      \
        }                                                                     \
    }
#endif
