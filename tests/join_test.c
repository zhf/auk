#include "teal.h"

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
#define BUDGET TEAL_DEFAULT_QUERY_BYTES

static teal_statement *prepare(const teal_table *a, const teal_table *b, const char *sql) {
    size_t length = strlen(sql);
    char *copy = malloc(length);
    CHECK(copy != NULL);
    memcpy(copy, sql, length);
    teal_statement *s = NULL;
    CHECK(teal_prepare_ex(a, b, TEAL_POSTGRES_18, copy, length, &s, NULL) == TEAL_OK);
    free(copy);
    return s;
}

static void dense_keys(void) {
    int64_t keys[] = {INT64_MIN, -2, -1, 0, 1, 2, INT64_MAX};
    int64_t rhs[] = {1, -2, -1, 0};
    int64_t amounts[] = {17, 2, -1, 42};
    const uint8_t valid[] = {0x07};
    teal_table *left, *right;
    CHECK(teal_table_create((teal_column){keys, NULL}, (teal_column){keys, NULL}, 7, 3, &left) == TEAL_OK);
    for (int duplicates = 0; duplicates < 2; ++duplicates) {
        rhs[3] = duplicates ? 1 : 0;
        CHECK(teal_table_create((teal_column){rhs, NULL}, (teal_column){amounts, valid},
                                4, 2, &right) == TEAL_OK);
        teal_statement *s = prepare(left, right, "SELECT e.event_id,l.event_id,l.amount" FROM);
        teal_rows result;
        CHECK(teal_execute_rows(s, NULL, 0, true, BUDGET, &result) == TEAL_OK);
        CHECK(result.row_count == (size_t)(7 + duplicates));
        CHECK(result.rows[0].nulls == 6 && result.rows[1].values[2] == 2);
        CHECK(result.rows[3].nulls == (duplicates ? 6 : 4));
        CHECK(result.rows[4].values[2] == 17 && result.rows[5].nulls == (duplicates ? 4 : 6));
        CHECK(result.rows[result.row_count-1].nulls == 6);
        teal_rows_destroy(&result);
        teal_release(s);
        teal_table_destroy(right);
    }
    teal_table_destroy(left);
}

int main(void) {
    dense_keys();
    int64_t ka[] = {INT64_MIN, -4, 0, 1, 2, 3, INT64_MAX, 5};
    int64_t va[] = {1, 2, INT64_MAX, -1, 99, 10, -2, 7};
    int64_t kb[] = {INT64_MAX, 0, 0, 1, 2, 5, INT64_MIN};
    int64_t vb[] = {4, INT64_MAX, 1, -1, 99, 2, -8};
    uint8_t left_keys[] = {0x7f}, right_keys[] = {0x5f}, amounts[] = {0x6f};
    teal_table *a, *b;
    CHECK(teal_table_create((teal_column){ka, left_keys}, (teal_column){va, NULL},
                            8, 2, &a) == TEAL_OK);
    CHECK(teal_table_create((teal_column){kb, right_keys}, (teal_column){vb, amounts},
                            7, 2, &b) == TEAL_OK);
    teal_statement *project = prepare(a, b, "SELECT e.event_id,e.amount,l.event_id,l.amount" FROM FILTER);
    teal_statement *sum = prepare(a, b, "SELECT SUM(l.amount)::BIGINT" FROM FILTER);
    teal_statement *all = prepare(a, b, "SELECT e.event_id,l.event_id,l.amount" FROM);
    teal_statement *group = prepare(a, b, "SELECT l.event_id,COUNT(*),COUNT(l.amount)" FROM
                                    " GROUP BY l.event_id ORDER BY l.event_id DESC");
    teal_rows r;
    int64_t bounds[] = {0, 2};
    teal_result scalar;
    CHECK(teal_execute(sum, bounds, 2, true, &scalar) == TEAL_INVALID);
    CHECK(teal_execute_rows(project, bounds, 1, true, BUDGET, &r) == TEAL_ARGUMENT_COUNT);
    CHECK(teal_execute_rows(project, bounds, 2, true, 1, &r) == TEAL_RESOURCE_LIMIT && !r.rows);
    CHECK(teal_execute_rows(all, NULL, 0, true, 15*sizeof(size_t)+sizeof(teal_row), &r)
          == TEAL_RESOURCE_LIMIT && !r.rows);
    for (int prune = 0; prune <= 1; ++prune) {
        bounds[1] = 2;
        CHECK(teal_execute_rows(project, bounds, 2, prune, BUDGET, &r) == TEAL_OK);
        CHECK(r.row_count == 3 && r.column_count == 4 && r.rows_matched == 3);
        CHECK(r.blocks_total == 4 && r.blocks_skipped == (prune ? 3u : 0u));
        CHECK(r.rows_scanned == (prune ? 2u : 8u));
        CHECK(r.rows[0].values[3] == INT64_MAX && r.rows[1].values[3] == 1 &&
              r.rows[2].values[3] == -1);
        teal_rows_destroy(&r);
        bounds[1] = 1;
        CHECK(teal_execute_rows(sum, bounds, 2, prune, BUDGET, &r) == TEAL_OVERFLOW && !r.rows);
        bounds[1] = 2;
        CHECK(teal_execute_rows(sum, bounds, 2, prune, BUDGET, &r) == TEAL_OK);
        CHECK(r.row_count == 1 && !r.rows[0].nulls && r.rows[0].values[0] == INT64_MAX);
        teal_rows_destroy(&r);
        CHECK(teal_execute_rows(group, NULL, 0, prune, BUDGET, &r) == TEAL_OK);
        CHECK(r.row_count == 6 && r.rows[0].nulls == 1 && r.rows[0].values[1] == 3);
        CHECK(r.rows[0].values[2] == 0 && r.rows[1].values[0] == INT64_MAX);
        CHECK(r.rows[2].values[0] == 2 && r.rows[2].values[2] == 0);
        teal_rows_destroy(&r);
    }
    const char bad[] = "SELECT e.event_id FROM events e JOIN lookup l ON e.amount = l.event_id";
    teal_statement *other;
    teal_error error;
    CHECK(teal_prepare_ex(a, b, TEAL_NATIVE, bad, strlen(bad), &other, &error) == TEAL_BINDING);
    CHECK(!other && error.message && error.offset == (size_t)(strstr(bad, "amount") - bad));
    CHECK(teal_prepare_ex(a, b, (teal_dialect)99, bad, strlen(bad), &other, NULL) == TEAL_INVALID);
    CHECK(teal_execute_rows(all, NULL, 0, true, BUDGET, &r) == TEAL_OK);
    teal_release(project);
    teal_release(all);
    teal_release(sum);
    teal_release(group);
    teal_table_destroy(a);
    teal_table_destroy(b);
    CHECK(r.row_count == 9 && r.rows[0].values[0] == INT64_MIN && r.rows[0].values[2] == -8);
    CHECK(r.rows[1].nulls == 6 && r.rows[8].nulls == 7 && r.rows[7].values[1] == INT64_MAX);
    teal_rows_destroy(&r);
    teal_input *input = NULL;
    CHECK(teal_load_parquet(NULL, 1, &input, &error) == TEAL_INVALID && !input);
    CHECK(teal_load_parquet("", 0, &input, &error) == TEAL_INVALID && !input);
    CHECK(teal_load_parquet("", 1, NULL, NULL) == TEAL_INVALID);
    CHECK(teal_load_parquet("examples/events.csv", 1, &input, &error) == TEAL_INPUT && !input);
    printf("Teal join and profile tests passed (%zu assertions)\n", checks);
    return 0;
}
