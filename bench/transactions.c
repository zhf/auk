/* Resident allocation counts include pinned tables and optional indexes.
 * Run the same measurements with a fresh .aukdb path to include durable sync. */
#include "adapter.h"
#include <time.h>

static void check(bool ok) {
    if (!ok)
        abort();
}
static uint64_t now(void) {
    struct timespec t;
    check(!clock_gettime(CLOCK_MONOTONIC, &t));
    return UINT64_C(1000000000) * (uint64_t)t.tv_sec + (uint64_t)t.tv_nsec;
}
static int64_t first(duckdb_connection c, const char *sql) {
    duckdb_result r;
    check(!duckdb_query(c, sql, &r));
    check(duckdb_row_count(&r) == 1 && !duckdb_value_is_null(&r, 0, 0));
    int64_t n = duckdb_value_int64(&r, 0, 0);
    duckdb_destroy_result(&r);
    return n;
}
static void query(duckdb_connection c, const char *sql) {
    if (duckdb_query(c, sql, NULL)) {
        fprintf(stderr, "failed %s\n", sql);
        exit(1);
    }
}
int main(int argc, char **argv) {
    duckdb_database db = NULL;
    duckdb_connection writer = NULL, reader = NULL;
    check(!duckdb_open(argc > 1 ? argv[1] : NULL, &db));
    check(!duckdb_connect(db, &writer) && !duckdb_connect(db, &reader));
    const workspace *w = &dc_conn(writer)->db->memory;
    const char *sql[] = {"UPDATE t SET v=1-v WHERE i=7", "UPDATE t SET v=1-v",
                         "DELETE FROM t WHERE i=7", "DELETE FROM t WHERE i%2=1"};
    puts("storage,trial,statement,finish,write_ns,finish_ns,before_bytes,staged_bytes,held_bytes,"
         "released_bytes");
    for (int trial = 0; trial <= 5; ++trial) {
        for (int k = 0; k < 4; ++k) {
            for (int commit = 0; commit <= 1; ++commit) {
                query(writer, "CREATE TABLE t AS SELECT i,0::INTEGER AS v FROM range(65536) r(i)");
                query(reader, "BEGIN");
                check(first(reader, "SELECT COUNT(*) FROM t") == 65536);
                duckdb_prepared_statement p = NULL;
                check(!duckdb_prepare(writer, sql[k], &p));
                query(writer, "BEGIN");
                size_t before = w->used;
                uint64_t start = now();
                duckdb_result r;
                check(!duckdb_execute_prepared(p, &r));
                uint64_t ns = now() - start;
                size_t staged = w->used;
                int64_t changes = k == 1 ? 65536 : k == 3 ? 32768 : 1;
                check(duckdb_rows_changed(&r) == (uint64_t)changes);
                duckdb_destroy_result(&r);
                duckdb_destroy_prepare(&p);
                start = now();
                query(writer, commit ? "COMMIT" : "ROLLBACK");
                uint64_t finish = now() - start;
                size_t held = w->used;
                check(first(reader, "SELECT COUNT(*) FROM t WHERE v=0") == 65536);
                check(first(writer, "SELECT COUNT(*) FROM t WHERE v=0") == 65536 - commit * changes);
                query(reader, "ROLLBACK");
                if (trial)
                    printf("%s,%d,%s,%s,%" PRIu64 ",%" PRIu64 ",%zu,%zu,%zu,%zu\n",
                           argc > 1 ? "disk" : "memory", trial,
                           k == 0   ? "update_one"
                           : k == 1 ? "update_all"
                           : k == 2 ? "delete_one"
                                    : "delete_half",
                           commit ? "commit" : "rollback", ns, finish, before, staged, held, w->used);
                query(writer, "DROP TABLE t");
                check(!w->used);
            }
        }
    }
    duckdb_disconnect(&writer);
    duckdb_disconnect(&reader);
    duckdb_close(&db);
    return 0;
}
