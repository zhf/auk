/* Repeated small, unaligned appends with a pinned reader at the original
 * generation. Verify both snapshots independently after each durable write. */
#define _POSIX_C_SOURCE 200809L
#include "teal.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { BATCH = 1025, APPENDS = 12, TRIALS = 3 };

static uint64_t now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) exit(1);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

static void check(teal_status rc) {
    if (rc == TEAL_OK) return;
    fprintf(stderr, "growth benchmark failed: %s\n", teal_status_string(rc));
    exit(1);
}

static void verify(teal_snapshot *s, size_t rows) {
    teal_range_plan plan;
    teal_result r;
    check(teal_prepare_range(teal_snapshot_table(s), TEAL_SUM_AMOUNT, &plan));
    check(teal_execute_range(&plan, 0, INT64_MAX, true, &r));
    int64_t expected = (int64_t)rows * (int64_t)(rows - 1) / 2;
    if (teal_snapshot_info(s).rows != rows || r.rows_matched != rows ||
        r.is_null || r.value != expected) {
        fputs("incorrect pinned or current result\n", stderr);
        exit(1);
    }
}

static void trial(const char *path, size_t initial, int run) {
    int64_t *values = malloc((initial + BATCH * APPENDS) * sizeof(*values));
    if (!values) exit(1);
    for (size_t i = 0; i < initial + BATCH * APPENDS; ++i) values[i] = (int64_t)i;
    teal_column col = {values, NULL};
    teal_table *batch;
    teal_db *db;
    check(teal_table_create(col, col, initial, TEAL_DEFAULT_BLOCK_ROWS, &batch));
    check(teal_db_create(path, batch, TEAL_DEFAULT_BLOCK_ROWS, &db, NULL));
    teal_table_destroy(batch);
    teal_snapshot *pin, *current;
    check(teal_db_snapshot(db, &pin));
    uint64_t elapsed = 0;
    for (int i = 0; i < APPENDS; ++i) {
        size_t n = initial + (size_t)i * BATCH;
        col.values = values + n;
        check(teal_table_create(col, col, BATCH, TEAL_DEFAULT_BLOCK_ROWS, &batch));
        uint64_t start = now();
        check(teal_db_append(db, batch, NULL));
        elapsed += now() - start;
        teal_table_destroy(batch);
        check(teal_db_snapshot(db, &current));
        verify(current, n + BATCH);
        verify(pin, initial);
        teal_snapshot_release(current);
    }
    teal_snapshot_release(pin);
    teal_db_close(db);
    free(values);
    uint64_t start = now();
    check(teal_db_open(path, false, &db, NULL));
    uint64_t open_ns = now() - start;
    check(teal_db_snapshot(db, &current));
    verify(current, initial + BATCH * APPENDS);
    printf("%d,%zu,%d,%d,%zu,%" PRIu64 ",%" PRIu64 "\n", run, initial, APPENDS, BATCH,
           teal_snapshot_info(current).segments, elapsed, open_ns);
    teal_snapshot_release(current);
    teal_db_close(db);
    if (remove(path)) exit(1);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/growth-%ld.teal", argv[1], (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(path)) return 2;
    puts("trial,base_rows,appends,batch_rows,segments,append_total_ns,reopen_ns");
    const size_t sizes[] = {16384, 131072, 1048576};
    for (int i = 0; i < TRIALS; ++i)
        for (int j = 0; j < 3; ++j) trial(path, sizes[(i + j) % 3], i + 1);
    return 0;
}
