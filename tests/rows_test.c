#include "teal.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

#define FILTER " FROM events WHERE event_id >= ? AND event_id < ?"
#define TOP "SELECT event_id, amount" FILTER " ORDER BY amount DESC, event_id LIMIT ?"
#define GROUP "SELECT event_id % 2, CAST(SUM(amount) AS BIGINT), COUNT(*), COUNT(amount)" \
              FILTER " GROUP BY event_id % 2"
#define BUDGET TEAL_DEFAULT_QUERY_BYTES

static teal_statement *prepare(const teal_table *table, const char *sql) {
    teal_statement *s = NULL;
    size_t len = strlen(sql);
    char *copy = malloc(len);
    CHECK(copy != NULL);
    memcpy(copy, sql, len);
    CHECK(teal_prepare(table, copy, len, &s, NULL) == TEAL_OK && s);
    free(copy);
    return s;
}

static void reuse(void) {
    int64_t ids[] = {INT64_MIN, -1, 0, 1, 2, 3, 4, 5, INT64_MAX};
    int64_t amounts[] = {-1, 9, INT64_MAX, 42, 1, 7, -1, 7, 0};
    uint8_t valid[] = {0xf7, 0x01};
    teal_table *table = NULL;
    CHECK(teal_table_create((teal_column){ids, NULL}, (teal_column){amounts, valid},
                            9, 2, &table) == TEAL_OK);
    teal_statement *group = prepare(table, GROUP);
    teal_statement *top = prepare(table, TOP);
    teal_statement *scalar = prepare(table, "SELECT COUNT(*)" FILTER);
    int64_t params[] = {0, 3, 2};
    teal_rows rows;
    teal_result r;
    CHECK(teal_execute(top, params, 3, true, &r) == TEAL_INVALID);
    CHECK(teal_execute(group, params, 2, true, &r) == TEAL_INVALID);
    CHECK(teal_execute_rows(NULL, params, 2, true, BUDGET, &rows) == TEAL_INVALID);
    CHECK(teal_execute_rows(group, params, 2, true, BUDGET, NULL) == TEAL_INVALID);
    CHECK(teal_execute_rows(top, NULL, 3, true, BUDGET, &rows) == TEAL_INVALID);
    CHECK(teal_execute_rows(top, params, 2, true, BUDGET, &rows) == TEAL_ARGUMENT_COUNT);
    CHECK(teal_execute_rows(group, params, 3, true, BUDGET, &rows) == TEAL_ARGUMENT_COUNT);
    CHECK(teal_execute_rows(scalar, params, 2, true, 0, &rows) == TEAL_RESOURCE_LIMIT);
    CHECK(teal_execute_rows(scalar, params, 2, true, BUDGET, &rows) == TEAL_OK);
    CHECK(rows.row_count == 1 && rows.column_count == 1 && rows.rows[0].values[0] == 3);
    teal_rows_destroy(&rows);
    for (int prune = 0; prune < 2; ++prune) {
        params[0] = 0;
        params[1] = 3;
        params[2] = 2;
        CHECK(teal_execute_rows(group, params, 2, prune, 1, &rows) == TEAL_RESOURCE_LIMIT);
        CHECK(teal_execute_rows(group, params, 2, prune, BUDGET, &rows) == TEAL_OVERFLOW);
        CHECK(!rows.rows && !rows.row_count && !rows.column_count);
        params[1] = 5;
        CHECK(teal_execute_rows(group, params, 2, prune, BUDGET, &rows) == TEAL_OK);
        CHECK(rows.row_count == 2 && rows.column_count == 4 && rows.rows_matched == 5);
        CHECK(rows.blocks_total == 5 && rows.blocks_skipped == (prune ? 2u : 0u));
        CHECK(rows.rows_scanned == (prune ? 6u : 9u));
        CHECK(!rows.rows[0].nulls && rows.rows[0].values[0] == 0 &&
              rows.rows[0].values[1] == INT64_MAX && rows.rows[0].values[2] == 3);
        CHECK(rows.rows[1].values[1] == 7 && rows.rows[1].values[2] == 2 &&
              rows.rows[1].values[3] == 1);
        teal_rows_destroy(&rows);
        params[0] = 1;
        params[1] = 2;
        CHECK(teal_execute_rows(group, params, 2, prune, BUDGET, &rows) == TEAL_OK);
        CHECK(rows.row_count == 1 && rows.rows[0].nulls == 2 && rows.rows[0].values[3] == 0);
        teal_rows_destroy(&rows);
        params[0] = 2;
        params[1] = 6;
        CHECK(teal_execute_rows(top, params, 3, prune, sizeof(teal_row), &rows) == TEAL_RESOURCE_LIMIT);
        CHECK(!rows.row_count && !rows.rows);
        params[2] = -1;
        CHECK(teal_execute_rows(top, params, 3, prune, BUDGET, &rows) == TEAL_INVALID);
        params[2] = 0;
        CHECK(teal_execute_rows(top, params, 3, prune, 0, &rows) == TEAL_OK);
        CHECK(rows.column_count == 2 && !rows.row_count && !rows.rows);
        teal_rows_destroy(&rows);
        params[2] = 1;
        CHECK(teal_execute_rows(top, params, 3, prune, sizeof(teal_row), &rows) == TEAL_OK);
        CHECK(rows.row_count == 1 && rows.rows_matched == 4 && rows.rows[0].values[0] == 3);
        CHECK(rows.rows_scanned == (prune ? 4u : 9u) && rows.blocks_skipped == (prune ? 3u : 0u));
        teal_rows_destroy(&rows);
        params[0] = INT64_MIN;
        params[1] = INT64_MAX;
        params[2] = INT64_MAX;
        CHECK(teal_execute_rows(top, params, 3, prune, BUDGET, &rows) == TEAL_OK);
        CHECK(rows.row_count == 8 && rows.rows[7].nulls == 2 && rows.rows[7].values[0] == 1);
        teal_rows_destroy(&rows);
    }
    teal_rows first, second;
    params[2] = 2;
    CHECK(teal_execute_rows(top, params, 3, true, BUDGET, &first) == TEAL_OK);
    params[0] = 3;
    CHECK(teal_execute_rows(top, params, 3, true, BUDGET, &second) == TEAL_OK);
    teal_release(scalar);
    teal_release(group);
    teal_release(top);
    teal_table_destroy(table);
    CHECK(first.rows[0].values[1] == INT64_MAX && first.rows[1].values[0] == -1);
    CHECK(second.rows[0].values[0] == 3 && second.rows[1].values[0] == 5);
    teal_rows_destroy(&first);
    teal_rows_destroy(&second);
    teal_rows_destroy(&second);
    teal_rows_destroy(NULL);
}

static void high_cardinality(void) {
    enum { N = 32769 };
    int64_t *keys = malloc(sizeof(int64_t) * N);
    int64_t *values = malloc(sizeof(int64_t) * N);
    CHECK(keys && values);
    for (int i = 0; i < N; ++i) {
        keys[i] = (int64_t)(N - i - 1) * 65536;
        values[i] = i - 7;
    }
    teal_table *table = NULL;
    CHECK(teal_table_create((teal_column){keys, NULL}, (teal_column){values, NULL},
                            N, TEAL_DEFAULT_BLOCK_ROWS, &table) == TEAL_OK);
    teal_statement *s = prepare(table, "SELECT event_id, CAST(SUM(amount) AS BIGINT) "
                                       "FROM events GROUP BY event_id");
    teal_statement *top = prepare(table, TOP);
    teal_rows rows;
    CHECK(teal_execute_rows(s, NULL, 0, true, 4096, &rows) == TEAL_RESOURCE_LIMIT);
    CHECK(!rows.rows && !rows.row_count);
    CHECK(teal_execute_rows(s, NULL, 0, true, BUDGET, &rows) == TEAL_OK);
    CHECK(rows.row_count == N && rows.rows_matched == N && rows.blocks_total == 3);
    for (int64_t i = 0; i < N; ++i) {
        CHECK(rows.rows[i].values[0] == i * 65536 && rows.rows[i].values[1] == N - i - 8);
    }
    teal_rows_destroy(&rows);
    int64_t bounds[] = {0, INT64_MAX, 10};
    for (int prune = 0; prune < 2; ++prune) {
        CHECK(teal_execute_rows(top, bounds, 3, prune, 10 * sizeof(teal_row), &rows) == TEAL_OK);
        CHECK(rows.row_count == 10 && rows.rows_matched == N);
        for (int i = 0; i < 10; ++i)
            CHECK(rows.rows[i].values[0] == i * 65536 && rows.rows[i].values[1] == N - i - 8);
        teal_rows_destroy(&rows);
    }
    teal_release(top);
    teal_release(s);
    teal_table_destroy(table);
    free(values);
    free(keys);
}

typedef struct {
    const teal_statement *group;
    const teal_statement *top;
    int index;
    bool passed;
} worker;

static void *read_shared(void *arg) {
    worker *w = arg;
    for (int i = 0; i < 64; ++i) {
        int64_t lo = (i * 13 + w->index * 37) % 800;
        int64_t k = 1 + (i + w->index) % 10;
        int64_t args[] = {lo, lo + 100, k};
        bool prune = (w->index + i) % 2 != 0;
        teal_rows rows;
        if (teal_execute_rows(w->group, args, 2, prune, BUDGET, &rows) != TEAL_OK) return NULL;
        bool ok = rows.row_count == 2 && rows.rows_matched == 100;
        for (int j = 0; ok && j < 2; ++j) {
            int64_t first = lo + (lo % 2 != j);
            ok = rows.rows[j].values[0] == j && rows.rows[j].values[1] == 50 * (first + 49)
                 && rows.rows[j].values[2] == 50 && rows.rows[j].values[3] == 50;
        }
        teal_rows_destroy(&rows);
        if (!ok || teal_execute_rows(w->top, args, 3, prune, BUDGET, &rows) != TEAL_OK) return NULL;
        ok = rows.row_count == (size_t)k && rows.rows_matched == 100;
        for (int64_t j = 0; ok && j < k; ++j)
            ok = rows.rows[j].values[0] == lo + 99 - j && rows.rows[j].values[1] == lo + 99 - j;
        teal_rows_destroy(&rows);
        if (!ok) return NULL;
    }
    w->passed = true;
    return NULL;
}

static void shared_statements(void) {
    enum { N = 1024, READERS = 16 };
    int64_t values[N];
    for (int i = 0; i < N; ++i) values[i] = i;
    teal_column column = {values, NULL};
    teal_table *t = NULL;
    CHECK(teal_table_create(column, column, N, 17, &t) == TEAL_OK);
    teal_statement *group = prepare(t, GROUP);
    teal_statement *top = prepare(t, TOP);
    worker workers[READERS];
    pthread_t threads[READERS];
    for (int i = 0; i < READERS; ++i) {
        workers[i] = (worker){group, top, i, false};
        CHECK(!pthread_create(&threads[i], NULL, read_shared, &workers[i]));
    }
    for (int i = 0; i < READERS; ++i) {
        CHECK(!pthread_join(threads[i], NULL));
        CHECK(workers[i].passed);
    }
    teal_release(top);
    teal_release(group);
    teal_table_destroy(t);
}

int main(void) {
    reuse();
    high_cardinality();
    shared_statements();
    printf("Teal multi-row tests passed (%zu assertions)\n", checks);
    return 0;
}
