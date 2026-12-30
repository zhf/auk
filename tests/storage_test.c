#include "teal.h"
#include "../src/internal.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

static const char sum_sql[] = "SELECT CAST(SUM(amount) AS BIGINT) FROM events "
                              "WHERE event_id >= ? AND event_id < ?";

static bool check_sum(const teal_snapshot *s, size_t rows, int64_t expected) {
    teal_statement *stmt = NULL;
    const teal_table *t = teal_snapshot_table(s);
    if (teal_snapshot_info(s).rows != rows ||
        teal_prepare(t, sum_sql, sizeof(sum_sql) - 1, &stmt, NULL) != TEAL_OK) return false;
    int64_t range[] = {INT64_MIN, INT64_MAX};
    bool ok = true;
    for (int prune = 0; prune < 2; ++prune) {
        teal_result r;
        if (teal_execute(stmt, range, 2, prune, &r) != TEAL_OK || r.is_null != (rows == 0) ||
            (!r.is_null && r.value != expected) || (!prune && r.rows_scanned != rows)) ok = false;
    }
    teal_release(stmt);
    return ok;
}

static void lifecycle(const char *path, const char *dest) {
    teal_db *db = NULL, *other = NULL;
    teal_snapshot *empty, *first, *both, *copy;
    teal_error error;
    CHECK(teal_db_open(path, true, &db, &error) == TEAL_IO && !db && error.message);
    CHECK(teal_db_open(NULL, true, &db, NULL) == TEAL_INVALID);
    CHECK(teal_db_create(path, NULL, 0, &db, NULL) == TEAL_INVALID);
    CHECK(teal_db_create(path, NULL, SIZE_MAX, &db, NULL) == TEAL_INVALID);
    CHECK(teal_db_create(path, NULL, 3, &db, &error) == TEAL_OK && !error.message);
    CHECK(teal_db_open(path, false, &other, NULL) == TEAL_BUSY && !other);
    CHECK(teal_db_create(path, NULL, 3, &other, NULL) == TEAL_EXISTS && !other);
    CHECK(teal_db_append(db, NULL, NULL) == TEAL_INVALID);
    CHECK(teal_db_snapshot(db, NULL) == TEAL_INVALID);
    CHECK(teal_db_snapshot(NULL, &empty) == TEAL_INVALID && !empty);
    CHECK(teal_db_snapshot(db, &empty) == TEAL_OK && check_sum(empty, 0, 0));
    CHECK(teal_snapshot_info(empty).generation == 1 && !teal_snapshot_info(empty).segments);

    int64_t ids[] = {INT64_MIN, 2, 3, 4, 5, INT64_MAX, 7};
    int64_t values[] = {INT64_MAX, 1, -1, INT64_MIN, 27, 78, 9};
    uint8_t vk[] = {0x6f}, va[] = {0x77};
    teal_table *batch;
    CHECK(teal_table_create((teal_column){ids, vk}, (teal_column){values, va}, 7, 2, &batch) == TEAL_OK);
    CHECK(teal_db_append(db, batch, &error) == TEAL_OK);
    teal_table_destroy(batch);
    values[0] = 0;
    CHECK(teal_db_snapshot(db, &first) == TEAL_OK);
    CHECK(teal_snapshot_info(first).generation == 2 && teal_snapshot_info(first).segments == 3);
    teal_statement *stmt;
    CHECK(teal_prepare(teal_snapshot_table(first), sum_sql, sizeof(sum_sql)-1, &stmt, NULL) == TEAL_OK);
    int64_t bounds[] = {INT64_MIN, 4};
    teal_result result;
    CHECK(teal_execute(stmt, bounds, 2, true, &result) == TEAL_OK && result.value == INT64_MAX);
    CHECK(result.rows_matched == 3 && result.blocks_skipped == 2 && result.rows_scanned == 3);
    bounds[1] = INT64_MAX;
    CHECK(teal_execute(stmt, bounds, 2, true, &result) == TEAL_OVERFLOW);
    int64_t second_ids[] = {0, 2}, second_values[] = {-9, -6};
    CHECK(teal_table_create((teal_column){second_ids, NULL}, (teal_column){second_values, NULL},
                            2, 1, &batch) == TEAL_OK);
    CHECK(teal_db_append(db, batch, &error) == TEAL_OK);
    CHECK(teal_db_snapshot(db, &both) == TEAL_OK && check_sum(both, 9, INT64_MAX - 6));
    CHECK(teal_snapshot_info(both).generation == 3 && teal_snapshot_info(both).segments == 4);
    CHECK(teal_db_compact(db, path, &error) == TEAL_EXISTS);
    CHECK(teal_db_compact(db, dest, &error) == TEAL_OK);
    teal_db_close(db);
    CHECK(teal_db_open(dest, false, &db, &error) == TEAL_OK);
    CHECK(teal_db_append(db, batch, &error) == TEAL_READ_ONLY);
    CHECK(teal_db_snapshot(db, &copy) == TEAL_OK);
    CHECK(teal_snapshot_info(copy).generation == 1 && teal_snapshot_info(copy).segments == 3);
    CHECK(teal_snapshot_info(copy).block_rows == 3 && check_sum(copy, 9, INT64_MAX - 6));
    teal_db_close(db);
    teal_snapshot_release(copy);
    CHECK(teal_db_open(path, true, &db, &error) == TEAL_OK);
    CHECK(teal_db_snapshot(db, &copy) == TEAL_OK && check_sum(copy, 9, INT64_MAX - 6));
    CHECK(teal_snapshot_info(copy).generation == 3 && !teal_snapshot_info(copy).recovered);
    teal_db_close(db);
    teal_table_destroy(batch);
    CHECK(check_sum(empty, 0, 0));
    CHECK(check_sum(both, 9, INT64_MAX - 6));
    bounds[1] = 4;
    CHECK(teal_execute(stmt, bounds, 2, false, &result) == TEAL_OK && result.value == INT64_MAX);
    teal_release(stmt);
    teal_snapshot_release(empty);
    teal_snapshot_release(first);
    teal_snapshot_release(both);
    teal_snapshot_release(copy);
    teal_snapshot_release(NULL);
    teal_db_close(NULL);
    CHECK(!teal_snapshot_table(NULL) && !teal_snapshot_info(NULL).generation);
    CHECK(remove(path) == 0 && remove(dest) == 0);
}

enum { READERS = 8, BATCHES = 12 };
typedef struct {
    teal_db *db;
    pthread_mutex_t mutex;
    pthread_cond_t gate;
    size_t ready;
    size_t published;
} shared;

static void *reader(void *arg) {
    shared *state = arg;
    bool ok = true;
    for (size_t i = 0; i < BATCHES; ++i) {
        teal_snapshot *s = NULL;
        if (teal_db_snapshot(state->db, &s) != TEAL_OK || teal_snapshot_info(s).generation != i+1)
            ok = false;
        pthread_mutex_lock(&state->mutex);
        ++state->ready;
        pthread_cond_broadcast(&state->gate);
        pthread_mutex_unlock(&state->mutex);
        /* Other readers and the writer may run concurrently with these pins. */
        for (int j = 0; j < 8; ++j) {
            teal_snapshot *live = NULL;
            if (teal_db_snapshot(state->db, &live) != TEAL_OK) ok = false;
            size_t rows = (size_t)(teal_snapshot_info(live).generation - 1);
            if ((rows != i && rows != i+1) || !check_sum(live, rows, (int64_t)rows)) ok = false;
            teal_snapshot_release(live);
        }
        pthread_mutex_lock(&state->mutex);
        while (state->published <= i) pthread_cond_wait(&state->gate, &state->mutex);
        pthread_mutex_unlock(&state->mutex);
        if (!check_sum(s, i, (int64_t)i)) ok = false;
        teal_snapshot_release(s);
    }
    return ok ? NULL : arg;
}

static void concurrent(const char *path) {
    shared state = {0};
    CHECK(teal_db_create(path, NULL, 8, &state.db, NULL) == TEAL_OK);
    CHECK(!pthread_mutex_init(&state.mutex, NULL));
    CHECK(!pthread_cond_init(&state.gate, NULL));
    pthread_t threads[READERS];
    for (int i = 0; i < READERS; ++i)
        CHECK(!pthread_create(&threads[i], NULL, reader, &state));
    int64_t value = 1;
    teal_column col = {&value, NULL};
    teal_table *batch;
    CHECK(teal_table_create(col, col, 1, 1, &batch) == TEAL_OK);
    for (size_t i = 0; i < BATCHES; ++i) {
        pthread_mutex_lock(&state.mutex);
        while (state.ready != READERS) pthread_cond_wait(&state.gate, &state.mutex);
        state.ready = 0;
        pthread_mutex_unlock(&state.mutex);
        CHECK(teal_db_append(state.db, batch, NULL) == TEAL_OK);
        pthread_mutex_lock(&state.mutex);
        ++state.published;
        pthread_cond_broadcast(&state.gate);
        pthread_mutex_unlock(&state.mutex);
    }
    for (int i = 0; i < READERS; ++i) {
        void *ret = NULL;
        CHECK(!pthread_join(threads[i], &ret) && !ret);
    }
    teal_table_destroy(batch);
    teal_db_close(state.db);
    pthread_cond_destroy(&state.gate);
    pthread_mutex_destroy(&state.mutex);
    CHECK(!remove(path));
}

static void shared_blocks(const char *path) {
    enum { N = 73 };
    int64_t ids[N], amounts[N];
    uint8_t valid[(N + 7) / 8] = {0};
    for (size_t i = 0; i < N; ++i) {
        ids[i] = (int64_t)i - 36;
        amounts[i] = (int64_t)i * 3 - 100;
        if (i % 7 != 0) valid[i / 8] |= (uint8_t)(1u << (i % 8));
    }
    teal_table *batch;
    CHECK(teal_table_create((teal_column){ids, valid}, (teal_column){amounts, valid},
                            N, 9, &batch) == TEAL_OK);
    const size_t sizes[] = {1, 3, 7, 8, 16, 23, 73, 129};
    for (size_t j = 0; j < sizeof(sizes)/sizeof(*sizes); ++j) {
        teal_db *db;
        teal_snapshot *a, *b;
        CHECK(teal_db_create(path, batch, sizes[j], &db, NULL) == TEAL_OK);
        CHECK(teal_db_snapshot(db, &a) == TEAL_OK);
        const teal_table *old = teal_snapshot_table(a);
        CHECK(teal_db_append(db, old, NULL) == TEAL_OK);
        CHECK(teal_db_snapshot(db, &b) == TEAL_OK);
        const teal_table *next = teal_snapshot_table(b);
        for (size_t k = 0; k < old->blocks; ++k) {
            bool complete = k < N / sizes[j];
            CHECK((old->chunks[k] == next->chunks[k]) == complete);
        }
        teal_db_close(db);
        CHECK(teal_db_open(path, false, &db, NULL) == TEAL_OK);
        teal_snapshot *restored;
        CHECK(teal_db_snapshot(db, &restored) == TEAL_OK);
        teal_db_close(db);
        const teal_table *tables[] = {old, next, teal_snapshot_table(restored)};
        for (int v = 0; v < 3; ++v) {
            teal_range_plan plan;
            CHECK(teal_prepare_range(tables[v], TEAL_SUM_AMOUNT, &plan) == TEAL_OK);
            for (int lo = -39; lo <= 39; lo += 3) {
                int64_t total = 0;
                size_t count = 0;
                for (size_t i = 0; i < N; ++i) {
                    if (i % 7 && ids[i] >= lo && ids[i] < lo + 5) {
                        total += amounts[i];
                        ++count;
                    }
                }
                for (int prune = 0; prune < 2; ++prune) {
                    teal_result r;
                    CHECK(teal_execute_range(&plan, lo, lo+5, prune, &r) == TEAL_OK);
                    CHECK(r.rows_matched == count * (v ? 2u : 1u) && r.is_null == !count);
                    CHECK(!count || r.value == total * (v ? 2 : 1));
                }
            }
        }
        teal_snapshot_release(restored);
        teal_snapshot_release(a);
        teal_snapshot_release(b);
        CHECK(!remove(path));
    }
    teal_table_destroy(batch);
}

/* Simulate a process ignoring the advisory lock between open and append. */
static void changed_base(const char *path) {
    int64_t value = 1;
    teal_column col = {&value, NULL};
    teal_table *batch;
    CHECK(teal_table_create(col, col, 1, 1, &batch) == TEAL_OK);
    for (int mode = 0; mode < 3; ++mode) {
        teal_db *db;
        CHECK(teal_db_create(path, batch, 8, &db, NULL) == TEAL_OK);
        FILE *f = fopen(path, mode == 0 ? "wb" : "r+b");
        CHECK(f != NULL);
        if (mode == 1) CHECK(fputc(0, f) == 0);
        if (mode == 2) CHECK(!fseek(f, -1, SEEK_END) && fputc(42, f) == 42);
        CHECK(!fclose(f));
        CHECK(teal_db_append(db, batch, NULL) == TEAL_CORRUPT);
        teal_snapshot *pin;
        CHECK(teal_db_snapshot(db, &pin) == TEAL_OK && check_sum(pin, 1, 1));
        teal_snapshot_release(pin);
        teal_db_close(db);
        CHECK(!remove(path));
    }
    teal_table_destroy(batch);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    char path[512], copy[512];
    CHECK(snprintf(path, sizeof(path), "%s/native-%ld.teal", argv[1], (long)getpid()) < 512);
    CHECK(snprintf(copy, sizeof(copy), "%s/copy-%ld.teal", argv[1], (long)getpid()) < 512);
    lifecycle(path, copy);
    concurrent(path);
    shared_blocks(path);
    changed_base(path);
    printf("Teal storage tests passed (%zu assertions)\n", checks);
    return 0;
}
