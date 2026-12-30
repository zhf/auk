#include "teal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

static teal_statement *prepare(const teal_table *table, const char *sql) {
    size_t n = strlen(sql);
    char *copy = malloc(n);
    CHECK(copy != NULL);
    memcpy(copy, sql, n);
    teal_statement *s = NULL;
    CHECK(teal_prepare(table, copy, n, &s, NULL) == TEAL_OK && s);
    free(copy);
    return s;
}

static void typed(const char *path) {
    int64_t ids[] = {1,2,3,4};
    teal_column keys = {ids, NULL};
    teal_value values[] = {
        {.as.real = -3.25, .type = TEAL_DOUBLE},
        {.as.real = 2.5, .type = TEAL_DOUBLE},
        {.is_null = true},
        {.as.real = 1.5, .type = TEAL_DOUBLE}
    };
    teal_table *t;
    CHECK(teal_table_create_typed(keys, values, TEAL_BOOLEAN, 4, 2, &t) == TEAL_INVALID && !t);
    CHECK(teal_table_create_typed(keys, values, TEAL_DOUBLE, 4, 2, &t) == TEAL_OK);
    values[0].as.real = 500;
    teal_statement *s = prepare(t, "SELECT event_id, COALESCE(amount, 0) * 2, amount >= 0, "
                                "CASE WHEN amount IS NULL THEN 42 ELSE 1 / amount END "
                                "FROM events WHERE event_id >= ? AND event_id < ?");
    teal_statement *a = prepare(t, "SELECT SUM(amount), AVG(amount), MIN(amount), MAX(amount) FROM events");
    teal_statement *count = prepare(t, "SELECT COUNT(*) FROM events WHERE amount IS NULL OR amount > 2");
    teal_result scalar;
    CHECK(teal_execute(a, NULL, 0, true, &scalar) == TEAL_INVALID);
    CHECK(teal_execute(count, NULL, 0, true, &scalar) == TEAL_OK && scalar.value == 2);
    teal_range_plan plan;
    CHECK(teal_prepare_range(t, TEAL_SUM_AMOUNT, &plan) == TEAL_INVALID);
    teal_rows rows;
    CHECK(teal_execute_rows(a, NULL, 0, true, 4096, &rows) == TEAL_OK);
    const double expected[] = {0.75, 0.25, -3.25, 2.5};
    teal_value v;
    for (size_t i = 0; i < 4; ++i) {
        CHECK(rows.types[i] == TEAL_DOUBLE);
        CHECK(teal_row_value(rows.rows, i, rows.types[i], &v) == TEAL_OK);
        CHECK(!v.is_null && v.type == TEAL_DOUBLE && v.as.real == expected[i]);
    }
    CHECK(teal_row_value(rows.rows, 4, TEAL_DOUBLE, &v) == TEAL_INVALID);
    CHECK(teal_row_value(NULL, 0, TEAL_BIGINT, &v) == TEAL_INVALID);
    teal_rows_destroy(&rows);
    int64_t bounds[] = {1,5};
    CHECK(teal_execute_rows(s, bounds, 2, true, sizeof(teal_row), &rows) == TEAL_RESOURCE_LIMIT);
    CHECK(!rows.rows && !rows.row_count);
    teal_cursor *c = NULL;
    CHECK(teal_execute_cursor(s, bounds, 1, true, 1024, &c) == TEAL_ARGUMENT_COUNT && !c);
    CHECK(teal_execute_cursor(s, bounds, 2, true, 1, &c) == TEAL_RESOURCE_LIMIT && !c);
    CHECK(teal_execute_cursor(s, bounds, 2, true, sizeof(teal_row), &c) == TEAL_OK);
    bounds[0] = 3;
    CHECK(teal_execute_rows(s, bounds, 2, false, 1024, &rows) == TEAL_OK && rows.row_count == 2);
    teal_rows_destroy(&rows);
    teal_release(s);
    teal_release(a);
    teal_release(count);
    teal_db *db;
    CHECK(teal_db_create(path, t, 2, &db, NULL) == TEAL_INCOMPATIBLE && !db);
    CHECK(teal_db_create(path, NULL, 2, &db, NULL) == TEAL_OK);
    CHECK(teal_db_append(db, t, NULL) == TEAL_INCOMPATIBLE);
    teal_db_close(db);
    CHECK(!remove(path));
    teal_table_destroy(t);
    teal_cursor_info info = teal_cursor_metadata(c);
    CHECK(info.row_count == 4 && info.column_count == 4 && info.rows_matched == 4);
    CHECK(info.spill_runs == 4 && info.spill_bytes == sizeof(teal_row)*4);
    CHECK(info.types[0] == TEAL_BIGINT && info.types[1] == TEAL_DOUBLE &&
          info.types[2] == TEAL_BOOLEAN && info.types[3] == TEAL_DOUBLE);
    teal_row row;
    size_t n;
    CHECK(teal_cursor_read(c, &row, 0, &n) == TEAL_INVALID && !n);
    for (size_t i = 0; i < 4; ++i) {
        CHECK(teal_cursor_read(c, &row, 1, &n) == TEAL_OK && n == 1);
        CHECK(row.values[0] == (int64_t)i + 1);
        CHECK(teal_row_value(&row, 2, info.types[2], &v) == TEAL_OK && v.is_null == (i == 2));
        if (i != 2) CHECK(v.as.boolean == (i != 0));
        CHECK(teal_row_value(&row, 3, info.types[3], &v) == TEAL_OK && !v.is_null);
        if (i == 2) CHECK(v.as.real == 42);
    }
    CHECK(teal_cursor_read(c, &row, 1, &n) == TEAL_OK && n == 0);
    teal_cursor_close(c);
    teal_cursor_close(NULL);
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
    teal_file_options opts = {.format = TEAL_CSV, .prune = true, .max_bytes = 1024};
    int64_t min_count = 3;
    teal_cursor *c = NULL;
    teal_rows rows;
    CHECK(teal_query_file(path, &opts, sql, sizeof(sql)-1, &min_count, 1, &rows, NULL)
          == TEAL_RESOURCE_LIMIT && !rows.rows);
    CHECK(teal_query_file_cursor(path, &opts, sql, sizeof(sql)-1, &min_count, 1, &c, NULL)
          == TEAL_OK);
    teal_cursor_info info = teal_cursor_metadata(c);
    CHECK(info.spill_runs > 20 && info.spill_bytes > 0 && info.row_count == 201);
    CHECK(info.types[3] == TEAL_DOUBLE);
    size_t total = 0;
    for (;;) {
        teal_row batch[11];
        size_t n;
        CHECK(teal_cursor_read(c, batch, 11, &n) == TEAL_OK && n <= 11);
        if (!n) break;
        for (size_t i = 0; i < n; ++i, ++total) {
            CHECK(batch[i].values[0] == 200 - (int64_t)total);
            CHECK(!batch[i].nulls && batch[i].values[1] == INT64_MAX && batch[i].values[2] == 3);
            teal_value avg;
            CHECK(teal_row_value(&batch[i], 3, info.types[3], &avg) == TEAL_OK &&
                  avg.as.real == (double)INT64_MAX / 3);
        }
    }
    CHECK(total == 201);
    teal_cursor_close(c);
    min_count = 4;
    CHECK(teal_query_file_cursor(path, &opts, sql, sizeof(sql)-1, &min_count, 1, &c, NULL)
          == TEAL_OK && !teal_cursor_metadata(c).row_count);
    teal_cursor_close(c);
    f = fopen(path, "ab");
    CHECK(f != NULL && fputs("200,1\n", f) >= 0 && !fclose(f));
    CHECK(teal_query_file_cursor(path, &opts, sql, sizeof(sql)-1, &min_count, 1, &c, NULL)
          == TEAL_OVERFLOW && !c);
    CHECK(!remove(path));
}

static void loaded(const char *path) {
    FILE *f = fopen(path, "wb");
    CHECK(f && fputs("event_id,amount\n1,false\n2,true\n3,\n", f) >= 0 && !fclose(f));
    teal_input *input = NULL;
    CHECK(teal_load_csv_typed(path, TEAL_BOOLEAN, 1, &input, NULL) == TEAL_OK);
    CHECK(!remove(path));
    teal_statement *s = prepare(teal_input_table(input), "SELECT event_id, NOT amount FROM events");
    teal_cursor *c;
    CHECK(teal_execute_cursor(s, NULL, 0, true, 4096, &c) == TEAL_OK);
    teal_release(s);
    teal_input_destroy(input);
    teal_cursor_info info = teal_cursor_metadata(c);
    CHECK(info.row_count == 3 && info.types[1] == TEAL_BOOLEAN && !info.spill_runs);
    teal_row batch[3];
    size_t n;
    CHECK(teal_cursor_read(c, batch, 3, &n) == TEAL_OK && n == 3);
    CHECK(batch[0].values[1] && !batch[1].values[1] && batch[2].nulls == 2);
    teal_cursor_close(c);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    typed(argv[1]);
    groups(argv[1]);
    loaded(argv[1]);
    printf("Teal expression and spill tests passed (%zu assertions)\n", checks);
    return 0;
}
