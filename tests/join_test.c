#include "auk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

#define FROM " FROM events e LEFT JOIN lookup l ON l.event_id = e.event_id"
#define FILTER " WHERE e.event_id >= $1 AND e.event_id < $2"
#define BUDGET AUK_DEFAULT_QUERY_BYTES

static auk_statement *prepare(const auk_table *a, const auk_table *b, const char *sql) {
    size_t length = strlen(sql);
    char *copy = malloc(length);
    CHECK(copy != NULL);
    memcpy(copy, sql, length);
    auk_statement *s = NULL;
    CHECK(auk_prepare_ex(a, b, AUK_POSTGRES_18, copy, length, &s, NULL) == AUK_OK);
    free(copy);
    return s;
}

static void dense_keys(void) {
    int64_t keys[] = {INT64_MIN, -2, -1, 0, 1, 2, INT64_MAX};
    int64_t rhs[] = {1, -2, -1, 0};
    int64_t amounts[] = {17, 2, -1, 42};
    const uint8_t valid[] = {0x07};
    auk_table *left, *right;
    CHECK(auk_table_create((auk_column){keys, NULL}, (auk_column){keys, NULL}, 7, 3, &left) == AUK_OK);
    for (int duplicates = 0; duplicates < 2; ++duplicates) {
        rhs[3] = duplicates ? 1 : 0;
        CHECK(auk_table_create((auk_column){rhs, NULL}, (auk_column){amounts, valid},
                                4, 2, &right) == AUK_OK);
        auk_statement *s = prepare(left, right, "SELECT e.event_id,l.event_id,l.amount" FROM);
        auk_rows result;
        CHECK(auk_execute_rows(s, NULL, 0, true, BUDGET, &result) == AUK_OK);
        CHECK(result.row_count == (size_t)(7 + duplicates));
        CHECK(result.rows[0].nulls == 6 && result.rows[1].values[2] == 2);
        CHECK(result.rows[3].nulls == (duplicates ? 6 : 4));
        CHECK(result.rows[4].values[2] == 17 && result.rows[5].nulls == (duplicates ? 4 : 6));
        CHECK(result.rows[result.row_count-1].nulls == 6);
        auk_rows_destroy(&result);
        auk_release(s);
        auk_table_destroy(right);
    }
    auk_table_destroy(left);
}

int main(void) {
    dense_keys();
    int64_t ka[] = {INT64_MIN, -4, 0, 1, 2, 3, INT64_MAX, 5};
    int64_t va[] = {1, 2, INT64_MAX, -1, 99, 10, -2, 7};
    int64_t kb[] = {INT64_MAX, 0, 0, 1, 2, 5, INT64_MIN};
    int64_t vb[] = {4, INT64_MAX, 1, -1, 99, 2, -8};
    uint8_t left_keys[] = {0x7f}, right_keys[] = {0x5f}, amounts[] = {0x6f};
    auk_table *a, *b;
    CHECK(auk_table_create((auk_column){ka, left_keys}, (auk_column){va, NULL},
                            8, 2, &a) == AUK_OK);
    CHECK(auk_table_create((auk_column){kb, right_keys}, (auk_column){vb, amounts},
                            7, 2, &b) == AUK_OK);
    auk_statement *project = prepare(a, b, "SELECT e.event_id,e.amount,l.event_id,l.amount" FROM FILTER);
    auk_statement *sum = prepare(a, b, "SELECT SUM(l.amount)::BIGINT" FROM FILTER);
    auk_statement *all = prepare(a, b, "SELECT e.event_id,l.event_id,l.amount" FROM);
    auk_statement *group = prepare(a, b, "SELECT l.event_id,COUNT(*),COUNT(l.amount)" FROM
                                    " GROUP BY l.event_id ORDER BY l.event_id DESC");
    auk_rows r;
    int64_t bounds[] = {0, 2};
    auk_result scalar;
    CHECK(auk_execute(sum, bounds, 2, true, &scalar) == AUK_INVALID);
    CHECK(auk_execute_rows(project, bounds, 1, true, BUDGET, &r) == AUK_ARGUMENT_COUNT);
    CHECK(auk_execute_rows(project, bounds, 2, true, 1, &r) == AUK_RESOURCE_LIMIT && !r.rows);
    CHECK(auk_execute_rows(all, NULL, 0, true, 15*sizeof(size_t)+sizeof(auk_row), &r)
          == AUK_RESOURCE_LIMIT && !r.rows);
    for (int prune = 0; prune <= 1; ++prune) {
        bounds[1] = 2;
        CHECK(auk_execute_rows(project, bounds, 2, prune, BUDGET, &r) == AUK_OK);
        CHECK(r.row_count == 3 && r.column_count == 4 && r.rows_matched == 3);
        CHECK(r.blocks_total == 4 && r.blocks_skipped == (prune ? 3u : 0u));
        CHECK(r.rows_scanned == (prune ? 2u : 8u));
        CHECK(r.rows[0].values[3] == INT64_MAX && r.rows[1].values[3] == 1 &&
              r.rows[2].values[3] == -1);
        auk_rows_destroy(&r);
        bounds[1] = 1;
        CHECK(auk_execute_rows(sum, bounds, 2, prune, BUDGET, &r) == AUK_OVERFLOW && !r.rows);
        bounds[1] = 2;
        CHECK(auk_execute_rows(sum, bounds, 2, prune, BUDGET, &r) == AUK_OK);
        CHECK(r.row_count == 1 && !r.rows[0].nulls && r.rows[0].values[0] == INT64_MAX);
        auk_rows_destroy(&r);
        CHECK(auk_execute_rows(group, NULL, 0, prune, BUDGET, &r) == AUK_OK);
        CHECK(r.row_count == 6 && r.rows[0].nulls == 1 && r.rows[0].values[1] == 3);
        CHECK(r.rows[0].values[2] == 0 && r.rows[1].values[0] == INT64_MAX);
        CHECK(r.rows[2].values[0] == 2 && r.rows[2].values[2] == 0);
        auk_rows_destroy(&r);
    }
    const char bad[] = "SELECT e.event_id FROM events e JOIN lookup l ON e.amount = l.event_id";
    auk_statement *other;
    auk_error error;
    CHECK(auk_prepare_ex(a, b, AUK_NATIVE, bad, strlen(bad), &other, &error) == AUK_BINDING);
    CHECK(!other && error.message && error.offset == (size_t)(strstr(bad, "amount") - bad));
    CHECK(auk_prepare_ex(a, b, (auk_dialect)99, bad, strlen(bad), &other, NULL) == AUK_INVALID);
    CHECK(auk_execute_rows(all, NULL, 0, true, BUDGET, &r) == AUK_OK);
    auk_release(project);
    auk_release(all);
    auk_release(sum);
    auk_release(group);
    auk_table_destroy(a);
    auk_table_destroy(b);
    CHECK(r.row_count == 9 && r.rows[0].values[0] == INT64_MIN && r.rows[0].values[2] == -8);
    CHECK(r.rows[1].nulls == 6 && r.rows[8].nulls == 7 && r.rows[7].values[1] == INT64_MAX);
    auk_rows_destroy(&r);
    auk_input *input = NULL;
    CHECK(auk_load_parquet(NULL, 1, &input, &error) == AUK_INVALID && !input);
    CHECK(auk_load_parquet("", 0, &input, &error) == AUK_INVALID && !input);
    CHECK(auk_load_parquet("", 1, NULL, NULL) == AUK_INVALID);
    CHECK(auk_load_parquet("examples/events.csv", 1, &input, &error) == AUK_INPUT && !input);
    printf("Auk join and profile tests passed (%zu assertions)\n", checks);
    return 0;
}
