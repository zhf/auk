/* Two small readers with identical storage, range and result handling. */
#define _POSIX_C_SOURCE 200809L
#include "auk.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint64_t now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) exit(1);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    int64_t bounds[] = {523000, 527096};
    uint64_t begin = now();
    auk_db *db;
    auk_snapshot *snapshot;
    if (auk_db_open(argv[1], false, &db, NULL) || auk_db_snapshot(db, &snapshot)) return 1;
    const auk_table *t = auk_snapshot_table(snapshot);
    uint64_t opened = now();
    auk_result r;
#ifdef AUK_DIRECT
    auk_range_plan plan;
    if (auk_prepare_range(t, AUK_SUM_AMOUNT, &plan) ||
        auk_execute_range(&plan, bounds[0], bounds[1], true, &r)) return 1;
#else
    const char sql[] = "SELECT CAST(SUM(amount) AS BIGINT) FROM events "
                       "WHERE event_id >= ? AND event_id < ?";
    auk_statement *s;
    if (auk_prepare(t, sql, sizeof(sql) - 1, &s, NULL) ||
        auk_execute(s, bounds, 2, true, &r)) return 1;
    auk_release(s);
#endif
    uint64_t finished = now();
    auk_storage_info info = auk_snapshot_info(snapshot);
    if (info.recovered || info.tail_bytes || info.generation != 2 || r.is_null) return 1;
    printf("%" PRIu64 ",%" PRIu64 ",%zu,%zu,%zu,%zu,%" PRId64 "\n",
           opened - begin, finished - opened, info.rows, info.block_rows,
           r.rows_scanned, r.rows_matched, r.value);
    auk_snapshot_release(snapshot);
    auk_db_close(db);
    return 0;
}
