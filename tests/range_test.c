#include "auk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

static void known_results(void) {
    const int64_t key[] = {INT64_MIN, -2, -2, 0, 1, 1, 9, 2, INT64_MAX};
    const int64_t val[] = {5, -2, 83, 9, 6, -4, 12, 77, 88};
    /* Rows 6 and 7 have no key. Rows 2 and 3 have no amount. */
    const uint8_t keys[] = {0x3f, 0x01}, amounts[] = {0xf3, 0x01};
    auk_table *t = NULL;
    CHECK(auk_table_create((auk_column){key,keys}, (auk_column){val,amounts}, 9, 2, &t) == AUK_OK);
    auk_range_plan s, all, n;
    CHECK(auk_prepare_range(t, AUK_SUM_AMOUNT, &s) == AUK_OK);
    CHECK(auk_prepare_range(t, AUK_COUNT_ALL, &all) == AUK_OK);
    CHECK(auk_prepare_range(t, AUK_COUNT_AMOUNT, &n) == AUK_OK);
    auk_result r;
    for (int p = 0; p < 2; ++p) {
        CHECK(auk_execute_range(&s, -2, 2, p, &r) == AUK_OK);
        CHECK(!r.is_null && r.value == 0 && r.rows_matched == 5);
        CHECK(r.blocks_total == 5 && r.blocks_skipped == (p ? 2u : 0u));
        CHECK(r.rows_scanned == (p ? 6u : 9u));
        CHECK(auk_execute_range(&s, INT64_MIN, INT64_MAX, p, &r) == AUK_OK);
        CHECK(!r.is_null && r.value == 5 && r.rows_matched == 6);
        CHECK(auk_execute_range(&s, 0, 1, p, &r) == AUK_OK && r.is_null && r.rows_matched == 1);
        CHECK(auk_execute_range(&all, -2, 2, p, &r) == AUK_OK && !r.is_null && r.value == 5);
        CHECK(auk_execute_range(&n, -2, 2, p, &r) == AUK_OK && !r.is_null && r.value == 3);
        CHECK(auk_execute_range(&all, 3, 3, p, &r) == AUK_OK && !r.is_null && r.value == 0);
        CHECK(auk_execute_range(&s, 2, -1, p, &r) == AUK_OK && r.is_null);
        CHECK(auk_execute_range(&n, 2, 5, p, &r) == AUK_OK && !r.is_null && r.value == 0);
    }
    auk_table_destroy(t);
}

static void limits(void) {
    const int64_t k[] = {1, 2, 3, 4, 5, 6};
    const int64_t a[] = {INT64_MAX, 1, -1, INT64_MIN, -1, 1};
    auk_table *t = NULL;
    auk_range_plan s;
    auk_result r;
    CHECK(auk_table_create((auk_column){k,NULL}, (auk_column){a,NULL}, 6, 1, &t) == AUK_OK);
    CHECK(auk_prepare_range(t, AUK_SUM_AMOUNT, &s) == AUK_OK);
    for (int p = 0; p < 2; ++p) {
        CHECK(auk_execute_range(&s, 1, 3, p, &r) == AUK_OVERFLOW);
        CHECK(auk_execute_range(&s, 4, 6, p, &r) == AUK_OVERFLOW);
        CHECK(auk_execute_range(&s, 1, 4, p, &r) == AUK_OK && r.value == INT64_MAX);
        CHECK(auk_execute_range(&s, 4, 7, p, &r) == AUK_OK && r.value == INT64_MIN);
        CHECK(auk_execute_range(&s, 1, 7, p, &r) == AUK_OK && r.value == -1);
    }
    auk_table_destroy(t);
}

static void invalid_and_empty(void) {
    auk_column nil = {NULL, NULL};
    auk_table *t = NULL;
    auk_range_plan s = {0};
    auk_result r;
    CHECK(auk_table_create(nil, nil, 1, 1, &t) == AUK_INVALID && !t);
    CHECK(auk_table_create(nil, nil, 0, 0, &t) == AUK_INVALID && !t);
    CHECK(auk_table_create(nil, nil, 0, 1, NULL) == AUK_INVALID);
    CHECK(auk_prepare_range(NULL, AUK_COUNT_ALL, &s) == AUK_INVALID);
    CHECK(auk_execute_range(&s, 0, 7, true, &r) == AUK_INVALID);
    CHECK(auk_execute_range(NULL, 0, 7, true, &r) == AUK_INVALID);
    CHECK(auk_table_create(nil, nil, 0, SIZE_MAX, &t) == AUK_OK);
    CHECK(auk_prepare_range(t, (auk_aggregate)99, &s) == AUK_INVALID);
    CHECK(auk_prepare_range(t, AUK_SUM_AMOUNT, NULL) == AUK_INVALID);
    CHECK(auk_prepare_range(t, AUK_SUM_AMOUNT, &s) == AUK_OK);
    CHECK(auk_execute_range(&s, 0, 7, true, NULL) == AUK_INVALID);
    CHECK(auk_execute_range(&s, 0, 7, true, &r) == AUK_OK && r.is_null && r.blocks_total == 0);
    CHECK(auk_prepare_range(t, AUK_COUNT_ALL, &s) == AUK_OK);
    CHECK(auk_execute_range(&s, 0, 7, false, &r) == AUK_OK && r.value == 0 && !r.is_null);
    CHECK(strlen(auk_status_string(AUK_NO_MEMORY)) > 0);
    auk_table_destroy(t);
    auk_table_destroy(NULL);
}

/* Reference sums use small values so ordinary int64 arithmetic is exact.
 * Vary block lengths independently from validity bitmap byte boundaries. */
static void sweep(void) {
    enum { N = 113 };
    int64_t k[N], a[N];
    uint8_t vk[(N+7)/8] = {0}, va[(N+7)/8] = {0};
    for (size_t i = 0; i < N; ++i) {
        k[i] = (int64_t)(i * 43 % 29) - 14;
        a[i] = (int64_t)(i * 19 % 71) - 35;
        if (i % 11) vk[i/8] |= (uint8_t)(1u << (i%8));
        if (i % 5) va[i/8] |= (uint8_t)(1u << (i%8));
    }
    const size_t sizes[] = {1, 2, 7, 8, 9, 16, 41, N, AUK_DEFAULT_BLOCK_ROWS, SIZE_MAX};
    for (size_t b = 0; b < sizeof(sizes)/sizeof(*sizes); ++b) {
        auk_table *t = NULL;
        CHECK(auk_table_create((auk_column){k,vk}, (auk_column){a,va}, N, sizes[b], &t) == AUK_OK);
        for (int op = AUK_SUM_AMOUNT; op <= AUK_COUNT_AMOUNT; ++op) {
            auk_range_plan s;
            CHECK(auk_prepare_range(t, (auk_aggregate)op, &s) == AUK_OK);
            for (int lo = -17; lo <= 17; lo += 2) {
                for (int hi = -17; hi <= 17; hi += 3) {
                    int64_t total = 0, matches = 0, nonnull = 0;
                    for (size_t i = 0; i < N; ++i) {
                        if (i % 11 && k[i] >= lo && k[i] < hi) {
                            ++matches;
                            if (i % 5) { ++nonnull; total += a[i]; }
                        }
                    }
                    int64_t expected = op == AUK_SUM_AMOUNT ? total :
                                       op == AUK_COUNT_ALL ? matches : nonnull;
                    for (int prune = 0; prune < 2; ++prune) {
                        auk_result r;
                        CHECK(auk_execute_range(&s, lo, hi, prune, &r) == AUK_OK);
                        CHECK(r.is_null == (op == AUK_SUM_AMOUNT && !nonnull));
                        CHECK(r.is_null || r.value == expected);
                        CHECK(r.rows_matched == (size_t)matches);
                        CHECK(r.rows_scanned <= N && r.rows_scanned >= r.rows_matched);
                        CHECK(r.blocks_skipped <= r.blocks_total);
                        CHECK(prune || (r.rows_scanned == N && !r.blocks_skipped));
                    }
                }
            }
        }
        auk_table_destroy(t);
    }
}

int main(void) {
    known_results();
    limits();
    invalid_and_empty();
    sweep();
    printf("Auk range tests passed (%zu assertions)\n", checks);
    return 0;
}
