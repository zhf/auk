#include "adapter.h"

static unsigned checks;
#define CHECK(expr)                                                                                    \
    do {                                                                                               \
        ++checks;                                                                                      \
        if (!(expr)) {                                                                                 \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);                                 \
            exit(1);                                                                                   \
        }                                                                                              \
    } while (0)

static void run(duckdb_connection c, const char *sql) {
    duckdb_result r;
    if (duckdb_query(c, sql, &r)) {
        fprintf(stderr, "failed %s: %s\n", sql, duckdb_result_error(&r));
        exit(1);
    }
    duckdb_destroy_result(&r);
}

static int64_t value(duckdb_connection c, const char *sql) {
    duckdb_result r;
    CHECK(!duckdb_query(c, sql, &r));
    CHECK(duckdb_row_count(&r) == 1 && !duckdb_value_is_null(&r, 0, 0));
    int64_t n = duckdb_value_int64(&r, 0, 0);
    duckdb_destroy_result(&r);
    return n;
}

static void staged(duckdb_connection a, duckdb_connection b) {
    run(a, "CREATE TABLE events(k INTEGER)");
    run(a, "BEGIN");
    duckdb_appender h = NULL;
    CHECK(!duckdb_appender_create(a, NULL, "events", &h));
    CHECK(!duckdb_append_int32(h, 1) && !duckdb_appender_end_row(h));
    CHECK(!duckdb_appender_flush(h));
    CHECK(value(a, "SELECT COUNT(*) FROM events") == 1);
    CHECK(value(b, "SELECT COUNT(*) FROM events") == 0);
    CHECK(!duckdb_append_int32(h, 2) && !duckdb_appender_end_row(h));
    run(a, "ROLLBACK");
    CHECK(duckdb_appender_destroy(&h));
    CHECK(value(b, "SELECT COUNT(*) FROM events") == 0);
    run(a, "BEGIN");
    CHECK(!duckdb_appender_create(a, NULL, "events", &h));
    CHECK(!duckdb_append_int32(h, 3) && !duckdb_appender_end_row(h));
    CHECK(!duckdb_appender_destroy(&h));
    run(a, "COMMIT");
    CHECK(value(b, "SELECT SUM(k) FROM events") == 3);
}

static void prepared(duckdb_connection a, duckdb_connection b) {
    run(a, "CREATE TABLE t AS SELECT i::INTEGER AS id, i AS n FROM range(18000) r(i)");
    duckdb_prepared_statement p = NULL;
    CHECK(!duckdb_prepare(a, "UPDATE t SET n=n+$x WHERE id=$id RETURNING n,n+$x AS total", &p));
    CHECK(duckdb_nparams(p) == 2);
    CHECK(duckdb_prepared_statement_column_count(p) == 2);
    CHECK(duckdb_prepared_statement_column_type(p, 0) == DUCKDB_TYPE_BIGINT);
    duckdb_result r;
    for (int i = 0; i < 4; ++i) {
        run(a, "BEGIN");
        CHECK(!duckdb_bind_int64(p, 1, 42));
        CHECK(!duckdb_bind_int32(p, 2, i + 16382));
        CHECK(!duckdb_execute_prepared(p, &r));
        CHECK(duckdb_row_count(&r) == 1 && duckdb_value_int64(&r, 1, 0) == i + 16382 + 84);
        CHECK(duckdb_rows_changed(&r) == 0);
        run(a, i % 2 ? "COMMIT" : "ROLLBACK");
        CHECK(duckdb_value_int64(&r, 0, 0) == i + 16382 + 42);
        duckdb_destroy_result(&r);
    }
    CHECK(value(b, "SELECT SUM(n-id) FROM t") == 84);
    run(b, "BEGIN");
    CHECK(value(b, "SELECT COUNT(*) FROM t WHERE id>=16382 AND id<16386") == 4);
    run(a, "UPDATE t SET id=id+18000 WHERE id>=16382 AND id<16386");
    CHECK(value(a, "SELECT COUNT(*) FROM t WHERE id>=16382 AND id<16386") == 0);
    CHECK(value(b, "SELECT COUNT(*) FROM t WHERE id>=16382 AND id<16386") == 4);
    CHECK(duckdb_query(b, "DELETE FROM t WHERE id=16382", &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_TRANSACTION);
    duckdb_destroy_result(&r);
    run(b, "ROLLBACK");
    duckdb_destroy_prepare(&p);
    CHECK(!duckdb_prepare(a, "DELETE FROM t WHERE id=? RETURNING n", &p));
    CHECK(!duckdb_bind_int32(p, 1, 34383));
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(duckdb_row_count(&r) == 1 && duckdb_value_int64(&r, 0, 0) == 16425);
    duckdb_destroy_result(&r);
    run(b, "DROP TABLE t");
    run(b, "CREATE TABLE t(k INTEGER)");
    CHECK(duckdb_execute_prepared(p, &r));
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
}

static void atomicity(duckdb_connection c) {
    run(c, "CREATE TABLE limits(i BIGINT, s VARCHAR)");
    run(c, "INSERT INTO limits VALUES (1,'before'),(9223372036854775807,'last')");
    duckdb_result r;
    CHECK(duckdb_query(c, "UPDATE limits SET i=i+1,s='after' RETURNING *", &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_OUT_OF_RANGE);
    duckdb_destroy_result(&r);
    CHECK(value(c, "SELECT COUNT(*) FROM limits WHERE i=1 AND s='before'") == 1);
    dc_database *db = dc_conn(c)->db;
    size_t before = db->memory.used, max = db->memory.max;
    run(c, "BEGIN");
    db->memory.max = before;
    CHECK(duckdb_query(c, "UPDATE limits SET s='budget'", &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_OUT_OF_MEMORY);
    duckdb_destroy_result(&r);
    db->memory.max = max;
    run(c, "ROLLBACK");
    CHECK(db->memory.used == before);
    CHECK(value(c, "SELECT COUNT(*) FROM limits WHERE s='budget'") == 0);
    run(c, "DROP TABLE limits");
    run(c, "DROP TABLE events");
    run(c, "DROP TABLE t");
    CHECK(!db->memory.used);
}

int main(void) {
    duckdb_database db = NULL;
    duckdb_connection a = NULL, b = NULL;
    CHECK(!duckdb_open(NULL, &db));
    CHECK(!duckdb_connect(db, &a) && !duckdb_connect(db, &b));
    staged(a, b);
    prepared(a, b);
    run(a, "BEGIN");
    run(a, "DELETE FROM events");
    run(a, "DROP TABLE t");
    duckdb_disconnect(&a);
    CHECK(value(b, "SELECT SUM(k) FROM events") == 3);
    atomicity(b);
    duckdb_disconnect(&b);
    duckdb_close(&db);
    printf("Session and mutation checks passed (%u assertions)\n", checks);
    return 0;
}
