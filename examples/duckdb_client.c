/* This client uses only the public DuckDB C header. */
#include <duckdb.h>
#include <inttypes.h>
#include <stdio.h>

int main(void) {
    duckdb_database db = NULL;
    duckdb_connection con = NULL;
    duckdb_prepared_statement stmt = NULL;
    duckdb_result rows = {0};
    int status = 1;
    if (duckdb_open(NULL, &db) || duckdb_connect(db, &con))
        goto done;
    if (duckdb_query(con, "CREATE TABLE orders(city VARCHAR, units INTEGER)", &rows))
        goto done;
    duckdb_destroy_result(&rows);
    if (duckdb_query(con, "INSERT INTO orders VALUES ('Tokyo', 3), ('Paris', 5), ('Tokyo', 7)", &rows))
        goto done;
    duckdb_destroy_result(&rows);
    const char *sql = "SELECT city, SUM(units)::BIGINT AS total FROM orders "
                      "WHERE units >= ? GROUP BY city ORDER BY city";
    if (duckdb_prepare(con, sql, &stmt))
        goto done;
    for (int cutoff = 1; cutoff <= 6; cutoff += 5) {
        if (duckdb_bind_int32(stmt, 1, cutoff) || duckdb_execute_prepared(stmt, &rows))
            goto done;
        for (idx_t i = 0; i < duckdb_row_count(&rows); ++i) {
            char *city = duckdb_value_varchar(&rows, 0, i);
            if (!city)
                goto done;
            printf("%d %s %" PRId64 "\n", cutoff, city, duckdb_value_int64(&rows, 1, i));
            duckdb_free(city);
        }
        duckdb_destroy_result(&rows);
    }
    status = 0;
done:
    if (status) {
        const char *error = duckdb_result_error(&rows);
        if (!error && stmt)
            error = duckdb_prepare_error(stmt);
        fprintf(stderr, "%s\n", error ? error : "could not execute query");
    }
    duckdb_destroy_result(&rows);
    duckdb_destroy_prepare(&stmt);
    duckdb_disconnect(&con);
    duckdb_close(&db);
    return status;
}
