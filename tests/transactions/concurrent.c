#include "adapter.h"
#include <sched.h>

typedef struct {
    duckdb_database db;
    atomic_uint ready;
    unsigned rounds;
} job;
static void require(bool ok) {
    if (!ok)
        abort();
}
static void execute(duckdb_connection c, const char *sql) {
    require(duckdb_query(c, sql, NULL) == DuckDBSuccess);
}
static int64_t read_pair(duckdb_connection c) {
    duckdb_result r;
    require(duckdb_query(c, "SELECT a.i,b.j FROM a CROSS JOIN b", &r) == DuckDBSuccess);
    require(duckdb_row_count(&r) == 1 && duckdb_column_count(&r) == 2);
    int64_t value = duckdb_value_int64(&r, 0, 0);
    require(value == duckdb_value_int64(&r, 1, 0));
    duckdb_destroy_result(&r);
    return value;
}
static void *reader(void *ctx) {
    job *j = ctx;
    duckdb_connection c = NULL;
    require(!duckdb_connect(j->db, &c));
    atomic_fetch_add(&j->ready, 1);
    for (unsigned i = 0; i < j->rounds; ++i) {
        execute(c, "BEGIN");
        int64_t before = read_pair(c);
        sched_yield();
        require(read_pair(c) == before);
        execute(c, "COMMIT");
    }
    duckdb_disconnect(&c);
    return NULL;
}

int main(void) {
    enum { READERS = 4 };
    job j = {.rounds = 150};
    atomic_init(&j.ready, 0);
    duckdb_connection c = NULL;
    require(!duckdb_open(NULL, &j.db) && !duckdb_connect(j.db, &c));
    execute(c, "CREATE TABLE a AS SELECT 0 AS i");
    execute(c, "CREATE TABLE b AS SELECT 0 AS j");
    pthread_t threads[READERS];
    for (int i = 0; i < READERS; ++i)
        require(!pthread_create(threads + i, NULL, reader, &j));
    while (atomic_load(&j.ready) != READERS)
        sched_yield();
    for (unsigned i = 0; i < j.rounds; ++i) {
        execute(c, "BEGIN");
        execute(c, "UPDATE a SET i=i+1");
        sched_yield();
        execute(c, "UPDATE b SET j=j+1");
        execute(c, i % 3 ? "COMMIT" : "ROLLBACK");
    }
    for (int i = 0; i < READERS; ++i)
        require(!pthread_join(threads[i], NULL));
    require(read_pair(c) == 100);
    execute(c, "DROP TABLE a");
    execute(c, "DROP TABLE b");
    require(!dc_conn(c)->db->memory.used);
    duckdb_disconnect(&c);
    duckdb_close(&j.db);
    puts("Concurrent snapshots and atomic publication passed");
    return 0;
}
