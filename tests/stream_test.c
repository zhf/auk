#include "teal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

#define SUM "CAST(SUM(amount) AS BIGINT)"
#define TOTALS "SELECT MIN(amount), MAX(amount), COUNT(amount), " SUM " FROM events"
#define FILTER " WHERE event_id >= ? AND event_id < ?"

static void prepared(void) {
    const int64_t keys[] = {INT64_MIN, -1, 1, INT64_MAX, 0};
    const int64_t amounts[] = {INT64_MAX, -5, 1, INT64_MIN, 0};
    uint8_t ids[] = {0x0f}, valid[] = {0x1d};
    teal_table *t;
    CHECK(teal_table_create((teal_column){keys, ids}, (teal_column){amounts, valid}, 5, 2, &t) == TEAL_OK);
    teal_statement *all, *many, *groups;
    CHECK(teal_prepare(t, TOTALS, strlen(TOTALS), &all, NULL) == TEAL_OK);
    CHECK(teal_prepare(t, TOTALS FILTER, strlen(TOTALS FILTER), &many, NULL) == TEAL_OK);
    const char sql[] = "SELECT event_id%2, MIN(amount), MAX(amount), COUNT(*) FROM events"
                       FILTER " GROUP BY event_id%2 HAVING COUNT(amount)>=? ORDER BY event_id%2";
    CHECK(teal_prepare(t, sql, sizeof(sql)-1, &groups, NULL) == TEAL_OK);
    const char min_sql[] = "SELECT MIN(amount) FROM events";
    teal_statement *minimum;
    CHECK(teal_prepare(t, min_sql, sizeof(min_sql)-1, &minimum, NULL) == TEAL_OK);
    teal_result scalar;
    CHECK(teal_execute(all, NULL, 0, true, &scalar) == TEAL_INVALID);
    CHECK(teal_execute(minimum, NULL, 0, true, &scalar) == TEAL_OK);
    CHECK(scalar.value == INT64_MIN && scalar.rows_matched == 5 && !scalar.is_null);
    for (int prune = 0; prune < 2; ++prune) {
        teal_rows r;
        int64_t args[] = {INT64_MIN, INT64_MAX, 1};
        CHECK(teal_execute_rows(all, NULL, 0, prune, sizeof(teal_row), &r) == TEAL_OK);
        CHECK(r.row_count == 1 && r.column_count == 4 && !r.rows[0].nulls);
        CHECK(r.rows[0].values[0] == INT64_MIN && r.rows[0].values[1] == INT64_MAX &&
              r.rows[0].values[2] == 4 && r.rows[0].values[3] == 0);
        teal_rows_destroy(&r);
        CHECK(teal_execute_rows(many, args, 2, prune, 2048, &r) == TEAL_OVERFLOW && !r.rows);
        args[0] = -1;
        args[1] = 0;
        CHECK(teal_execute_rows(many, args, 2, prune, 2048, &r) == TEAL_OK);
        CHECK(r.rows_matched == 1 && r.rows[0].nulls == 11 && !r.rows[0].values[2]);
        teal_rows_destroy(&r);
        args[1] = 2;
        CHECK(teal_execute_rows(groups, args, 2, prune, 2048, &r) == TEAL_ARGUMENT_COUNT);
        CHECK(teal_execute_rows(groups, args, 3, prune, 2048, &r) == TEAL_OK);
        CHECK(r.row_count == 1 && r.rows[0].values[0] == 1 && !r.rows[0].nulls);
        teal_rows_destroy(&r);
        args[2] = 0;
        CHECK(teal_execute_rows(groups, args, 3, prune, 2048, &r) == TEAL_OK);
        CHECK(r.row_count == 2 && r.rows[0].values[0] == -1 && r.rows[0].nulls == 6);
        teal_rows_destroy(&r);
        teal_range_plan p;
        CHECK(teal_prepare_range(t, TEAL_MAX_AMOUNT, &p) == TEAL_OK);
        CHECK(teal_execute_range(&p, 0, 5, prune, &scalar) == TEAL_OK && scalar.value == 1);
        CHECK(teal_execute_range(&p, -1, 0, prune, &scalar) == TEAL_OK && scalar.is_null);
    }
    teal_release(all);
    teal_release(many);
    teal_release(minimum);
    teal_release(groups);
    teal_table_destroy(t);
}

static void file_tests(const char *path) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    fputs("event_id,amount\n0,9223372036854775807\n1,1\n", f);
    for (size_t i = 2; i < TEAL_DEFAULT_BLOCK_ROWS; ++i) fputs("1,\n", f);
    fputs("2,-1\n3,\n,0", f);
    CHECK(!fclose(f));
    teal_file_options options = {.format = TEAL_CSV, .max_bytes = sizeof(teal_row)};
    teal_rows result;
    teal_error error;
    CHECK(teal_query_file(path, NULL, TOTALS, strlen(TOTALS), NULL, 0,
                          &result, NULL) == TEAL_INVALID && !result.rows);
    for (int prune = 0; prune < 2; ++prune) {
        options.prune = prune;
        int64_t bounds[] = {0, 2};
        CHECK(teal_query_file(path, &options, TOTALS FILTER, strlen(TOTALS FILTER),
                              bounds, 2, &result, &error) == TEAL_OVERFLOW && !result.rows);
        bounds[1] = 3;
        CHECK(teal_query_file(path, &options, TOTALS FILTER, strlen(TOTALS FILTER),
                              bounds, 2, &result, &error) == TEAL_OK);
        CHECK(result.blocks_total == 2 && result.rows_matched == TEAL_DEFAULT_BLOCK_ROWS + 1);
        CHECK(result.rows[0].values[3] == INT64_MAX && result.rows[0].values[2] == 3);
        teal_rows_destroy(&result);
        bounds[0] = 2;
        CHECK(teal_query_file(path, &options, TOTALS FILTER, strlen(TOTALS FILTER),
                              bounds, 2, &result, &error) == TEAL_OK);
        CHECK(result.blocks_skipped == (size_t)prune && result.rows_matched == 1 &&
              result.rows_scanned == (prune ? 3 : TEAL_DEFAULT_BLOCK_ROWS + 3));
        CHECK(result.rows[0].values[0] == -1 && result.rows[0].values[1] == -1);
        teal_rows_destroy(&result);
    }
    options.max_bytes = 0;
    CHECK(teal_query_file(path, &options, TOTALS, strlen(TOTALS), NULL, 0,
                          &result, NULL) == TEAL_RESOURCE_LIMIT && !result.rows);
    options.max_bytes = TEAL_DEFAULT_QUERY_BYTES;
    f = fopen(path, "ab");
    CHECK(f != NULL);
    fputs("\n4,invalid", f);
    CHECK(!fclose(f));
    CHECK(teal_query_file(path, &options, TOTALS, strlen(TOTALS), NULL, 0,
                          &result, &error) == TEAL_INPUT);
    CHECK(error.row == TEAL_DEFAULT_BLOCK_ROWS + 5 && error.field == 2 && !result.rows);
    CHECK(!remove(path));
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    prepared();
    file_tests(argv[1]);
    printf("Teal streaming and aggregate tests passed (%zu assertions)\n", checks);
    return 0;
}
