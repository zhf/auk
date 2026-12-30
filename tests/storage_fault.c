/* Built only into the recovery test executable. The parent either kills
 * this process while blocked on stdin or requests a simulated I/O failure. */
#include "teal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static const char *stage;
static bool stop;
static bool reached;

int teal_storage_fault(const char *point) {
    if (reached || strcmp(stage, point)) return 0;
    reached = true;
    if (stop) {
        puts("ready");
        fflush(stdout);
        (void)getchar();
    }
    errno = strstr(point, "sync") ? EIO : ENOSPC;
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    stop = !strcmp(argv[1], "stop");
    stage = argv[2];
    bool create = !strcmp(argv[3], "create");
    const int64_t ids[] = {2, 3, 4};
    const int64_t vals[] = {50, -8, 3};
    teal_table *batch;
    if (!strcmp(argv[3], "append-text")) {
        const teal_value words[] = {{.type=TEAL_TEXT, .as.text="東京"},
                                    {.is_null=true}, {.type=TEAL_TEXT, .as.text=""}};
        if (teal_table_create_typed((teal_column){ids, NULL}, words, TEAL_TEXT, 3, 2, &batch))
            return 3;
    } else if (teal_table_create((teal_column){ids, NULL}, (teal_column){vals, NULL},
                          3, 2, &batch) != TEAL_OK) return 3;
    teal_db *db = NULL;
    teal_snapshot *s = NULL;
    teal_status rc;
    if (create) {
        rc = teal_db_create(argv[4], batch, 2, &db, NULL);
    } else {
        rc = teal_db_open(argv[4], true, &db, NULL);
        if (!strcmp(stage, "segment_read")) {
            teal_table_destroy(batch);
            teal_db_close(db);
            return reached && rc == TEAL_IO && !db ? 0 : 11;
        }
        if (rc != TEAL_OK) return 4;
        if (teal_db_snapshot(db, &s) != TEAL_OK) return 5;
        uint64_t before = teal_snapshot_info(s).generation;
        teal_snapshot_release(s);
        rc = teal_db_append(db, batch, NULL);
        if (teal_db_snapshot(db, &s) != TEAL_OK) return 6;
        if (teal_snapshot_info(s).generation != before + (rc == TEAL_OK)) return 7;
        teal_snapshot_release(s);
        if (rc == TEAL_COMMIT_UNKNOWN && teal_db_append(db, batch, NULL) != TEAL_COMMIT_UNKNOWN)
            return 8;
    }
    if (rc == TEAL_OK) (void)teal_storage_fault("acknowledged");
    teal_db_close(db);
    teal_table_destroy(batch);
    if (!reached || stop) return 9;
    puts(teal_status_string(rc));
    return rc == TEAL_IO || rc == TEAL_COMMIT_UNKNOWN ? 0 : 10;
}
