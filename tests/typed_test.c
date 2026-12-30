#include "auk.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

static auk_statement *prepare(const auk_table *table, const char *sql) {
    size_t n = strlen(sql);
    char *copy = malloc(n);
    CHECK(copy != NULL);
    memcpy(copy, sql, n);
    auk_statement *s = NULL;
    CHECK(auk_prepare(table, copy, n, &s, NULL) == AUK_OK && s);
    free(copy);
    return s;
}

static void typed(const char *path) {
    int64_t ids[] = {1,2,3,4};
    auk_column keys = {ids, NULL};
    auk_value values[] = {
        {.as.real = -3.25, .type = AUK_DOUBLE},
        {.as.real = 2.5, .type = AUK_DOUBLE},
        {.is_null = true},
        {.as.real = 1.5, .type = AUK_DOUBLE}
    };
    auk_table *t;
    CHECK(auk_table_create_typed(keys, values, AUK_BOOLEAN, 4, 2, &t) == AUK_INVALID && !t);
    CHECK(auk_table_create_typed(keys, values, AUK_DOUBLE, 4, 2, &t) == AUK_OK);
    values[0].as.real = 500;
    auk_statement *s = prepare(t, "SELECT event_id, COALESCE(amount, 0) * 2, amount >= 0, "
                                "CASE WHEN amount IS NULL THEN 42 ELSE 1 / amount END "
                                "FROM events WHERE event_id >= ? AND event_id < ?");
    auk_statement *a = prepare(t, "SELECT SUM(amount), AVG(amount), MIN(amount), MAX(amount) FROM events");
    auk_statement *count = prepare(t, "SELECT COUNT(*) FROM events WHERE amount IS NULL OR amount > 2");
    auk_result scalar;
    CHECK(auk_execute(a, NULL, 0, true, &scalar) == AUK_INVALID);
    CHECK(auk_execute(count, NULL, 0, true, &scalar) == AUK_OK && scalar.value == 2);
    auk_range_plan plan;
    CHECK(auk_prepare_range(t, AUK_SUM_AMOUNT, &plan) == AUK_INVALID);
    auk_rows rows;
    CHECK(auk_execute_rows(a, NULL, 0, true, 4096, &rows) == AUK_OK);
    const double expected[] = {0.75, 0.25, -3.25, 2.5};
    auk_value v;
    for (size_t i = 0; i < 4; ++i) {
        CHECK(rows.types[i] == AUK_DOUBLE);
        CHECK(auk_row_value(rows.rows, i, rows.types[i], &v) == AUK_OK);
        CHECK(!v.is_null && v.type == AUK_DOUBLE && v.as.real == expected[i]);
    }
    CHECK(auk_row_value(rows.rows, 4, AUK_DOUBLE, &v) == AUK_INVALID);
    CHECK(auk_row_value(NULL, 0, AUK_BIGINT, &v) == AUK_INVALID);
    auk_rows_destroy(&rows);
    int64_t bounds[] = {1,5};
    CHECK(auk_execute_rows(s, bounds, 2, true, sizeof(auk_row), &rows) == AUK_RESOURCE_LIMIT);
    CHECK(!rows.rows && !rows.row_count);
    auk_cursor *c = NULL;
    CHECK(auk_execute_cursor(s, bounds, 1, true, 1024, &c) == AUK_ARGUMENT_COUNT && !c);
    CHECK(auk_execute_cursor(s, bounds, 2, true, 1, &c) == AUK_RESOURCE_LIMIT && !c);
    CHECK(auk_execute_cursor(s, bounds, 2, true, sizeof(auk_row), &c) == AUK_OK);
    bounds[0] = 3;
    CHECK(auk_execute_rows(s, bounds, 2, false, 1024, &rows) == AUK_OK && rows.row_count == 2);
    auk_rows_destroy(&rows);
    auk_release(s);
    auk_release(a);
    auk_release(count);
    auk_db *db;
    CHECK(auk_db_create(path, t, 2, &db, NULL) == AUK_INCOMPATIBLE && !db);
    CHECK(auk_db_create(path, NULL, 2, &db, NULL) == AUK_OK);
    CHECK(auk_db_append(db, t, NULL) == AUK_INCOMPATIBLE);
    auk_db_close(db);
    CHECK(!remove(path));
    auk_table_destroy(t);
    auk_cursor_info info = auk_cursor_metadata(c);
    CHECK(info.row_count == 4 && info.column_count == 4 && info.rows_matched == 4);
    CHECK(info.spill_runs == 4 && info.spill_bytes == sizeof(auk_row)*4);
    CHECK(info.types[0] == AUK_BIGINT && info.types[1] == AUK_DOUBLE &&
          info.types[2] == AUK_BOOLEAN && info.types[3] == AUK_DOUBLE);
    auk_row row;
    size_t n;
    CHECK(auk_cursor_read(c, &row, 0, &n) == AUK_INVALID && !n);
    for (size_t i = 0; i < 4; ++i) {
        CHECK(auk_cursor_read(c, &row, 1, &n) == AUK_OK && n == 1);
        CHECK(row.values[0] == (int64_t)i + 1);
        CHECK(auk_row_value(&row, 2, info.types[2], &v) == AUK_OK && v.is_null == (i == 2));
        if (i != 2) CHECK(v.as.boolean == (i != 0));
        CHECK(auk_row_value(&row, 3, info.types[3], &v) == AUK_OK && !v.is_null);
        if (i == 2) CHECK(v.as.real == 42);
    }
    CHECK(auk_cursor_read(c, &row, 1, &n) == AUK_OK && n == 0);
    auk_cursor_close(c);
    auk_cursor_close(NULL);
}

static void groups(const char *path) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    fputs("event_id,amount\n", f);
    for (int i = 0; i < 201; ++i) fprintf(f, "%d,9223372036854775807\n", i);
    for (int i = 0; i < 201; ++i) fprintf(f, "%d,1\n", i);
    for (int i = 0; i < 201; ++i) fprintf(f, "%d,-1\n", i);
    CHECK(!fclose(f));
    const char sql[] = "SELECT event_id,CAST(SUM(amount) AS BIGINT),COUNT(*),AVG(amount) "
                       "FROM events GROUP BY event_id HAVING COUNT(*) >= ? ORDER BY event_id DESC";
    auk_file_options opts = {.format = AUK_CSV, .prune = true, .max_bytes = 1024};
    int64_t min_count = 3;
    auk_cursor *c = NULL;
    auk_rows rows;
    CHECK(auk_query_file(path, &opts, sql, sizeof(sql)-1, &min_count, 1, &rows, NULL)
          == AUK_RESOURCE_LIMIT && !rows.rows);
    CHECK(auk_query_file_cursor(path, &opts, sql, sizeof(sql)-1, &min_count, 1, &c, NULL)
          == AUK_OK);
    auk_cursor_info info = auk_cursor_metadata(c);
    CHECK(info.spill_runs > 20 && info.spill_bytes > 0 && info.row_count == 201);
    CHECK(info.types[3] == AUK_DOUBLE);
    size_t total = 0;
    for (;;) {
        auk_row batch[11];
        size_t n;
        CHECK(auk_cursor_read(c, batch, 11, &n) == AUK_OK && n <= 11);
        if (!n) break;
        for (size_t i = 0; i < n; ++i, ++total) {
            CHECK(batch[i].values[0] == 200 - (int64_t)total);
            CHECK(!batch[i].nulls && batch[i].values[1] == INT64_MAX && batch[i].values[2] == 3);
            auk_value avg;
            CHECK(auk_row_value(&batch[i], 3, info.types[3], &avg) == AUK_OK &&
                  avg.as.real == (double)INT64_MAX / 3);
        }
    }
    CHECK(total == 201);
    auk_cursor_close(c);
    min_count = 4;
    CHECK(auk_query_file_cursor(path, &opts, sql, sizeof(sql)-1, &min_count, 1, &c, NULL)
          == AUK_OK && !auk_cursor_metadata(c).row_count);
    auk_cursor_close(c);
    f = fopen(path, "ab");
    CHECK(f != NULL && fputs("200,1\n", f) >= 0 && !fclose(f));
    CHECK(auk_query_file_cursor(path, &opts, sql, sizeof(sql)-1, &min_count, 1, &c, NULL)
          == AUK_OVERFLOW && !c);
    CHECK(!remove(path));
}

static void loaded(const char *path) {
    FILE *f = fopen(path, "wb");
    CHECK(f && fputs("event_id,amount\n1,false\n2,true\n3,\n", f) >= 0 && !fclose(f));
    auk_input *input = NULL;
    CHECK(auk_load_csv_typed(path, AUK_BOOLEAN, 1, &input, NULL) == AUK_OK);
    CHECK(!remove(path));
    auk_statement *s = prepare(auk_input_table(input), "SELECT event_id, NOT amount FROM events");
    auk_cursor *c;
    CHECK(auk_execute_cursor(s, NULL, 0, true, 4096, &c) == AUK_OK);
    auk_release(s);
    auk_input_destroy(input);
    auk_cursor_info info = auk_cursor_metadata(c);
    CHECK(info.row_count == 3 && info.types[1] == AUK_BOOLEAN && !info.spill_runs);
    auk_row batch[3];
    size_t n;
    CHECK(auk_cursor_read(c, batch, 3, &n) == AUK_OK && n == 3);
    CHECK(batch[0].values[1] && !batch[1].values[1] && batch[2].nulls == 2);
    auk_cursor_close(c);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    typed(argv[1]);
    groups(argv[1]);
    loaded(argv[1]);
    printf("Auk expression and spill tests passed (%zu assertions)\n", checks);
    return 0;
}
