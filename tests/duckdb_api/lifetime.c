/* Additional Auk-specific lifetime, error and concurrency checks. */
#include <auk_duckdb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        ++checks;                                                                                       \
        if (!(x)) {                                                                                     \
            fprintf(stderr, "lifetime.c:%d %s\n", __LINE__, #x);                                        \
            exit(1);                                                                                    \
        }                                                                                               \
    } while (0)
#define OK(x) CHECK((x) == DuckDBSuccess)
#define ERR(x) CHECK((x) == DuckDBError)

static void strings(duckdb_connection conn) {
    duckdb_prepared_statement p = NULL;
    duckdb_result a, b;
    OK(duckdb_prepare(conn, "SELECT ? AS value", &p));
    CHECK(duckdb_param_type(p, 1) == DUCKDB_TYPE_INVALID);
    OK(duckdb_bind_varchar(p, 1, "string that survives"));
    OK(duckdb_execute_prepared(p, &a));
    OK(duckdb_bind_int64(p, 1, INT64_MIN));
    OK(duckdb_execute_prepared(p, &b));
    CHECK(duckdb_column_type(&b, 0) == DUCKDB_TYPE_BIGINT);
    CHECK(duckdb_value_int64(&b, 0, 0) == INT64_MIN);
    char *n = duckdb_value_varchar(&b, 0, 0);
    CHECK(n && !strcmp(n, "-9223372036854775808"));
    duckdb_free(n);
    duckdb_destroy_result(&b);
    CHECK(duckdb_column_type(&a, 0) == DUCKDB_TYPE_VARCHAR);
    duckdb_string str = duckdb_value_string(&a, 0, 0);
    CHECK(str.size == 20 && !memcmp(str.data, "string that survives", 20));
    CHECK(!strcmp(duckdb_value_varchar_internal(&a, 0, 0), str.data));
    duckdb_destroy_result(&a);
    CHECK(!strcmp(str.data, "string that survives"));
    duckdb_free(str.data);
    ERR(duckdb_bind_varchar_length(p, 1, "a\0b", 3));
    ERR(duckdb_bind_varchar_length(p, 1, "\xff", 1));
    ERR(duckdb_bind_varchar_length(p, 1, "", UINT64_MAX));
    OK(duckdb_bind_varchar_length(p, 1, "", 0));
    OK(duckdb_execute_prepared(p, &a));
    CHECK(!duckdb_value_is_null(&a, 0, 0));
    CHECK(*duckdb_value_varchar_internal(&a, 0, 0) == 0);
    duckdb_destroy_result(&a);
    OK(duckdb_bind_null(p, 1));
    OK(duckdb_execute_prepared(p, &a));
    CHECK(duckdb_value_is_null(&a, 0, 0) && duckdb_column_type(&a, 0) == DUCKDB_TYPE_SQLNULL);
    duckdb_destroy_result(&a);
    OK(duckdb_bind_uint64(p, 1, UINT64_MAX));
    OK(duckdb_execute_prepared(p, &a));
    CHECK(duckdb_value_uint64(&a, 0, 0) == UINT64_MAX);
    CHECK(duckdb_value_int64(&a, 0, 0) == 0);
    duckdb_destroy_result(&a);
    duckdb_destroy_prepare(&p);
    duckdb_destroy_prepare(&p);
    OK(duckdb_prepare(conn, "SELECT $v::VARCHAR AS v", &p));
    ERR(duckdb_bind_parameter_index(p, NULL, "v"));
    OK(duckdb_bind_varchar(p, 1, "'); DROP TABLE things; --"));
    OK(duckdb_execute_prepared(p, &a));
    duckdb_destroy_prepare(&p);
    CHECK(!strcmp(duckdb_value_varchar_internal(&a, 0, 0), "'); DROP TABLE things; --"));
    duckdb_destroy_result(&a);
}

/* Fail after several dictionary pages and a partially populated block.
 * Roll back only the incoming chunk, then publish and reuse the Appender. */
static void staged_columns(duckdb_connection a, duckdb_connection b) {
    OK(duckdb_query(a, "CREATE TABLE staged(i INTEGER, label VARCHAR)", NULL));
    duckdb_appender app;
    OK(duckdb_appender_create(a, NULL, "staged", &app));
    duckdb_logical_type types[] = {duckdb_appender_column_type(app, 0),
                                   duckdb_appender_column_type(app, 1)};
    duckdb_data_chunk batch = duckdb_create_data_chunk(types, 2);
    CHECK(batch);
    duckdb_destroy_logical_type(types);
    duckdb_destroy_logical_type(types + 1);
    duckdb_vector ints = duckdb_data_chunk_get_vector(batch, 0);
    duckdb_vector texts = duckdb_data_chunk_get_vector(batch, 1);
    int32_t *data = duckdb_vector_get_data(ints);
    duckdb_string_t *labels = duckdb_vector_get_data(texts);
    OK(duckdb_append_int32(app, -1));
    OK(duckdb_append_varchar(app, "seed"));
    OK(duckdb_appender_end_row(app));
    for (int i = 0; i < 601; i++) {
        data[i] = i;
        char label[64];
        snprintf(label, sizeof(label), "length-aware-%04d", i);
        duckdb_vector_assign_string_element(texts, i, label);
    }
    duckdb_data_chunk_set_size(batch, 601);
    duckdb_vector_assign_string_element(texts, 600, "bad");
    labels[600].value.inlined.inlined[1] = (char)0xff;
    ERR(duckdb_append_data_chunk(app, batch));
    duckdb_vector_assign_string_element(texts, 600, "last");
    duckdb_validity_set_row_invalid(duckdb_vector_get_validity(ints), 7);
    OK(duckdb_append_data_chunk(app, batch));
    duckdb_data_chunk_reset(batch);
    duckdb_result r;
    OK(duckdb_query(b, "SELECT COUNT(*) FROM staged", &r));
    CHECK(duckdb_value_int64(&r, 0, 0) == 0);
    duckdb_destroy_result(&r);
    OK(duckdb_appender_flush(app));
    data = duckdb_vector_get_data(ints);
    data[0] = 601;
    duckdb_vector_assign_string_element(texts, 0, "short");
    duckdb_data_chunk_set_size(batch, 1);
    OK(duckdb_append_data_chunk(app, batch));
    duckdb_destroy_data_chunk(&batch);
    OK(duckdb_appender_destroy(&app));
    OK(duckdb_query(b, "SELECT COUNT(*),COUNT(i),COUNT(DISTINCT label),SUM(i) FROM staged", &r));
    CHECK(duckdb_value_int64(&r, 0, 0) == 603 && duckdb_value_int64(&r, 1, 0) == 602);
    CHECK(duckdb_value_int64(&r, 2, 0) == 603 && duckdb_value_int64(&r, 3, 0) == 601 * 602 / 2 - 8);
    duckdb_destroy_result(&r);
    /* Changing the active columns after a full row must clear omitted
     * fields. Exercise both inline storage and a heap-backed value. */
    OK(duckdb_appender_create(a, NULL, "staged", &app));
    OK(duckdb_append_int32(app, 602));
    OK(duckdb_append_varchar(app, "short"));
    OK(duckdb_appender_end_row(app));
    OK(duckdb_appender_add_column(app, "i"));
    OK(duckdb_append_int32(app, 603));
    OK(duckdb_appender_end_row(app));
    OK(duckdb_appender_clear_columns(app));
    ERR(duckdb_append_int64(app, INT64_MAX));
    OK(duckdb_append_int32(app, 604));
    OK(duckdb_append_varchar(app,
                             "a value that is longer than the inline row buffer and must be released"));
    OK(duckdb_appender_end_row(app));
    OK(duckdb_appender_destroy(&app));
    OK(duckdb_query(b, "SELECT label FROM staged WHERE i>=602 ORDER BY i", &r));
    CHECK(duckdb_row_count(&r) == 3 && duckdb_value_is_null(&r, 0, 1));
    CHECK(!strcmp(duckdb_value_varchar_internal(&r, 0, 0), "short") &&
          strlen(duckdb_value_varchar_internal(&r, 0, 2)) > 48);
    duckdb_destroy_result(&r);
    OK(duckdb_query(a, "DROP TABLE staged", NULL));
}

static void isolation(duckdb_connection a, duckdb_connection b) {
    duckdb_result r;
    OK(duckdb_query(a, "CREATE TABLE things(i INTEGER, amount DECIMAL(7,2), name VARCHAR)", NULL));
    OK(duckdb_query(a, "INSERT INTO things (name,i) VALUES ('old', 1)", &r));
    CHECK(duckdb_rows_changed(&r) == 1 && duckdb_value_int64(&r, 0, 0) == 1);
    CHECK(duckdb_result_statement_type(r) == DUCKDB_STATEMENT_TYPE_INSERT);
    duckdb_destroy_result(&r);
    ERR(duckdb_query(b, "INSERT INTO things VALUES (2,1.25,'ok'),(2147483648,2.25,'bad')", &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_CONVERSION);
    duckdb_destroy_result(&r);
    OK(duckdb_query(a, "SELECT i,amount,name FROM things", &r));
    CHECK(duckdb_row_count(&r) == 1 && duckdb_value_int64(&r, 0, 0) == 1);
    CHECK(duckdb_value_is_null(&r, 1, 0));
    duckdb_destroy_result(&r);
    OK(duckdb_query(a, "INSERT INTO things VALUES (2,1.25,'new'),(3,2.25,'!!!')", &r));
    CHECK(duckdb_rows_changed(&r) == 2);
    duckdb_destroy_result(&r);
    duckdb_prepared_statement p;
    OK(duckdb_prepare(b, "SELECT i, name FROM things ORDER BY i", &p));
    OK(duckdb_execute_prepared(p, &r));
    CHECK(duckdb_row_count(&r) == 3);
    OK(duckdb_query(b, "CREATE TABLE more AS SELECT * FROM things", NULL));
    OK(duckdb_query(a, "DROP TABLE things", NULL));
    CHECK(duckdb_value_int64(&r, 0, 1) == 2 && !strcmp(duckdb_value_varchar_internal(&r, 1, 1), "new"));
    duckdb_destroy_result(&r);
    ERR(duckdb_execute_prepared(p, &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_CATALOG);
    duckdb_destroy_result(&r);
    OK(duckdb_query(a, "CREATE TABLE things AS SELECT * FROM more", NULL));
    OK(duckdb_execute_prepared(p, &r));
    CHECK(duckdb_row_count(&r) == 3);
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
    OK(duckdb_query(b, "INSERT INTO more SELECT * FROM things", NULL));
    OK(duckdb_query(b, "SELECT SUM(amount) AS price FROM more", &r));
    CHECK(duckdb_value_double(&r, 0, 0) == 7.0);
    duckdb_destroy_result(&r);
    ERR(duckdb_query(a, "DROP TABLE more; DROP TABLE things", &r));
    duckdb_destroy_result(&r);
    OK(duckdb_query(b, "SELECT COUNT(*) FROM more", &r));
    CHECK(duckdb_value_int64(&r, 0, 0) == 6);
    duckdb_destroy_result(&r);
    OK(duckdb_query(a, "DROP TABLE IF EXISTS more", NULL));
    OK(duckdb_query(a, "DROP TABLE IF EXISTS more", NULL));
}

typedef struct {
    duckdb_connection connection;
    int id;
    bool success;
} worker;

static void *reader(void *arg) {
    worker *w = arg;
    duckdb_prepared_statement p = NULL;
    if (duckdb_prepare(w->connection, "SELECT SUM(i)::BIGINT AS n FROM things WHERE i>=?", &p)) {
        duckdb_destroy_prepare(&p);
        return NULL;
    }
    for (int n = 0; n < 100; n++) {
        int v = (w->id + n) % 3 + 1;
        duckdb_result r = {0};
        bool ok = !duckdb_bind_int32(p, 1, v) && !duckdb_execute_prepared(p, &r) &&
                  duckdb_value_int64(&r, 0, 0) == 6 - (v - 1) * v / 2;
        duckdb_destroy_result(&r);
        if (!ok) {
            duckdb_destroy_prepare(&p);
            return NULL;
        }
    }
    duckdb_destroy_prepare(&p);
    w->success = true;
    return NULL;
}

static void threads(duckdb_database db) {
    pthread_t t[8];
    worker w[8] = {0};
    for (int i = 0; i < 8; i++) {
        OK(duckdb_connect(db, &w[i].connection));
        w[i].id = i;
        CHECK(!pthread_create(t + i, NULL, reader, w + i));
    }
    for (int i = 0; i < 8; i++) {
        CHECK(!pthread_join(t[i], NULL));
        CHECK(w[i].success);
        duckdb_disconnect(&w[i].connection);
    }
}

static void files(duckdb_connection c) {
    char *error = NULL;
    OK(auk_duckdb_register_file(c, "sales", "examples/sales.csv",
                                 "bigint,bigint,date,decimal(12,2),bigint", &error));
    CHECK(!error);
    ERR(auk_duckdb_register_file(c, "sales", "examples/sales.csv",
                                  "bigint,bigint,date,decimal(12,2),bigint", &error));
    CHECK(error && *error);
    duckdb_free(error);
    duckdb_result r;
    OK(duckdb_query(c, "SELECT sum(price*units) AS total FROM sales WHERE placed>=DATE '2026-01-01'",
                    &r));
    CHECK(duckdb_value_decimal(&r, 0, 0).value.lower == 8948);
    duckdb_destroy_result(&r);
    ERR(duckdb_query(c, "DROP TABLE sales", &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_PERMISSION);
    duckdb_destroy_result(&r);
    ERR(duckdb_query(c, "INSERT INTO sales VALUES (1,1,NULL,1,1)", &r));
    duckdb_destroy_result(&r);
}

static void options(void) {
    duckdb_config config = NULL;
    OK(duckdb_create_config(&config));
    CHECK(duckdb_config_count() >= 1);
    const char *name = NULL;
    OK(duckdb_get_config_flag(0, &name, NULL));
    CHECK(name && *name);
    ERR(duckdb_set_config(config, "threads", "4"));
    ERR(duckdb_set_config(config, "unknown", "true"));
    ERR(duckdb_set_config(config, "memory_limit", "99999999999999999999GB"));
    OK(duckdb_set_config(config, "memory_limit", "4KiB"));
    OK(duckdb_set_config(config, "default_null_order", "nulls_first"));
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    OK(duckdb_open_ext(":memory:", &db, config, NULL));
    duckdb_destroy_config(&config);
    OK(duckdb_connect(db, &c));
    duckdb_result r;
    OK(duckdb_query(c, "SELECT i FROM (VALUES (1),(NULL)) t(i) ORDER BY i", &r));
    CHECK(duckdb_value_is_null(&r, 0, 0));
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "CREATE TABLE t(s VARCHAR)", NULL));
    duckdb_prepared_statement p;
    OK(duckdb_prepare(c, "INSERT INTO t VALUES (?)", &p));
    char text[513];
    memset(text, 'a', sizeof(text));
    text[512] = 0;
    OK(duckdb_bind_varchar(p, 1, text));
    int committed = 0;
    while (committed < 30) {
        duckdb_state state = duckdb_execute_prepared(p, &r);
        bool limit = duckdb_result_error_type(&r) == DUCKDB_ERROR_OUT_OF_MEMORY;
        duckdb_destroy_result(&r);
        if (state) {
            CHECK(limit);
            break;
        }
        committed++;
    }
    CHECK(committed > 0 && committed < 30);
    OK(duckdb_query(c, "SELECT COUNT(*) FROM t", &r));
    CHECK(duckdb_value_int32(&r, 0, 0) == committed);
    duckdb_destroy_result(&r);
    /* There is space in the staging area but the second row will not
     * fit in the destination. The first row must roll back with it. */
    duckdb_appender pending = NULL;
    OK(duckdb_appender_create(c, NULL, "t", &pending));
    OK(duckdb_append_varchar(pending, ""));
    OK(duckdb_appender_end_row(pending));
    OK(duckdb_append_varchar(pending, text));
    OK(duckdb_appender_end_row(pending));
    ERR(duckdb_appender_flush(pending));
    ERR(duckdb_append_null(pending));
    ERR(duckdb_appender_destroy(&pending));
    OK(duckdb_query(c, "SELECT COUNT(*) FROM t", &r));
    CHECK(duckdb_value_int32(&r, 0, 0) == committed);
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
    duckdb_disconnect(&c);
    duckdb_close(&db);
}

static void file_databases(char **paths) {
    for (int i = 0; i < 2; i++) {
        duckdb_database db = NULL;
        duckdb_connection c;
        duckdb_result rows;
        OK(duckdb_open(paths[i], &db));
        OK(duckdb_connect(db, &c));
        OK(duckdb_query(c, "SELECT SUM(amount) AS total FROM events", &rows));
        CHECK(duckdb_value_int64(&rows, 0, 0) == 306);
        duckdb_destroy_result(&rows);
        ERR(duckdb_query(c, "CREATE TABLE other(id INTEGER)", &rows));
        CHECK(duckdb_result_error_type(&rows) == DUCKDB_ERROR_PERMISSION);
        duckdb_destroy_result(&rows);
        duckdb_disconnect(&c);
        duckdb_close(&db);
    }
    duckdb_database db = NULL;
    char *err = NULL;
    ERR(duckdb_open_ext(paths[2], &db, NULL, &err));
    CHECK(!db && err);
    duckdb_free(err);
    ERR(duckdb_open(paths[3], &db));
    CHECK(!db);
    OK(duckdb_open(NULL, &db));
    duckdb_connection c;
    OK(duckdb_connect(db, &c));
    ERR(auk_duckdb_register_file(c, "events", paths[2], NULL, &err));
    CHECK(err);
    duckdb_free(err);
    OK(auk_duckdb_register_file(c, "events", paths[0], NULL, &err));
    duckdb_disconnect(&c);
    duckdb_close(&db);
}

static void buffered_writes(void) {
    duckdb_database db = NULL;
    duckdb_connection c = NULL, reader = NULL;
    OK(duckdb_open(NULL, &db));
    OK(duckdb_connect(db, &c));
    OK(duckdb_connect(db, &reader));
    OK(duckdb_query(c, "CREATE TABLE target(i INTEGER,s VARCHAR)", NULL));
    duckdb_appender a = NULL;
    OK(duckdb_appender_create(c, NULL, "target", &a));
    ERR(duckdb_appender_add_column(a, "missing"));
    OK(duckdb_append_int32(a, 1));
    ERR(duckdb_appender_flush(a));
    OK(duckdb_append_varchar(a, "first"));
    ERR(duckdb_append_null(a));
    OK(duckdb_appender_end_row(a));
    OK(duckdb_query(reader, "DROP TABLE target", NULL));
    OK(duckdb_query(reader, "CREATE TABLE target(i INTEGER,s VARCHAR)", NULL));
    ERR(duckdb_appender_flush(a));
    duckdb_error_data e = duckdb_appender_error_data(a);
    ERR(duckdb_appender_destroy(&a));
    CHECK(duckdb_error_data_error_type(e) == DUCKDB_ERROR_CATALOG);
    duckdb_destroy_error_data(&e);
    OK(duckdb_appender_create(c, NULL, "target", &a));
    OK(duckdb_append_int32(a, 42));
    OK(duckdb_append_varchar(a, "valid"));
    OK(duckdb_appender_end_row(a));

    /* A failed chunk conversion unwinds all rows of that chunk alone. */
    duckdb_result result;
    OK(duckdb_query(c, "SELECT * FROM (VALUES ('7','good'),('invalid','bad')) t(i,s)", &result));
    duckdb_data_chunk chunk = duckdb_fetch_chunk(result);
    CHECK(chunk && duckdb_data_chunk_get_size(chunk) == 2);
    ERR(duckdb_append_data_chunk(a, chunk));
    duckdb_destroy_data_chunk(&chunk);
    duckdb_destroy_result(&result);
    OK(duckdb_query(c, "CREATE TABLE unrelated(a INTEGER)", NULL));
    duckdb_disconnect(&c);
    duckdb_close(&db);
    OK(duckdb_appender_close(a));
    ERR(duckdb_append_int32(a, 0));
    OK(duckdb_appender_destroy(&a));
    OK(duckdb_query(reader, "SELECT * FROM target", &result));
    CHECK(duckdb_row_count(&result) == 1 && duckdb_value_int32(&result, 0, 0) == 42);
    duckdb_destroy_result(&result);
    duckdb_disconnect(&reader);
}

static void file_import(const char *valid, const char *bad) {
    duckdb_config config = NULL;
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    OK(duckdb_create_config(&config));
    OK(duckdb_set_config(config, "memory_limit", "512KiB"));
    OK(duckdb_open_ext(NULL, &db, config, NULL));
    duckdb_destroy_config(&config);
    OK(duckdb_connect(db, &c));
    const char *schema = "integer,text,date,decimal(8,2),boolean";
    OK(auk_duckdb_register_file(c, "raw_input", valid, schema, NULL));
    OK(auk_duckdb_register_file(c, "bad_input", bad, schema, NULL));
    duckdb_result r;
    /* A late error in an unselected field must reject the whole load.
     * Retrying the same table name must not leak the resident budget. */
    for (int i = 0; i < 3; i++) {
        ERR(duckdb_query(c, "CREATE TABLE loaded AS SELECT label,id FROM bad_input", &r));
        duckdb_destroy_result(&r);
    }
    OK(duckdb_query(c, "CREATE TABLE loaded AS SELECT label AS v,id FROM raw_input", NULL));
    OK(duckdb_query(c, "SELECT COUNT(*),COUNT(v),MAX(id) FROM loaded", &r));
    CHECK(duckdb_value_int64(&r, 0, 0) == 8192 && duckdb_value_int64(&r, 1, 0) == 8191 &&
          duckdb_value_int32(&r, 2, 0) == 8191);
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "SELECT v FROM loaded WHERE id=0 OR id>=8189 ORDER BY id", &r));
    duckdb_string text = duckdb_value_string(&r, 0, 0);
    CHECK(text.size > 65000 && !strcmp(text.data + text.size - 10, "\"value\nend"));
    duckdb_free(text.data);
    CHECK(!strcmp(duckdb_value_varchar_internal(&r, 0, 1), "tag, 2"));
    CHECK(!strcmp(duckdb_value_varchar_internal(&r, 0, 2), "") && duckdb_value_is_null(&r, 0, 3));
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "DROP TABLE loaded", NULL));
    OK(duckdb_query(c, "CREATE TABLE loaded AS SELECT * FROM raw_input", NULL));
    OK(duckdb_query(c, "SELECT active,amount FROM loaded WHERE id=8191", &r));
    CHECK(!duckdb_value_boolean(&r, 0, 0) && duckdb_value_decimal(&r, 1, 0).value.lower == 925);
    duckdb_destroy_result(&r);
    duckdb_disconnect(&c);
    duckdb_close(&db);
}

static void parallel_import(const char *bulk, const char *bad, const char *split) {
    duckdb_config config = NULL;
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    OK(duckdb_create_config(&config));
    OK(duckdb_set_config(config, "memory_limit", "8MiB"));
    OK(duckdb_set_config(config, "auk_workers", "4"));
    OK(duckdb_open_ext(NULL, &db, config, NULL));
    duckdb_destroy_config(&config);
    OK(duckdb_connect(db, &c));
    const char *schema = "integer,text,text,decimal(8,2)";
    OK(auk_duckdb_register_file(c, "src", bulk, schema, NULL));
    OK(auk_duckdb_register_file(c, "broken", bad, schema, NULL));
    OK(auk_duckdb_register_file(c, "wrapped", split, "integer,text", NULL));
    duckdb_result r;
    for (int i = 0; i < 3; i++) {
        ERR(duckdb_query(c, "CREATE TABLE items AS SELECT detail,label,id FROM broken", &r));
        duckdb_destroy_result(&r);
    }
    for (int i = 0; i < 3; i++) {
        OK(duckdb_query(c, "CREATE TABLE items AS SELECT detail AS note,label,id FROM src", NULL));
        if (!i) {
            OK(duckdb_query(c, "CREATE TABLE lookup_keys AS SELECT i AS key_id FROM range(32001) t(i)",
                            NULL));
            /* The end of one detail and the start of the next contain
             * tail"item. They must never match a single LIKE pattern. */
            const char *patterns[] = {"%tail\"item%", "%item,0%detail%", "%item,00000%detail%",
                                      "%item,0%_x%",  "%item,0%",        "%item,0%detail%",
                                      "%detail%item%", "%item%tem%",     "%item%detail%X%"};
            const int expected[] = {0, 31999, 10, 0, 31999, 1, 0, 0, 0};
            for (size_t j = 0; j < sizeof(patterns) / sizeof(patterns[0]); j++) {
                char sql[512];
                snprintf(sql, sizeof(sql),
                         "SELECT SUM(matches) FROM (SELECT key_id,COUNT(id) AS matches "
                         "FROM lookup_keys LEFT JOIN items ON key_id=id AND note %s LIKE '%s' "
                         "GROUP BY key_id) grouped",
                         j == 5 ? "NOT" : "", patterns[j]);
                OK(duckdb_query(c, sql, &r));
                CHECK(duckdb_value_int64(&r, 0, 0) == expected[j]);
                duckdb_destroy_result(&r);
            }
            OK(duckdb_query(c, "DROP TABLE lookup_keys", NULL));
        }
        OK(duckdb_query(c, "SELECT note,label,id FROM items", &r));
        CHECK(duckdb_row_count(&r) == 32001);
        for (int j = 0; j <= 32000; j++) {
            CHECK(duckdb_value_int32(&r, 2, j) == j);
            char text[64];
            if (j == 21888)
                CHECK(duckdb_value_is_null(&r, 1, j));
            else {
                snprintf(text, sizeof(text), "tag-%d", j % 19 + (j / 8000) * 100);
                CHECK(!strcmp(duckdb_value_varchar_internal(&r, 1, j), text));
            }
            if (j == 20560)
                CHECK(duckdb_value_is_null(&r, 0, j));
            else {
                snprintf(text, sizeof(text), "item,%06d \"detail\"", j);
                CHECK(!strcmp(duckdb_value_varchar_internal(&r, 0, j), j == 776 ? "" : text));
            }
        }
        duckdb_destroy_result(&r);
        /* Each worker first sees different labels. Verify every group
         * after translating local dictionary codes into table codes. */
        OK(duckdb_query(c,
                        "SELECT label,COUNT(*),CAST(SUM(id) AS BIGINT) FROM items "
                        "GROUP BY label ORDER BY label NULLS LAST",
                        &r));
        int64_t counts[420] = {0}, sums[420] = {0};
        for (int j = 0; j <= 32000; j++) {
            int key = j == 21888 ? 419 : j % 19 + (j / 8000) * 100;
            counts[key]++;
            sums[key] += j;
        }
        CHECK(duckdb_row_count(&r) == 78);
        for (idx_t j = 0; j < duckdb_row_count(&r); j++) {
            int key = 419;
            if (!duckdb_value_is_null(&r, 0, j)) {
                const char *name = duckdb_value_varchar_internal(&r, 0, j);
                CHECK(name && sscanf(name, "tag-%d", &key) == 1 && key >= 0 && key < 419);
            }
            CHECK(counts[key] > 0 && duckdb_value_int64(&r, 1, j) == counts[key]);
            CHECK(duckdb_value_int64(&r, 2, j) == sums[key]);
            counts[key] = 0;
        }
        duckdb_destroy_result(&r);
        ERR(duckdb_query(c, "INSERT INTO items VALUES ('undo','new tag',32001),('fail','later','bad')",
                         &r));
        duckdb_destroy_result(&r);
        OK(duckdb_query(c, "INSERT INTO items VALUES ('added','new tag',32001)", NULL));
        OK(duckdb_query(c, "SELECT note FROM items WHERE label='new tag'", &r));
        CHECK(duckdb_row_count(&r) == 1 && !strcmp(duckdb_value_varchar_internal(&r, 0, 0), "added"));
        duckdb_destroy_result(&r);
        OK(duckdb_query(c, "DROP TABLE items", NULL));
    }
    OK(duckdb_query(c, "CREATE TABLE lines AS SELECT * FROM wrapped", NULL));
    OK(duckdb_query(c, "SELECT detail FROM lines ORDER BY id", &r));
    duckdb_string value = duckdb_value_string(&r, 0, 0);
    CHECK(duckdb_row_count(&r) == 2 && value.size == 600001 && value.data[310000] == '\n' &&
          value.data[310001] == 'b' && !strcmp(duckdb_value_varchar_internal(&r, 0, 1), "last"));
    duckdb_free(value.data);
    duckdb_destroy_result(&r);
    duckdb_disconnect(&c);
    duckdb_close(&db);

    /* Exhaust private partitions, then the serial retry. No partial table
     * or resident charge may survive the failed statement. */
    OK(duckdb_create_config(&config));
    OK(duckdb_set_config(config, "memory_limit", "640KiB"));
    OK(duckdb_set_config(config, "auk_workers", "2"));
    OK(duckdb_open_ext(NULL, &db, config, NULL));
    duckdb_destroy_config(&config);
    OK(duckdb_connect(db, &c));
    OK(auk_duckdb_register_file(c, "src", bulk, schema, NULL));
    ERR(duckdb_query(c, "CREATE TABLE items AS SELECT * FROM src", &r));
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "CREATE TABLE items AS SELECT id FROM src", NULL));
    OK(duckdb_query(c, "SELECT COUNT(*) FROM items", &r));
    CHECK(duckdb_value_int64(&r, 0, 0) == 32001);
    duckdb_destroy_result(&r);
    duckdb_disconnect(&c);
    duckdb_close(&db);
}

static void mixed_widths(const char *path) {
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    duckdb_config config = NULL;
    OK(duckdb_create_config(&config));
    OK(duckdb_set_config(config, "auk_workers", "4"));
    OK(duckdb_open_ext(NULL, &db, config, NULL));
    duckdb_destroy_config(&config);
    OK(duckdb_connect(db, &c));
    OK(auk_duckdb_register_file(c, "src", path, "bigint,bigint,decimal(15,2),text,text,date", NULL));
    OK(duckdb_query(c, "CREATE TABLE t AS SELECT id,num,price,tag,placed FROM src", NULL));
    OK(duckdb_query(c, "CREATE TABLE labels AS SELECT id,detail FROM src", NULL));
    duckdb_result r;
    OK(duckdb_query(c, "SELECT id,num,price,tag,placed FROM t", &r));
    CHECK(duckdb_row_count(&r) == 32768 && duckdb_column_type(&r, 1) == DUCKDB_TYPE_BIGINT);
    for (int i = 0; i < 32768; i++) {
        int64_t n = i - 128;
        if (i == 441) n = INT32_MIN;
        if (i == 442) n = INT32_MAX;
        if (i == 443) n = INT64_C(2147483648);
        if (i == 9801) n = -INT64_C(2147483649);
        if (i == 20001) n = INT64_MIN;
        if (i == 28666) n = INT64_MAX;
        CHECK(duckdb_value_int64(&r, 0, i) == i);
        CHECK(duckdb_value_is_null(&r, 1, i) == (i == 440));
        if (i != 440) CHECK(duckdb_value_int64(&r, 1, i) == n);
        CHECK(duckdb_value_decimal(&r, 2, i).value.lower == (i == 513 ? (uint64_t)-INT64_C(2147483649) : 125));
        CHECK(duckdb_value_is_null(&r, 3, i) == (i % 997 == 0));
        if (i % 997) {
            char tag[32];
            snprintf(tag, sizeof(tag), "tag-%d-%02d", i / 8192, i % 100);
            CHECK(!strcmp(duckdb_value_varchar_internal(&r, 3, i), tag));
        }
        CHECK(duckdb_value_date(&r, 4, i).days == 11016);
    }
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "SELECT COUNT(*), SUM(id)::BIGINT FROM t WHERE num >= -2147483649 AND num < 2147483649", &r));
    CHECK(duckdb_value_int64(&r, 0, 0) == 32765);
    CHECK(duckdb_value_int64(&r, 1, 0) == 32768 * 32767 / 2 - 440 - 20001 - 28666);
    duckdb_destroy_result(&r);
    /* Test half-open cuts over compact blocks and the one promoted price
     * block. The first bound is outside the signed 32-bit domain. */
    OK(duckdb_query(c, "SELECT id FROM t WHERE price>=-21474836.49 AND price<1.25", &r));
    CHECK(duckdb_row_count(&r) == 1 && duckdb_value_int64(&r, 0, 0) == 513);
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "SELECT id FROM t WHERE price>=1.25 AND price<1.26", &r));
    CHECK(duckdb_row_count(&r) == 32767);
    CHECK(duckdb_value_int64(&r, 0, 512) == 512 && duckdb_value_int64(&r, 0, 513) == 514);
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "SELECT id FROM t WHERE placed>=DATE '2000-02-28' AND placed<DATE '2000-02-29'", &r));
    CHECK(duckdb_row_count(&r) == 0);
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "SELECT t.id,labels.detail FROM t JOIN labels ON t.id=labels.id ORDER BY t.id", &r));
    CHECK(duckdb_row_count(&r) == 32768);
    for (int i = 0; i < 32768; i++) {
        char text[32];
        snprintf(text, sizeof(text), "東京-%03d", i < 512 ? 0 : i % 390);
        CHECK(!strcmp(duckdb_value_varchar_internal(&r, 1, i), text));
    }
    duckdb_destroy_result(&r);
    duckdb_disconnect(&c);
    duckdb_close(&db);
}

static void compact_groups(const char *path) {
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    duckdb_config config = NULL;
    OK(duckdb_create_config(&config));
    OK(duckdb_set_config(config, "auk_workers", "3"));
    OK(duckdb_open_ext(NULL, &db, config, NULL));
    duckdb_destroy_config(&config);
    OK(duckdb_connect(db, &c));
    OK(auk_duckdb_register_file(c, "src", path, "bigint,bigint,text,text,bigint", NULL));
    OK(duckdb_query(c, "CREATE TABLE compact AS SELECT * FROM src", NULL));
    /* Two byte-wide dictionaries, repeated constants, a negative key
     * base and a final block that is not a full vector. */
    int64_t totals[15] = {0}, joined = 0;
    for (int i = 0; i < 70013; ++i) {
        int qty = i % 97 - 48;
        if (qty >= -17) totals[(i % 3) * 5 + i % 5] += (qty + 7) * 3;
        int b = (i * 13) % 70013, d = (b * 13) % 70013;
        if (qty < 5 && b % 97 >= 31 && b % 97 < 69 && d % 3 == 2) joined += qty;
    }
    duckdb_result r;
    OK(duckdb_query(c, "SELECT city,kind,CAST(SUM((qty+7)*3) AS BIGINT),COUNT(*) "
                       "FROM compact WHERE qty>=-17 GROUP BY city,kind ORDER BY city,kind", &r));
    CHECK(duckdb_row_count(&r) == 15);
    for (int i = 0; i < 15; ++i) CHECK(duckdb_value_int64(&r, 2, i) == totals[i]);
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "SELECT CAST(SUM(a.qty) AS BIGINT) FROM compact a,compact b,compact d "
                       "WHERE a.ref=b.id AND b.ref=d.id AND a.qty<5 AND b.qty>=-17 "
                       "AND b.qty<21 AND d.city='c2'", &r));
    CHECK(duckdb_row_count(&r) == 1 && duckdb_value_int64(&r, 0, 0) == joined);
    duckdb_destroy_result(&r);
    duckdb_disconnect(&c);
    duckdb_close(&db);
}

int main(int argc, char **argv) {
    CHECK(argc == 12);
    compact_groups(argv[11]);
    mixed_widths(argv[10]);
    parallel_import(argv[7], argv[8], argv[9]);
    file_import(argv[5], argv[6]);
    file_databases(argv + 1);
    options();
    buffered_writes();
    duckdb_database db = NULL;
    duckdb_connection a = NULL, b = NULL;
    char *err = NULL;
    ERR(duckdb_open_ext("unsupported.duckdb", &db, NULL, &err));
    CHECK(!db && err);
    duckdb_free(err);
    ERR(duckdb_connect(NULL, &a));
    CHECK(!a);
    duckdb_result r;
    ERR(duckdb_query(NULL, "SELECT 1", &r));
    duckdb_destroy_result(&r);
    CHECK(!duckdb_value_is_null(NULL, 0, 0) && !duckdb_value_int64(NULL, 0, 0));
    OK(duckdb_open(NULL, &db));
    OK(duckdb_connect(db, &a));
    OK(duckdb_connect(db, &b));
    isolation(a, b);
    strings(a);
    staged_columns(a, b);
    files(b);
    threads(db);
    duckdb_prepared_statement p = NULL;
    ERR(duckdb_prepare(a, "select $1, $name", &p));
    CHECK(duckdb_prepare_error(p));
    duckdb_destroy_prepare(&p);
    ERR(duckdb_prepare(a, "select $2", &p));
    duckdb_destroy_prepare(&p);
    OK(duckdb_prepare(a, "SELECT name FROM things ORDER BY i", &p));
    duckdb_close(&db);
    duckdb_disconnect(&a);
    duckdb_disconnect(&b);
    OK(duckdb_execute_prepared(p, &r));
    duckdb_destroy_prepare(&p);
    duckdb_data_chunk chunk = duckdb_fetch_chunk(r);
    CHECK(chunk);
    duckdb_destroy_result(&r);
    duckdb_vector v = duckdb_data_chunk_get_vector(chunk, 0);
    duckdb_string_t *data = duckdb_vector_get_data(v);
    CHECK(duckdb_data_chunk_get_size(chunk) == 3 && duckdb_string_t_length(data[0]) == 3);
    CHECK(!memcmp(duckdb_string_t_data(data), "old", 3));
    duckdb_destroy_data_chunk(&chunk);
    CHECK(!chunk);
    duckdb_disconnect(&a);
    duckdb_close(&db);
    duckdb_destroy_result(&r);
    printf("Auk adapter lifetime and error tests passed (%u assertions)\n", checks);
    return 0;
}
