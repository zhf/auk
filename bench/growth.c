/* Repeated small, unaligned appends with a pinned reader at the original
 * generation. Verify both snapshots independently after each durable write. */
#define _POSIX_C_SOURCE 200809L
#include "auk.h"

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

static void check(auk_status rc) {
    if (rc == AUK_OK) return;
    fprintf(stderr, "growth benchmark failed: %s\n", auk_status_string(rc));
    exit(1);
}

static void verify(auk_snapshot *s, size_t rows) {
    auk_range_plan plan;
    auk_result r;
    check(auk_prepare_range(auk_snapshot_table(s), AUK_SUM_AMOUNT, &plan));
    check(auk_execute_range(&plan, 0, INT64_MAX, true, &r));
    int64_t expected = (int64_t)rows * (int64_t)(rows - 1) / 2;
    if (auk_snapshot_info(s).rows != rows || r.rows_matched != rows ||
        r.is_null || r.value != expected) {
        fputs("incorrect pinned or current result\n", stderr);
        exit(1);
    }
}

static void trial(const char *path, size_t initial, int run) {
    int64_t *values = malloc((initial + BATCH * APPENDS) * sizeof(*values));
    if (!values) exit(1);
    for (size_t i = 0; i < initial + BATCH * APPENDS; ++i) values[i] = (int64_t)i;
    auk_column col = {values, NULL};
    auk_table *batch;
    auk_db *db;
    check(auk_table_create(col, col, initial, AUK_DEFAULT_BLOCK_ROWS, &batch));
    check(auk_db_create(path, batch, AUK_DEFAULT_BLOCK_ROWS, &db, NULL));
    auk_table_destroy(batch);
    auk_snapshot *pin, *current;
    check(auk_db_snapshot(db, &pin));
    uint64_t elapsed = 0;
    for (int i = 0; i < APPENDS; ++i) {
        size_t n = initial + (size_t)i * BATCH;
        col.values = values + n;
        check(auk_table_create(col, col, BATCH, AUK_DEFAULT_BLOCK_ROWS, &batch));
        uint64_t start = now();
        check(auk_db_append(db, batch, NULL));
        elapsed += now() - start;
        auk_table_destroy(batch);
        check(auk_db_snapshot(db, &current));
        verify(current, n + BATCH);
        verify(pin, initial);
        auk_snapshot_release(current);
    }
    auk_snapshot_release(pin);
    auk_db_close(db);
    free(values);
    uint64_t start = now();
    check(auk_db_open(path, false, &db, NULL));
    uint64_t open_ns = now() - start;
    check(auk_db_snapshot(db, &current));
    verify(current, initial + BATCH * APPENDS);
    printf("%d,%zu,%d,%d,%zu,%" PRIu64 ",%" PRIu64 "\n", run, initial, APPENDS, BATCH,
           auk_snapshot_info(current).segments, elapsed, open_ns);
    auk_snapshot_release(current);
    auk_db_close(db);
    if (remove(path)) exit(1);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/growth-%ld.auk", argv[1], (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(path)) return 2;
    puts("trial,base_rows,appends,batch_rows,segments,append_total_ns,reopen_ns");
    const size_t sizes[] = {16384, 131072, 1048576};
    for (int i = 0; i < TRIALS; ++i)
        for (int j = 0; j < 3; ++j) trial(path, sizes[(i + j) % 3], i + 1);
    return 0;
}
