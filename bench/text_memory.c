/* The adapter's resident allocation counter excludes the query workspace,
 * result data, per-table metadata and system allocator overhead. */
#include "adapter.h"

static void check(bool ok) {
    if (!ok) {
        fprintf(stderr, "text storage measurement failed\n");
        exit(1);
    }
}

static void measure(int labels) {
    duckdb_database database = NULL;
    duckdb_connection connection = NULL;
    duckdb_prepared_statement stmt = NULL;
    check(!duckdb_open(NULL, &database));
    check(!duckdb_connect(database, &connection));
    dc_database *db = dc_conn(connection)->db;
    check(!duckdb_query(connection, "CREATE TABLE labels(s VARCHAR)", NULL));
    check(!duckdb_prepare(connection, "INSERT INTO labels VALUES (?)", &stmt));
    for (int i = 0; i < 65536; i++) {
        char word[32];
        int n = snprintf(word, sizeof(word), "label-%05d-warehouse", i % labels);
        check(n == 21);
        check(!duckdb_bind_varchar(stmt, 1, word));
        check(!duckdb_execute_prepared(stmt, NULL));
        if (!i || i == 127 || i == 65535)
            printf("%d,%d,%zu\n", i + 1, i < labels ? i + 1 : labels, db->memory.used);
    }
    duckdb_destroy_prepare(&stmt);
    duckdb_result r;
    check(!duckdb_query(connection, "SELECT COUNT(*),COUNT(DISTINCT s) FROM labels", &r));
    check(duckdb_value_int64(&r, 0, 0) == 65536 && duckdb_value_int64(&r, 1, 0) == labels);
    duckdb_destroy_result(&r);
    check(!duckdb_query(connection, "DROP TABLE labels", NULL));
    check(!db->memory.used);
    duckdb_disconnect(&connection);
    duckdb_close(&database);
}

int main(void) {
    puts("rows,distinct_labels,resident_bytes");
    measure(1);
    measure(128);
    measure(65536);
    return 0;
}
