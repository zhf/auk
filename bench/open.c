/* Two small readers with identical storage, range and result handling. */
#define _POSIX_C_SOURCE 200809L
#include "teal.h"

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
    teal_db *db;
    teal_snapshot *snapshot;
    if (teal_db_open(argv[1], false, &db, NULL) || teal_db_snapshot(db, &snapshot)) return 1;
    const teal_table *t = teal_snapshot_table(snapshot);
    uint64_t opened = now();
    teal_result r;
#ifdef TEAL_DIRECT
    teal_range_plan plan;
    if (teal_prepare_range(t, TEAL_SUM_AMOUNT, &plan) ||
        teal_execute_range(&plan, bounds[0], bounds[1], true, &r)) return 1;
#else
    const char sql[] = "SELECT CAST(SUM(amount) AS BIGINT) FROM events "
                       "WHERE event_id >= ? AND event_id < ?";
    teal_statement *s;
    if (teal_prepare(t, sql, sizeof(sql) - 1, &s, NULL) ||
        teal_execute(s, bounds, 2, true, &r)) return 1;
    teal_release(s);
#endif
    uint64_t finished = now();
    teal_storage_info info = teal_snapshot_info(snapshot);
    if (info.recovered || info.tail_bytes || info.generation != 2 || r.is_null) return 1;
    printf("%" PRIu64 ",%" PRIu64 ",%zu,%zu,%zu,%zu,%" PRId64 "\n",
           opened - begin, finished - opened, info.rows, info.block_rows,
           r.rows_scanned, r.rows_matched, r.value);
    teal_snapshot_release(snapshot);
    teal_db_close(db);
    return 0;
}
