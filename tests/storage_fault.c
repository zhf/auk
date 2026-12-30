/* Built only into the recovery test executable. The parent either kills
 * this process while blocked on stdin or requests a simulated I/O failure. */
#include "auk.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static const char *stage;
static bool stop;
static bool reached;

int auk_storage_fault(const char *point) {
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
    auk_table *batch;
    if (!strcmp(argv[3], "append-text")) {
        const auk_value words[] = {{.type=AUK_TEXT, .as.text="東京"},
                                    {.is_null=true}, {.type=AUK_TEXT, .as.text=""}};
        if (auk_table_create_typed((auk_column){ids, NULL}, words, AUK_TEXT, 3, 2, &batch))
            return 3;
    } else if (auk_table_create((auk_column){ids, NULL}, (auk_column){vals, NULL},
                          3, 2, &batch) != AUK_OK) return 3;
    auk_db *db = NULL;
    auk_snapshot *s = NULL;
    auk_status rc;
    if (create) {
        rc = auk_db_create(argv[4], batch, 2, &db, NULL);
    } else {
        rc = auk_db_open(argv[4], true, &db, NULL);
        if (!strcmp(stage, "segment_read")) {
            auk_table_destroy(batch);
            auk_db_close(db);
            return reached && rc == AUK_IO && !db ? 0 : 11;
        }
        if (rc != AUK_OK) return 4;
        if (auk_db_snapshot(db, &s) != AUK_OK) return 5;
        uint64_t before = auk_snapshot_info(s).generation;
        auk_snapshot_release(s);
        rc = auk_db_append(db, batch, NULL);
        if (auk_db_snapshot(db, &s) != AUK_OK) return 6;
        if (auk_snapshot_info(s).generation != before + (rc == AUK_OK)) return 7;
        auk_snapshot_release(s);
        if (rc == AUK_COMMIT_UNKNOWN && auk_db_append(db, batch, NULL) != AUK_COMMIT_UNKNOWN)
            return 8;
    }
    if (rc == AUK_OK) (void)auk_storage_fault("acknowledged");
    auk_db_close(db);
    auk_table_destroy(batch);
    if (!reached || stop) return 9;
    puts(auk_status_string(rc));
    return rc == AUK_IO || rc == AUK_COMMIT_UNKNOWN ? 0 : 10;
}
