/* Single-reader smoke test. Replay the same workload through the kernel or
 * prepared SQL API. Both exclude table setup. Time preparation separately. */
#define _POSIX_C_SOURCE 200809L
#include "auk.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { ROWS = 1048576, WIDTH = 4096, WARMUPS = 20, CHECKS = 200 };

static uint64_t monotonic_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) {
        perror("clock_gettime");
        exit(EXIT_FAILURE);
    }
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

/* Sum x % 1009 + 1 over all nonnegative x less than end. */
static int64_t prefix(int64_t end) {
    int64_t r = end % 1009;
    return (end / 1009) * 1009 * 1010 / 2 + r * (r + 1) / 2;
}

static void check(auk_status status) {
    if (status != AUK_OK) {
        fprintf(stderr, "range benchmark failed: %s\n", auk_status_string(status));
        exit(EXIT_FAILURE);
    }
}

static auk_statement *prepare(const auk_table *table) {
    static const char sql[] = "SELECT CAST(SUM(amount) AS BIGINT) FROM events "
                              "WHERE event_id >= ? AND event_id < ?";
    auk_statement *s = NULL;
    check(auk_prepare(table, sql, sizeof(sql) - 1, &s, NULL));
    return s;
}

static void measure_prepare(const auk_table *table, const char *layout) {
    enum { PREP_WARMUPS = 1000, PREP_CHECKS = 10000 };
    for (int i = 0; i < PREP_WARMUPS; ++i) auk_release(prepare(table));
    uint64_t start = monotonic_ns();
    for (int i = 0; i < PREP_CHECKS; ++i) auk_release(prepare(table));
    uint64_t end = monotonic_ns();
    if (end <= start) {
        fputs("Invalid interval from monotonic clock\n", stderr);
        exit(EXIT_FAILURE);
    }
    printf("prepare_release,%s,%d,%u,,,%d,0,0,%" PRIu64 ",%.2f\n",
           layout, ROWS, AUK_DEFAULT_BLOCK_ROWS, PREP_CHECKS,
           end - start, PREP_CHECKS * 1e9 / (double)(end - start));
}

static void measure(const auk_range_plan *plan, const auk_statement *statement,
                    const char *layout, bool prune) {
    auk_result results[WARMUPS + CHECKS];
    int64_t bounds[WARMUPS + CHECKS];
    uint32_t seed = 379u + 8651u;
    for (size_t i = 0; i < WARMUPS + CHECKS; i++) {
        seed = seed * 1664525u + 1013904223u;
        bounds[i] = seed % (ROWS - WIDTH + 1u);
    }
    uint64_t start = 0;
    for (size_t i = 0; i < WARMUPS + CHECKS; i++) {
        if (i == WARMUPS) start = monotonic_ns();
        if (statement) {
            int64_t values[] = {bounds[i], bounds[i] + WIDTH};
            check(auk_execute(statement, values, 2, prune, &results[i]));
        } else {
            check(auk_execute_range(plan, bounds[i], bounds[i] + WIDTH, prune, &results[i]));
        }
    }
    uint64_t end = monotonic_ns();
    if (end <= start) {
        fputs("Invalid interval from monotonic clock\n", stderr);
        exit(EXIT_FAILURE);
    }
    size_t scanned = 0, skipped = 0;
    for (size_t i = 0; i < WARMUPS + CHECKS; i++) {
        const auk_result *r = &results[i];
        int64_t expected = prefix(bounds[i] + WIDTH) - prefix(bounds[i]);
        if (r->is_null || r->value != expected || r->rows_matched != WIDTH ||
            r->rows_scanned > ROWS || r->blocks_skipped > r->blocks_total ||
            (!prune && (r->rows_scanned != ROWS || r->blocks_skipped != 0))) {
            fprintf(stderr, "%s prune=%d failed at query %zu (lo=%" PRId64 ")\n",
                    layout, (int)prune, i, bounds[i]);
            exit(EXIT_FAILURE);
        }
        if (i >= WARMUPS) {
            scanned += r->rows_scanned;
            skipped += r->blocks_skipped;
        }
    }
    if (statement) fputs("execute,", stdout);
    printf("%s,%d,%u,%d,%d,%d,%zu,%zu,%" PRIu64 ",%.2f\n",
           layout, ROWS, AUK_DEFAULT_BLOCK_ROWS, WIDTH, (int)prune, CHECKS,
           scanned, skipped, end - start, CHECKS * 1e9 / (double)(end - start));
}

int main(int argc, char **argv) {
    bool sql = argc == 2 && strcmp(argv[1], "--sql") == 0;
    if (!sql && argc != 1) {
        fputs("Usage: range-bench [--sql]\n", stderr);
        return EXIT_FAILURE;
    }
    int64_t *ids = malloc(ROWS * sizeof(*ids));
    int64_t *amounts = malloc(ROWS * sizeof(*amounts));
    if (!ids || !amounts) {
        free(ids);
        free(amounts);
        fputs("Failed to allocate benchmark input\n", stderr);
        return EXIT_FAILURE;
    }
    if (sql) fputs("phase,", stdout);
    puts("layout,rows,block_rows,width,prune,checks,rows_scanned,blocks_skipped,monotonic_ns,qps");
    for (int scattered = 0; scattered < 2; scattered++) {
        const char *layout = scattered ? "scattered" : "ordered";
        int64_t multiplier = scattered ? 15485863 : 1;
        for (int64_t i = 0; i < ROWS; i++) {
            ids[i] = (i * multiplier) % ROWS;
            amounts[i] = ids[i] % 1009 + 1;
        }
        auk_table *table = NULL;
        check(auk_table_create((auk_column){ids, NULL}, (auk_column){amounts, NULL},
                                ROWS, AUK_DEFAULT_BLOCK_ROWS, &table));
        if (sql) {
            measure_prepare(table, layout);
            auk_statement *statement = prepare(table);
            measure(NULL, statement, layout, false);
            measure(NULL, statement, layout, true);
            auk_release(statement);
        } else {
            auk_range_plan plan;
            check(auk_prepare_range(table, AUK_SUM_AMOUNT, &plan));
            measure(&plan, NULL, layout, false);
            measure(&plan, NULL, layout, true);
        }
        auk_table_destroy(table);
    }
    free(ids);
    free(amounts);
    return EXIT_SUCCESS;
}
