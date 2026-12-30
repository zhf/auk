/* A row Appender and an aggregate query using only DuckDB's public C API. */
#include <duckdb.h>
#include <inttypes.h>
#include <stdio.h>

int main(void) {
    duckdb_database db = NULL;
    duckdb_connection conn = NULL;
    duckdb_appender writer = NULL;
    duckdb_result result = {0};
    int status = 1;
    if (duckdb_open(NULL, &db) || duckdb_connect(db, &conn) ||
        duckdb_query(conn, "CREATE TABLE readings(sensor VARCHAR, value INTEGER)", NULL) ||
        duckdb_appender_create(conn, NULL, "readings", &writer))
        goto done;
    for (int32_t i = 1; i <= 4; i++) {
        if (duckdb_appender_begin_row(writer) ||
            duckdb_append_varchar(writer, i % 2 ? "east" : "west") ||
            (i == 2 ? duckdb_append_null(writer) : duckdb_append_int32(writer, i)) ||
            duckdb_appender_end_row(writer))
            goto done;
    }
    if (duckdb_appender_close(writer) || duckdb_appender_destroy(&writer))
        goto done;
    if (duckdb_query(conn, "SELECT COUNT(*), COUNT(value) FILTER (WHERE sensor='west'), "
                           "SUM(value)::BIGINT FROM readings", &result))
        goto done;
    printf("rows=%" PRId64 " west_values=%" PRId64 " sum=%" PRId64 "\n",
           duckdb_value_int64(&result, 0, 0), duckdb_value_int64(&result, 1, 0),
           duckdb_value_int64(&result, 2, 0));
    status = 0;
done:
    if (writer) {
        const char *message = duckdb_appender_error(writer);
        if (message)
            fprintf(stderr, "%s\n", message);
        duckdb_appender_clear(writer);
        duckdb_appender_destroy(&writer);
    }
    duckdb_destroy_result(&result);
    duckdb_disconnect(&conn);
    duckdb_close(&db);
    return status;
}
