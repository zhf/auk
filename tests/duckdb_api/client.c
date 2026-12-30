/* Compile the same source against the upstream header and both libraries.
 * Run scalar getters and data chunks on separate results as DuckDB requires. */
#include <duckdb.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

static unsigned checks;
#define REQUIRE(ok)                                                                                     \
    do {                                                                                                \
        ++checks;                                                                                       \
        if (!(ok)) {                                                                                    \
            fprintf(stderr, "C API check failed, line %d: %s\n", __LINE__, #ok);                        \
            return 1;                                                                                   \
        }                                                                                               \
    } while (0)
#define OK(expr) REQUIRE((expr) == DuckDBSuccess)
#define ERR(expr) REQUIRE((expr) == DuckDBError)

static int parameters(duckdb_connection conn) {
    duckdb_prepared_statement p = NULL;
    duckdb_result r = {0};
    OK(duckdb_prepare(conn, "SELECT $x::INTEGER AS n, $x::INTEGER+2 AS next_n, $label::VARCHAR AS label",
                      &p));
    REQUIRE(duckdb_nparams(p) == 2);
    idx_t ix = 0, iy = 0;
    OK(duckdb_bind_parameter_index(p, &ix, "x"));
    OK(duckdb_bind_parameter_index(p, &iy, "label"));
    REQUIRE(ix == 1 && iy == 2);
    const char *name = duckdb_parameter_name(p, ix);
    REQUIRE(name && !strcmp(name, "x"));
    duckdb_free((void *)name);
    REQUIRE(duckdb_parameter_name(p, 3) == NULL);
    REQUIRE(duckdb_param_type(p, 1) == DUCKDB_TYPE_INTEGER);
    REQUIRE(duckdb_param_type(p, 2) == DUCKDB_TYPE_VARCHAR);
    REQUIRE(duckdb_param_type(p, 0) == DUCKDB_TYPE_INVALID);
    duckdb_logical_type type = duckdb_param_logical_type(p, ix);
    REQUIRE(duckdb_get_type_id(type) == DUCKDB_TYPE_INTEGER);
    duckdb_destroy_logical_type(&type);
    REQUIRE(!type);
    REQUIRE(duckdb_prepared_statement_type(p) == DUCKDB_STATEMENT_TYPE_SELECT);
    REQUIRE(duckdb_prepared_statement_column_count(p) == 3);
    REQUIRE(duckdb_prepared_statement_column_type(p, 0) == DUCKDB_TYPE_INTEGER);
    name = duckdb_prepared_statement_column_name(p, 0);
    REQUIRE(name && !strcmp(name, "n"));
    duckdb_free((void *)name);
    ERR(duckdb_bind_int32(p, 0, 111));
    ERR(duckdb_bind_int32(p, 3, 111));
    ERR(duckdb_execute_prepared(p, &r));
    REQUIRE(duckdb_result_error(&r) != NULL);
    duckdb_destroy_result(&r);
    char label[] = "variable length label";
    OK(duckdb_bind_varchar(p, iy, label));
    memset(label, 'a', sizeof(label) - 1);
    for (int i = -10; i < 10; i++) {
        OK(duckdb_bind_int32(p, ix, i));
        OK(duckdb_execute_prepared(p, &r));
        REQUIRE(duckdb_column_count(&r) == 3 && duckdb_row_count(&r) == 1);
        REQUIRE(duckdb_value_int32(&r, 0, 0) == i && duckdb_value_int64(&r, 1, 0) == i + 2);
        char *v = duckdb_value_varchar(&r, 2, 0);
        REQUIRE(v && !strcmp(v, "variable length label"));
        duckdb_free(v);
        duckdb_destroy_result(&r);
    }
    OK(duckdb_clear_bindings(p));
    OK(duckdb_bind_int32(p, 1, 4));
    ERR(duckdb_execute_prepared(p, &r));
    duckdb_destroy_result(&r);
    OK(duckdb_bind_null(p, 2));
    OK(duckdb_execute_prepared(p, &r));
    duckdb_destroy_prepare(&p);
    REQUIRE(!p && duckdb_value_is_null(&r, 2, 0));
    REQUIRE(duckdb_value_varchar(&r, 2, 0) == NULL);
    duckdb_destroy_result(&r);
    OK(duckdb_prepare(conn, "SELECT $2::BIGINT AS y, $1::BIGINT AS x, $2::BIGINT AS z", &p));
    OK(duckdb_bind_int64(p, 1, INT64_MIN));
    OK(duckdb_bind_int64(p, 2, INT64_MAX));
    OK(duckdb_execute_prepared(p, &r));
    REQUIRE(duckdb_value_int64(&r, 0, 0) == INT64_MAX && duckdb_value_int64(&r, 1, 0) == INT64_MIN);
    REQUIRE(duckdb_value_int64(&r, 2, 0) == INT64_MAX);
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
    OK(duckdb_prepare(conn, "SELECT '? $abc' AS literal, ?::VARCHAR AS data /* ? */ -- $1\n", &p));
    REQUIRE(duckdb_nparams(p) == 1);
    OK(duckdb_bind_varchar_length(p, 1, "O'Brien!extra", 8));
    OK(duckdb_execute_prepared(p, &r));
    char *text = duckdb_value_varchar(&r, 1, 0);
    REQUIRE(text && !strcmp(text, "O'Brien!"));
    duckdb_destroy_result(&r);
    duckdb_free(text);
    duckdb_destroy_prepare(&p);
    return 0;
}

static int accessors(duckdb_connection conn) {
    REQUIRE(duckdb_library_version() && *duckdb_library_version());
    void *block = duckdb_malloc(64);
    REQUIRE(block);
    duckdb_free(block);
    const char *key = NULL, *description = NULL;
    REQUIRE(duckdb_config_count() > 0);
    OK(duckdb_get_config_flag(0, &key, &description));
    REQUIRE(key && *key && description && *description);
    ERR(duckdb_get_config_flag(duckdb_config_count(), &key, &description));
    duckdb_error_data e = duckdb_create_error_data(DUCKDB_ERROR_INTERNAL, "broken");
    REQUIRE(e && duckdb_error_data_has_error(e));
    REQUIRE(!strcmp(duckdb_error_data_message(e), "broken"));
    duckdb_destroy_error_data(&e);
    duckdb_logical_type t = duckdb_create_logical_type(DUCKDB_TYPE_DATE);
    REQUIRE(duckdb_get_type_id(t) == DUCKDB_TYPE_DATE);
    duckdb_destroy_logical_type(&t);
    t = duckdb_create_decimal_type(8, 3);
    REQUIRE(duckdb_decimal_width(t) == 8 && duckdb_decimal_scale(t) == 3);
    REQUIRE(duckdb_decimal_internal_type(t) == DUCKDB_TYPE_INTEGER);
    duckdb_destroy_logical_type(&t);
    duckdb_prepared_statement p;
    duckdb_result r;
    OK(duckdb_prepare(conn,
                      "SELECT ?::INTEGER,?::INTEGER,?::INTEGER,?::INTEGER,"
                      "?::BIGINT,?::HUGEINT,?::DOUBLE,'hello world'",
                      &p));
    t = duckdb_prepared_statement_column_logical_type(p, 5);
    REQUIRE(duckdb_get_type_id(t) == DUCKDB_TYPE_HUGEINT);
    duckdb_destroy_logical_type(&t);
    OK(duckdb_bind_int8(p, 1, INT8_MIN));
    OK(duckdb_bind_int16(p, 2, INT16_MIN));
    OK(duckdb_bind_uint8(p, 3, UINT8_MAX));
    OK(duckdb_bind_uint16(p, 4, UINT16_MAX));
    OK(duckdb_bind_uint32(p, 5, UINT32_MAX));
    OK(duckdb_bind_uint64(p, 6, UINT64_MAX));
    OK(duckdb_bind_float(p, 7, 1.25f));
    OK(duckdb_execute_prepared(p, &r));
    duckdb_destroy_prepare(&p);
    REQUIRE(duckdb_value_int8(&r, 0, 0) == INT8_MIN);
    REQUIRE(duckdb_value_int16(&r, 1, 0) == INT16_MIN);
    REQUIRE(duckdb_value_uint8(&r, 2, 0) == UINT8_MAX);
    REQUIRE(duckdb_value_uint16(&r, 3, 0) == UINT16_MAX);
    REQUIRE(duckdb_value_uint32(&r, 4, 0) == UINT32_MAX);
    REQUIRE(duckdb_value_uint64(&r, 5, 0) == UINT64_MAX);
    REQUIRE(duckdb_value_float(&r, 6, 0) == 1.25f);
    duckdb_string borrowed = duckdb_value_string_internal(&r, 7, 0);
    REQUIRE(borrowed.size == 11 && !memcmp(borrowed.data, "hello world", 11));
    REQUIRE(!strcmp(duckdb_value_varchar_internal(&r, 7, 0), "hello world"));
    duckdb_string copy = duckdb_value_string(&r, 7, 0);
    duckdb_destroy_result(&r);
    REQUIRE(copy.size == 11 && !memcmp(copy.data, "hello world", 11));
    duckdb_free(copy.data);
    return 0;
}

static int types(duckdb_connection conn) {
    duckdb_result r;
    duckdb_prepared_statement p;
    OK(duckdb_prepare(conn,
                      "SELECT ?::BOOLEAN AS b,?::DOUBLE AS n,?::DATE AS d,?::TIMESTAMP AS ts,"
                      "?::DECIMAL(10,2) AS amount,?::HUGEINT AS big, NULL AS empty_value",
                      &p));
    OK(duckdb_bind_boolean(p, 1, true));
    OK(duckdb_bind_double(p, 2, -1.25));
    OK(duckdb_bind_date(p, 3, (duckdb_date){-1}));
    OK(duckdb_bind_timestamp(p, 4, (duckdb_timestamp){-1234567}));
    duckdb_decimal decimal = {10, 2, {12345, 0}};
    OK(duckdb_bind_decimal(p, 5, decimal));
    duckdb_hugeint huge = {0, 1};
    OK(duckdb_bind_hugeint(p, 6, huge));
    OK(duckdb_execute_prepared(p, &r));
    duckdb_destroy_prepare(&p);
    duckdb_type expected[] = {DUCKDB_TYPE_BOOLEAN,   DUCKDB_TYPE_DOUBLE,  DUCKDB_TYPE_DATE,
                              DUCKDB_TYPE_TIMESTAMP, DUCKDB_TYPE_DECIMAL, DUCKDB_TYPE_HUGEINT,
                              DUCKDB_TYPE_SQLNULL};
    for (idx_t i = 0; i < 7; i++) {
        REQUIRE(duckdb_column_type(&r, i) == expected[i]);
        duckdb_logical_type t = duckdb_column_logical_type(&r, i);
        REQUIRE(duckdb_get_type_id(t) == expected[i]);
        if (i == 4) {
            REQUIRE(duckdb_decimal_width(t) == 10 && duckdb_decimal_scale(t) == 2);
            REQUIRE(duckdb_decimal_internal_type(t) == DUCKDB_TYPE_BIGINT);
        }
        duckdb_destroy_logical_type(&t);
    }
    REQUIRE(duckdb_value_boolean(&r, 0, 0));
    REQUIRE(duckdb_value_double(&r, 1, 0) == -1.25);
    REQUIRE(duckdb_value_date(&r, 2, 0).days == -1);
    REQUIRE(duckdb_value_timestamp(&r, 3, 0).micros == -1234567);
    decimal = duckdb_value_decimal(&r, 4, 0);
    REQUIRE(decimal.width == 10 && decimal.scale == 2 && decimal.value.lower == 12345);
    huge = duckdb_value_hugeint(&r, 5, 0);
    REQUIRE(huge.upper == 1 && huge.lower == 0);
    REQUIRE(duckdb_value_is_null(&r, 6, 0) && duckdb_value_int64(&r, 6, 0) == 0);
    REQUIRE(duckdb_value_int64(&r, 6, 99) == 0 && duckdb_value_int32(&r, 99, 0) == 0);
    duckdb_destroy_result(&r);
    return 0;
}

static int data(duckdb_connection write, duckdb_connection read) {
    duckdb_result r;
    duckdb_prepared_statement p;
    OK(duckdb_query(write, "CREATE TABLE demo(id INTEGER, tag VARCHAR, amount BIGINT)", NULL));
    OK(duckdb_prepare(write, "INSERT INTO demo VALUES (?,?,?)", &p));
    REQUIRE(duckdb_param_type(p, 1) == DUCKDB_TYPE_INTEGER &&
            duckdb_param_type(p, 2) == DUCKDB_TYPE_VARCHAR);
    const char *texts[] = {"", "é", "abcdefghijkl", "longer than twelve bytes", "東京", "NULL"};
    int n = 4107;
    for (int i = 0; i < n; i++) {
        OK(duckdb_bind_int32(p, 1, i));
        if (i % 11 == 0) {
            OK(duckdb_bind_null(p, 2));
        } else {
            OK(duckdb_bind_varchar(p, 2, texts[i % 6]));
        }
        OK(duckdb_bind_int64(p, 3, (int64_t)i * 7));
        OK(duckdb_execute_prepared(p, &r));
        REQUIRE(duckdb_rows_changed(&r) == 1);
        REQUIRE(duckdb_result_statement_type(r) == DUCKDB_STATEMENT_TYPE_EXECUTE);
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&p);
    const char *sql = "SELECT id,tag,amount FROM demo ORDER BY id";
    OK(duckdb_query(read, sql, &r));
    REQUIRE(duckdb_column_count(&r) == 3);
    REQUIRE(duckdb_column_type(&r, 0) == DUCKDB_TYPE_INTEGER);
    REQUIRE(!strcmp(duckdb_column_name(&r, 1), "tag") && duckdb_column_name(&r, 3) == NULL);
    REQUIRE(duckdb_result_statement_type(r) == DUCKDB_STATEMENT_TYPE_SELECT);
    REQUIRE(duckdb_result_return_type(r) == DUCKDB_RESULT_TYPE_QUERY_RESULT);
    REQUIRE(!duckdb_result_is_streaming(r));
    idx_t pos = 0;
    duckdb_data_chunk batch;
    while ((batch = duckdb_fetch_chunk(r)) != NULL) {
        idx_t size = duckdb_data_chunk_get_size(batch);
        REQUIRE(size > 0 && size <= duckdb_vector_size());
        REQUIRE(duckdb_data_chunk_get_column_count(batch) == 3);
        duckdb_vector v = duckdb_data_chunk_get_vector(batch, 1);
        duckdb_logical_type type = duckdb_vector_get_column_type(v);
        REQUIRE(duckdb_get_type_id(type) == DUCKDB_TYPE_VARCHAR);
        duckdb_destroy_logical_type(&type);
        duckdb_string_t *strings = duckdb_vector_get_data(v);
        uint64_t *valid = duckdb_vector_get_validity(v);
        int32_t *ids = duckdb_vector_get_data(duckdb_data_chunk_get_vector(batch, 0));
        int64_t *values = duckdb_vector_get_data(duckdb_data_chunk_get_vector(batch, 2));
        for (idx_t i = 0; i < size; i++, pos++) {
            REQUIRE(ids[i] == (int32_t)pos && values[i] == (int64_t)pos * 7);
            REQUIRE((!valid || duckdb_validity_row_is_valid(valid, i)) == (pos % 11 != 0));
            if (pos % 11 == 0)
                continue;
            const char *want = texts[pos % 6];
            REQUIRE(duckdb_string_t_length(strings[i]) == strlen(want));
            REQUIRE(duckdb_string_is_inlined(strings[i]) == (strlen(want) <= 12));
            REQUIRE(!memcmp(duckdb_string_t_data(strings + i), want, strlen(want)));
        }
        duckdb_destroy_data_chunk(&batch);
        REQUIRE(!batch);
    }
    REQUIRE(pos == (idx_t)n && !duckdb_result_error(&r));
    duckdb_destroy_result(&r);
    OK(duckdb_query(read, sql, &r));
    REQUIRE(duckdb_result_chunk_count(r) == 3);
    batch = duckdb_result_get_chunk(r, 2);
    REQUIRE(batch && duckdb_data_chunk_get_size(batch) == 11);
    REQUIRE(*(int32_t *)duckdb_vector_get_data(duckdb_data_chunk_get_vector(batch, 0)) == 4096);
    duckdb_destroy_data_chunk(&batch);
    REQUIRE(!duckdb_result_get_chunk(r, 3));
    duckdb_destroy_result(&r);
    OK(duckdb_query(read, sql, &r));
    REQUIRE(duckdb_row_count(&r) == (idx_t)n);
    int32_t *ids = duckdb_column_data(&r, 0);
    bool *missing = duckdb_nullmask_data(&r, 1);
    REQUIRE(ids && missing && ids[2048] == 2048 && missing[4092] && !missing[4093]);
    REQUIRE(!duckdb_result_get_chunk(r, 0));
    duckdb_destroy_result(&r);
    OK(duckdb_prepare(read, "SELECT COUNT(*) AS n, SUM(amount)::BIGINT AS total FROM demo WHERE id>=?",
                      &p));
    for (int i = 0; i <= n; i += 37) {
        OK(duckdb_bind_int32(p, 1, i));
        OK(duckdb_execute_prepared(p, &r));
        REQUIRE(duckdb_value_int64(&r, 0, 0) == n - i);
        REQUIRE(duckdb_value_int64(&r, 1, 0) == (int64_t)7 * (n - i) * (n + i - 1) / 2);
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&p);
    OK(duckdb_query(read, "SELECT * FROM demo WHERE id<0", &r));
    REQUIRE(duckdb_column_count(&r) == 3 && duckdb_row_count(&r) == 0);
    duckdb_destroy_result(&r);
    return 0;
}

static int errors(duckdb_connection conn) {
    duckdb_prepared_statement p = NULL;
    duckdb_result r;
    OK(duckdb_query(conn, "SELECT 42, 'hello', CAST(1 AS BIGINT), 2+3, TRUE, NULL", &r));
    const char *names[] = {"42", "'hello'", "CAST(1 AS BIGINT)", "(2 + 3)", "true", "NULL"};
    for (idx_t i = 0; i < 6; i++)
        REQUIRE(!strcmp(duckdb_column_name(&r, i), names[i]));
    duckdb_destroy_result(&r);
    ERR(duckdb_prepare(conn, "SELECT FROM", &p));
    REQUIRE(duckdb_prepare_error(p) && *duckdb_prepare_error(p));
    duckdb_destroy_prepare(&p);
    REQUIRE(!p);
    ERR(duckdb_query(conn, "SELECT FROM", &r));
    REQUIRE(duckdb_result_error(&r) && duckdb_result_error_type(&r) == DUCKDB_ERROR_PARSER);
    duckdb_destroy_result(&r);
    ERR(duckdb_query(conn, "SELECT * FROM no_such_table", &r));
    REQUIRE(duckdb_result_error_type(&r) == DUCKDB_ERROR_CATALOG);
    duckdb_destroy_result(&r);
    OK(duckdb_prepare(conn, "SELECT ?::INTEGER + 1 AS result", &p));
    OK(duckdb_bind_int32(p, 1, INT32_MAX));
    ERR(duckdb_execute_prepared(p, &r));
    REQUIRE(duckdb_result_error_type(&r) == DUCKDB_ERROR_OUT_OF_RANGE);
    duckdb_destroy_result(&r);
    OK(duckdb_bind_int32(p, 1, 41));
    OK(duckdb_execute_prepared(p, &r));
    REQUIRE(duckdb_value_int32(&r, 0, 0) == 42);
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
    return 0;
}

static int append_rows(duckdb_connection c, duckdb_connection reader) {
    duckdb_result r = {0};
    duckdb_appender a = NULL;
    ERR(duckdb_appender_create(c, NULL, "missing_appender_table", &a));
    REQUIRE(a && duckdb_appender_error(a));
    duckdb_error_data err = duckdb_appender_error_data(a);
    ERR(duckdb_appender_destroy(&a));
    REQUIRE(!a && duckdb_error_data_has_error(err) &&
            duckdb_error_data_error_type(err) == DUCKDB_ERROR_CATALOG);
    duckdb_destroy_error_data(&err);
    OK(duckdb_query(c,
                    "CREATE TABLE typed_rows(b BOOLEAN,i INTEGER,j INTEGER,k INTEGER,l BIGINT,"
                    "u INTEGER,v INTEGER,w BIGINT,x HUGEINT,h HUGEINT,f DOUBLE,g DOUBLE,"
                    "day_col DATE,stamp TIMESTAMP,n DECIMAL(8,2),s VARCHAR)",
                    NULL));
    OK(duckdb_appender_create_ext(c, NULL, "main", "typed_rows", &a));
    REQUIRE(duckdb_appender_column_count(a) == 16);
    duckdb_logical_type t = duckdb_appender_column_type(a, 14);
    REQUIRE(duckdb_decimal_width(t) == 8 && duckdb_decimal_scale(t) == 2);
    duckdb_destroy_logical_type(&t);
    OK(duckdb_appender_begin_row(a));
    OK(duckdb_append_bool(a, true));
    OK(duckdb_append_int8(a, INT8_MIN));
    OK(duckdb_append_int16(a, INT16_MIN));
    OK(duckdb_append_int32(a, INT32_MIN));
    OK(duckdb_append_int64(a, INT64_MIN));
    OK(duckdb_append_uint8(a, UINT8_MAX));
    OK(duckdb_append_uint16(a, UINT16_MAX));
    OK(duckdb_append_uint32(a, UINT32_MAX));
    OK(duckdb_append_uint64(a, UINT64_MAX));
    OK(duckdb_append_hugeint(a, (duckdb_hugeint){23, 2}));
    OK(duckdb_append_float(a, 0.25f));
    OK(duckdb_append_double(a, -0.125));
    OK(duckdb_append_date(a, (duckdb_date){-10}));
    OK(duckdb_append_timestamp(a, (duckdb_timestamp){-101}));
    OK(duckdb_append_varchar(a, "12.34"));
    ERR(duckdb_appender_end_row(a));
    char bytes[] = "copied string, ignore suffix";
    OK(duckdb_append_varchar_length(a, bytes, 13));
    bytes[0] = '?';
    OK(duckdb_appender_end_row(a));
    OK(duckdb_query(reader, "SELECT COUNT(*) FROM typed_rows", &r));
    REQUIRE(duckdb_value_int64(&r, 0, 0) == 0);
    duckdb_destroy_result(&r);
    OK(duckdb_appender_flush(a));
    OK(duckdb_query(reader, "SELECT * FROM typed_rows", &r));
    REQUIRE(duckdb_row_count(&r) == 1 && duckdb_value_boolean(&r, 0, 0));
    REQUIRE(duckdb_value_int32(&r, 1, 0) == INT8_MIN && duckdb_value_int32(&r, 2, 0) == INT16_MIN);
    REQUIRE(duckdb_value_int32(&r, 3, 0) == INT32_MIN && duckdb_value_int64(&r, 4, 0) == INT64_MIN);
    REQUIRE(duckdb_value_int32(&r, 5, 0) == UINT8_MAX && duckdb_value_int32(&r, 6, 0) == UINT16_MAX);
    REQUIRE(duckdb_value_int64(&r, 7, 0) == UINT32_MAX);
    REQUIRE(duckdb_value_hugeint(&r, 8, 0).lower == UINT64_MAX &&
            duckdb_value_hugeint(&r, 8, 0).upper == 0);
    REQUIRE(duckdb_value_hugeint(&r, 9, 0).lower == 23 && duckdb_value_hugeint(&r, 9, 0).upper == 2);
    REQUIRE(duckdb_value_double(&r, 10, 0) == 0.25 && duckdb_value_double(&r, 11, 0) == -0.125);
    REQUIRE(duckdb_value_date(&r, 12, 0).days == -10 &&
            duckdb_value_timestamp(&r, 13, 0).micros == -101);
    REQUIRE(duckdb_value_decimal(&r, 14, 0).value.lower == 1234);
    char *text = duckdb_value_varchar(&r, 15, 0);
    REQUIRE(text && !strcmp(text, "copied string"));
    duckdb_free(text);
    duckdb_destroy_result(&r);
    OK(duckdb_appender_close(a));
    OK(duckdb_appender_destroy(&a));

    OK(duckdb_query(c, "CREATE TABLE sink(i INTEGER, label VARCHAR)", NULL));
    OK(duckdb_appender_create(c, NULL, "sink", &a));
    OK(duckdb_appender_add_column(a, "label"));
    REQUIRE(duckdb_appender_column_count(a) == 1);
    OK(duckdb_append_varchar(a, "only label"));
    OK(duckdb_appender_end_row(a));
    OK(duckdb_appender_clear_columns(a));
    OK(duckdb_append_int32(a, 999));
    OK(duckdb_append_null(a));
    OK(duckdb_appender_end_row(a));
    OK(duckdb_appender_clear(a));
    OK(duckdb_append_int32(a, -1));
    OK(duckdb_append_default(a));
    OK(duckdb_appender_end_row(a));
    duckdb_logical_type types[] = {duckdb_create_logical_type(DUCKDB_TYPE_INTEGER),
                                   duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR)};
    duckdb_data_chunk batch = duckdb_create_data_chunk(types, 2);
    REQUIRE(batch && !duckdb_data_chunk_get_size(batch));
    duckdb_destroy_logical_type(types);
    duckdb_destroy_logical_type(types + 1);
    duckdb_vector ids = duckdb_data_chunk_get_vector(batch, 0),
                  labels = duckdb_data_chunk_get_vector(batch, 1);
    int32_t *data = duckdb_vector_get_data(ids);
    duckdb_vector_ensure_validity_writable(labels);
    uint64_t *mask = duckdb_vector_get_validity(labels);
    REQUIRE(mask && data);
    for (int i = 0; i < 130; i++) {
        data[i] = i;
        duckdb_vector_assign_string_element(labels, i, "first");
    }
    duckdb_vector_assign_string_element_len(labels, 128, "a longer string with ignored suffix", 15);
    duckdb_validity_set_row_invalid(mask, 64);
    duckdb_validity_set_row_validity(mask, 65, false);
    duckdb_validity_set_row_valid(mask, 65);
    duckdb_data_chunk_set_size(batch, 130);
    OK(duckdb_append_data_chunk(a, batch));
    duckdb_data_chunk_reset(batch);
    REQUIRE(duckdb_data_chunk_get_size(batch) == 0);
    duckdb_destroy_data_chunk(&batch);
    OK(duckdb_appender_destroy(&a));
    OK(duckdb_query(reader, "SELECT * FROM sink ORDER BY i NULLS LAST", &r));
    REQUIRE(duckdb_row_count(&r) == 132 && duckdb_value_is_null(&r, 0, 131));
    REQUIRE(duckdb_value_int32(&r, 0, 0) == -1 && duckdb_value_is_null(&r, 1, 0));
    REQUIRE(duckdb_value_is_null(&r, 1, 65) && !duckdb_value_is_null(&r, 1, 66));
    text = duckdb_value_varchar(&r, 1, 129);
    REQUIRE(text && !strcmp(text, "a longer string"));
    duckdb_free(text);
    duckdb_destroy_result(&r);

    /* Copy complete and partial result vectors without relying on the
     * lifetime of any returned chunk after append_data_chunk returns. */
    OK(duckdb_appender_create(c, NULL, "sink", &a));
    OK(duckdb_query(reader,
                    "SELECT i::INTEGER,CASE WHEN i%2=0 THEN NULL ELSE i::VARCHAR END "
                    "FROM range(4105) t(i)",
                    &r));
    idx_t rows = 0;
    while ((batch = duckdb_fetch_chunk(r))) {
        rows += duckdb_data_chunk_get_size(batch);
        OK(duckdb_append_data_chunk(a, batch));
        duckdb_destroy_data_chunk(&batch);
    }
    REQUIRE(rows == 4105);
    duckdb_destroy_result(&r);
    OK(duckdb_appender_destroy(&a));
    OK(duckdb_query(reader, "SELECT COUNT(*),COUNT(label),MAX(i) FROM sink WHERE i>=130", &r));
    REQUIRE(duckdb_value_int64(&r, 0, 0) == 3975 && duckdb_value_int64(&r, 1, 0) == 1987 &&
            duckdb_value_int32(&r, 2, 0) == 4104);
    duckdb_destroy_result(&r);
    return 0;
}

/* Exercise the values behind prepared metadata in both providers. */
static int typed_values(duckdb_connection c) {
    duckdb_prepared_statement p;
    duckdb_result r;
    OK(duckdb_prepare(c, "SELECT $1::FLOAT AS f, $2::TIMESTAMPTZ AS z, $1::FLOAT::DOUBLE AS d", &p));
    REQUIRE(duckdb_param_type(p, 1) == DUCKDB_TYPE_FLOAT);
    REQUIRE(duckdb_param_type(p, 2) == DUCKDB_TYPE_TIMESTAMP_TZ);
    REQUIRE(duckdb_prepared_statement_column_type(p, 1) == DUCKDB_TYPE_TIMESTAMP_TZ);
    OK(duckdb_bind_double(p, 1, 16777217.0));
    OK(duckdb_bind_timestamp_tz(p, 2, (duckdb_timestamp){-1234567}));
    OK(duckdb_execute_prepared(p, &r));
    REQUIRE(duckdb_column_type(&r, 0) == DUCKDB_TYPE_FLOAT);
    REQUIRE(duckdb_column_type(&r, 1) == DUCKDB_TYPE_TIMESTAMP_TZ);
    REQUIRE(duckdb_value_float(&r, 0, 0) == 16777216.0f);
    REQUIRE(duckdb_value_double(&r, 2, 0) == 16777216.0);
    duckdb_destroy_result(&r);
    OK(duckdb_bind_float(p, 1, -1.25f));
    OK(duckdb_bind_varchar(p, 2, "1970-01-01 05:29:59.999999+05:30"));
    OK(duckdb_execute_prepared(p, &r));
    duckdb_data_chunk data = duckdb_fetch_chunk(r);
    REQUIRE(data && duckdb_data_chunk_get_size(data) == 1);
    duckdb_vector f = duckdb_data_chunk_get_vector(data, 0);
    duckdb_vector z = duckdb_data_chunk_get_vector(data, 1);
    REQUIRE(((float *)duckdb_vector_get_data(f))[0] == -1.25f);
    REQUIRE(((duckdb_timestamp *)duckdb_vector_get_data(z))[0].micros == -1);
    duckdb_destroy_data_chunk(&data);
    duckdb_destroy_result(&r);
    OK(duckdb_clear_bindings(p));
    OK(duckdb_bind_null(p, 1));
    OK(duckdb_bind_null(p, 2));
    OK(duckdb_execute_prepared(p, &r));
    REQUIRE(duckdb_value_is_null(&r, 0, 0) && duckdb_value_is_null(&r, 1, 0));
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);

    OK(duckdb_prepare(c, "SELECT $1::INTEGER + $1::BIGINT AS n", &p));
    REQUIRE(duckdb_param_type(p, 1) == DUCKDB_TYPE_INVALID);
    REQUIRE(!duckdb_param_logical_type(p, 1));
    REQUIRE(duckdb_prepared_statement_column_type(p, 0) == DUCKDB_TYPE_BIGINT);
    OK(duckdb_bind_int32(p, 1, -15));
    OK(duckdb_execute_prepared(p, &r));
    REQUIRE(duckdb_value_int64(&r, 0, 0) == -30);
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);

    OK(duckdb_prepare(c, "SELECT $1::FLOAT, $2, $3::TIMESTAMPTZ", &p));
    REQUIRE(duckdb_prepared_statement_column_count(p) == 1);
    REQUIRE(!duckdb_prepared_statement_column_logical_type(p, 1));
    REQUIRE(duckdb_param_type(p, 1) == DUCKDB_TYPE_FLOAT);
    REQUIRE(!duckdb_param_logical_type(p, 2));
    REQUIRE(duckdb_param_type(p, 3) == DUCKDB_TYPE_INVALID);
    OK(duckdb_bind_float(p, 1, 0.25f));
    OK(duckdb_bind_int32(p, 2, 55));
    OK(duckdb_bind_timestamp_tz(p, 3, (duckdb_timestamp){123456}));
    OK(duckdb_execute_prepared(p, &r));
    REQUIRE(duckdb_column_count(&r) == 3 && duckdb_column_type(&r, 1) == DUCKDB_TYPE_INTEGER);
    REQUIRE(duckdb_column_type(&r, 2) == DUCKDB_TYPE_TIMESTAMP_TZ);
    REQUIRE(duckdb_value_int32(&r, 1, 0) == 55);
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);

    /* Include inline and pointer-backed VARCHARs with the same prefix.
     * Mutate the source and reset the chunk before reading the table. */
    OK(duckdb_query(c, "CREATE TABLE vec_values(s VARCHAR, f FLOAT, z TIMESTAMPTZ)", NULL));
    duckdb_logical_type types[] = {duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR),
                                   duckdb_create_logical_type(DUCKDB_TYPE_FLOAT),
                                   duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP_TZ)};
    data = duckdb_create_data_chunk(types, 3);
    REQUIRE(data);
    for (int i = 0; i < 3; i++)
        duckdb_destroy_logical_type(types + i);
    duckdb_data_chunk_set_size(data, 3);
    duckdb_vector s = duckdb_data_chunk_get_vector(data, 0);
    f = duckdb_data_chunk_get_vector(data, 1);
    z = duckdb_data_chunk_get_vector(data, 2);
    const char *words[] = {"a\0b", "a\0b\0longer than twelve", "a\0c"};
    const idx_t sizes[] = {3, 22, 3};
    for (idx_t i = 0; i < 3; i++) {
        char buf[32];
        memcpy(buf, words[i], sizes[i]);
        duckdb_vector_assign_string_element_len(s, i, buf, sizes[i]);
        memset(buf, 0, sizeof(buf));
        ((float *)duckdb_vector_get_data(f))[i] = (float)i - 1.5f;
        ((duckdb_timestamp *)duckdb_vector_get_data(z))[i].micros = (int64_t)i - 1;
    }
    duckdb_appender a;
    OK(duckdb_appender_create(c, NULL, "vec_values", &a));
    OK(duckdb_append_data_chunk(a, data));
    duckdb_data_chunk_reset(data);
    duckdb_destroy_data_chunk(&data);
    OK(duckdb_appender_destroy(&a));
    OK(duckdb_query(c, "SELECT s,f,z FROM vec_values ORDER BY s", &r));
    data = duckdb_fetch_chunk(r);
    REQUIRE(data && duckdb_data_chunk_get_size(data) == 3);
    duckdb_string_t *str = duckdb_vector_get_data(duckdb_data_chunk_get_vector(data, 0));
    float *numbers = duckdb_vector_get_data(duckdb_data_chunk_get_vector(data, 1));
    duckdb_timestamp *times = duckdb_vector_get_data(duckdb_data_chunk_get_vector(data, 2));
    for (idx_t i = 0; i < 3; i++) {
        REQUIRE(duckdb_string_t_length(str[i]) == sizes[i]);
        REQUIRE(!memcmp(duckdb_string_t_data(str + i), words[i], sizes[i]));
        REQUIRE(numbers[i] == (float)i - 1.5f && times[i].micros == (int64_t)i - 1);
    }
    duckdb_destroy_data_chunk(&data);
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "SELECT COUNT(DISTINCT s), SUM(f), MIN(f), MAX(z) FROM vec_values", &r));
    REQUIRE(duckdb_value_int64(&r, 0, 0) == 3);
    REQUIRE(duckdb_column_type(&r, 1) == DUCKDB_TYPE_DOUBLE && duckdb_value_double(&r, 1, 0) == -1.5);
    REQUIRE(duckdb_value_float(&r, 2, 0) == -1.5f);
    REQUIRE(duckdb_column_type(&r, 3) == DUCKDB_TYPE_TIMESTAMP_TZ);
    duckdb_destroy_result(&r);
    OK(duckdb_appender_create(c, NULL, "vec_values", &a));
    OK(duckdb_append_varchar_length(a, "\0zero", 5));
    OK(duckdb_append_float(a, 3.5f));
    OK(duckdb_append_null(a));
    OK(duckdb_appender_end_row(a));
    OK(duckdb_appender_destroy(&a));
    OK(duckdb_query(c, "SELECT s FROM vec_values WHERE f>1", &r));
    data = duckdb_fetch_chunk(r);
    REQUIRE(data && duckdb_data_chunk_get_size(data) == 1);
    str = duckdb_vector_get_data(duckdb_data_chunk_get_vector(data, 0));
    REQUIRE(duckdb_string_t_length(str[0]) == 5 && !memcmp(duckdb_string_t_data(str), "\0zero", 5));
    duckdb_destroy_data_chunk(&data);
    duckdb_destroy_result(&r);
    OK(duckdb_query(c, "DROP TABLE vec_values", NULL));
    return 0;
}

static int sequences(duckdb_connection c) {
    duckdb_prepared_statement p = NULL;
    OK(duckdb_prepare(c, "SELECT i FROM range(?, ?, ?) AS t(i) ORDER BY i", &p));
    for (int j = 0; j < 2; j++) {
        OK(duckdb_bind_int64(p, 1, j ? 5 : -1));
        OK(duckdb_bind_int64(p, 2, j ? -2 : 5));
        OK(duckdb_bind_int64(p, 3, j ? -2 : 2));
        duckdb_result r;
        OK(duckdb_execute_prepared(p, &r));
        REQUIRE(duckdb_row_count(&r) == (idx_t)(3 + j));
        for (int i = 0; i < 3 + j; i++)
            REQUIRE(duckdb_value_int64(&r, 0, i) == 2 * i - 1);
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&p);
    return 0;
}

int run_client(void) {
    duckdb_database db = NULL;
    duckdb_connection a = NULL, b = NULL;
    duckdb_config config = NULL;
    char *error = NULL;
    OK(duckdb_create_config(&config));
    OK(duckdb_set_config(config, "threads", "1"));
    OK(duckdb_open_ext(NULL, &db, config, &error));
    REQUIRE(!error);
    duckdb_destroy_config(&config);
    OK(duckdb_connect(db, &a));
    OK(duckdb_connect(db, &b));
    if (parameters(a) || accessors(a) || types(a) || data(a, b) || errors(b) || append_rows(a, b) ||
        typed_values(a) || sequences(a))
        return 1;
    duckdb_disconnect(&b);
    duckdb_disconnect(&a);
    duckdb_close(&db);
    REQUIRE(!a && !b && !db && !config);
    printf("DuckDB API client passed (%u assertions)\n", checks);
    return 0;
}
#ifndef SHARED_CLIENT
int main(void) {
    return run_client();
}
#endif
