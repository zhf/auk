#include "auk.h"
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

static bool check_sum(const auk_snapshot *s, size_t rows, int64_t expected) {
    auk_statement *stmt = NULL;
    const auk_table *t = auk_snapshot_table(s);
    if (auk_snapshot_info(s).rows != rows ||
        auk_prepare(t, sum_sql, sizeof(sum_sql) - 1, &stmt, NULL) != AUK_OK) return false;
    int64_t range[] = {INT64_MIN, INT64_MAX};
    bool ok = true;
    for (int prune = 0; prune < 2; ++prune) {
        auk_result r;
        if (auk_execute(stmt, range, 2, prune, &r) != AUK_OK || r.is_null != (rows == 0) ||
            (!r.is_null && r.value != expected) || (!prune && r.rows_scanned != rows)) ok = false;
    }
    auk_release(stmt);
    return ok;
}

static void lifecycle(const char *path, const char *dest) {
    auk_db *db = NULL, *other = NULL;
    auk_snapshot *empty, *first, *both, *copy;
    auk_error error;
    CHECK(auk_db_open(path, true, &db, &error) == AUK_IO && !db && error.message);
    CHECK(auk_db_open(NULL, true, &db, NULL) == AUK_INVALID);
    CHECK(auk_db_create(path, NULL, 0, &db, NULL) == AUK_INVALID);
    CHECK(auk_db_create(path, NULL, SIZE_MAX, &db, NULL) == AUK_INVALID);
    CHECK(auk_db_create(path, NULL, 3, &db, &error) == AUK_OK && !error.message);
    CHECK(auk_db_open(path, false, &other, NULL) == AUK_BUSY && !other);
    CHECK(auk_db_create(path, NULL, 3, &other, NULL) == AUK_EXISTS && !other);
    CHECK(auk_db_append(db, NULL, NULL) == AUK_INVALID);
    CHECK(auk_db_snapshot(db, NULL) == AUK_INVALID);
    CHECK(auk_db_snapshot(NULL, &empty) == AUK_INVALID && !empty);
    CHECK(auk_db_snapshot(db, &empty) == AUK_OK && check_sum(empty, 0, 0));
    CHECK(auk_snapshot_info(empty).generation == 1 && !auk_snapshot_info(empty).segments);

    int64_t ids[] = {INT64_MIN, 2, 3, 4, 5, INT64_MAX, 7};
    int64_t values[] = {INT64_MAX, 1, -1, INT64_MIN, 27, 78, 9};
    uint8_t vk[] = {0x6f}, va[] = {0x77};
    auk_table *batch;
    CHECK(auk_table_create((auk_column){ids, vk}, (auk_column){values, va}, 7, 2, &batch) == AUK_OK);
    CHECK(auk_db_append(db, batch, &error) == AUK_OK);
    auk_table_destroy(batch);
    values[0] = 0;
    CHECK(auk_db_snapshot(db, &first) == AUK_OK);
    CHECK(auk_snapshot_info(first).generation == 2 && auk_snapshot_info(first).segments == 3);
    auk_statement *stmt;
    CHECK(auk_prepare(auk_snapshot_table(first), sum_sql, sizeof(sum_sql)-1, &stmt, NULL) == AUK_OK);
    int64_t bounds[] = {INT64_MIN, 4};
    auk_result result;
    CHECK(auk_execute(stmt, bounds, 2, true, &result) == AUK_OK && result.value == INT64_MAX);
    CHECK(result.rows_matched == 3 && result.blocks_skipped == 2 && result.rows_scanned == 3);
    bounds[1] = INT64_MAX;
    CHECK(auk_execute(stmt, bounds, 2, true, &result) == AUK_OVERFLOW);
    int64_t second_ids[] = {0, 2}, second_values[] = {-9, -6};
    CHECK(auk_table_create((auk_column){second_ids, NULL}, (auk_column){second_values, NULL},
                            2, 1, &batch) == AUK_OK);
    CHECK(auk_db_append(db, batch, &error) == AUK_OK);
    CHECK(auk_db_snapshot(db, &both) == AUK_OK && check_sum(both, 9, INT64_MAX - 6));
    CHECK(auk_snapshot_info(both).generation == 3 && auk_snapshot_info(both).segments == 4);
    CHECK(auk_db_compact(db, path, &error) == AUK_EXISTS);
    CHECK(auk_db_compact(db, dest, &error) == AUK_OK);
    auk_db_close(db);
    CHECK(auk_db_open(dest, false, &db, &error) == AUK_OK);
    CHECK(auk_db_append(db, batch, &error) == AUK_READ_ONLY);
    CHECK(auk_db_snapshot(db, &copy) == AUK_OK);
    CHECK(auk_snapshot_info(copy).generation == 1 && auk_snapshot_info(copy).segments == 3);
    CHECK(auk_snapshot_info(copy).block_rows == 3 && check_sum(copy, 9, INT64_MAX - 6));
    auk_db_close(db);
    auk_snapshot_release(copy);
    CHECK(auk_db_open(path, true, &db, &error) == AUK_OK);
    CHECK(auk_db_snapshot(db, &copy) == AUK_OK && check_sum(copy, 9, INT64_MAX - 6));
    CHECK(auk_snapshot_info(copy).generation == 3 && !auk_snapshot_info(copy).recovered);
    auk_db_close(db);
    auk_table_destroy(batch);
    CHECK(check_sum(empty, 0, 0));
    CHECK(check_sum(both, 9, INT64_MAX - 6));
    bounds[1] = 4;
    CHECK(auk_execute(stmt, bounds, 2, false, &result) == AUK_OK && result.value == INT64_MAX);
    auk_release(stmt);
    auk_snapshot_release(empty);
    auk_snapshot_release(first);
    auk_snapshot_release(both);
    auk_snapshot_release(copy);
    auk_snapshot_release(NULL);
    auk_db_close(NULL);
    CHECK(!auk_snapshot_table(NULL) && !auk_snapshot_info(NULL).generation);
    CHECK(remove(path) == 0 && remove(dest) == 0);
}

enum { READERS = 8, BATCHES = 12 };
typedef struct {
    auk_db *db;
    pthread_mutex_t mutex;
    pthread_cond_t gate;
    size_t ready;
    size_t published;
} shared;

static void *reader(void *arg) {
    shared *state = arg;
    bool ok = true;
    for (size_t i = 0; i < BATCHES; ++i) {
        auk_snapshot *s = NULL;
        if (auk_db_snapshot(state->db, &s) != AUK_OK || auk_snapshot_info(s).generation != i+1)
            ok = false;
        pthread_mutex_lock(&state->mutex);
        ++state->ready;
        pthread_cond_broadcast(&state->gate);
        pthread_mutex_unlock(&state->mutex);
        /* Other readers and the writer may run concurrently with these pins. */
        for (int j = 0; j < 8; ++j) {
            auk_snapshot *live = NULL;
            if (auk_db_snapshot(state->db, &live) != AUK_OK) ok = false;
            size_t rows = (size_t)(auk_snapshot_info(live).generation - 1);
            if ((rows != i && rows != i+1) || !check_sum(live, rows, (int64_t)rows)) ok = false;
            auk_snapshot_release(live);
        }
        pthread_mutex_lock(&state->mutex);
        while (state->published <= i) pthread_cond_wait(&state->gate, &state->mutex);
        pthread_mutex_unlock(&state->mutex);
        if (!check_sum(s, i, (int64_t)i)) ok = false;
        auk_snapshot_release(s);
    }
    return ok ? NULL : arg;
}

static void concurrent(const char *path) {
    shared state = {0};
    CHECK(auk_db_create(path, NULL, 8, &state.db, NULL) == AUK_OK);
    CHECK(!pthread_mutex_init(&state.mutex, NULL));
    CHECK(!pthread_cond_init(&state.gate, NULL));
    pthread_t threads[READERS];
    for (int i = 0; i < READERS; ++i)
        CHECK(!pthread_create(&threads[i], NULL, reader, &state));
    int64_t value = 1;
    auk_column col = {&value, NULL};
    auk_table *batch;
    CHECK(auk_table_create(col, col, 1, 1, &batch) == AUK_OK);
    for (size_t i = 0; i < BATCHES; ++i) {
        pthread_mutex_lock(&state.mutex);
        while (state.ready != READERS) pthread_cond_wait(&state.gate, &state.mutex);
        state.ready = 0;
        pthread_mutex_unlock(&state.mutex);
        CHECK(auk_db_append(state.db, batch, NULL) == AUK_OK);
        pthread_mutex_lock(&state.mutex);
        ++state.published;
        pthread_cond_broadcast(&state.gate);
        pthread_mutex_unlock(&state.mutex);
    }
    for (int i = 0; i < READERS; ++i) {
        void *ret = NULL;
        CHECK(!pthread_join(threads[i], &ret) && !ret);
    }
    auk_table_destroy(batch);
    auk_db_close(state.db);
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
    auk_table *batch;
    CHECK(auk_table_create((auk_column){ids, valid}, (auk_column){amounts, valid},
                            N, 9, &batch) == AUK_OK);
    const size_t sizes[] = {1, 3, 7, 8, 16, 23, 73, 129};
    for (size_t j = 0; j < sizeof(sizes)/sizeof(*sizes); ++j) {
        auk_db *db;
        auk_snapshot *a, *b;
        CHECK(auk_db_create(path, batch, sizes[j], &db, NULL) == AUK_OK);
        CHECK(auk_db_snapshot(db, &a) == AUK_OK);
        const auk_table *old = auk_snapshot_table(a);
        CHECK(auk_db_append(db, old, NULL) == AUK_OK);
        CHECK(auk_db_snapshot(db, &b) == AUK_OK);
        const auk_table *next = auk_snapshot_table(b);
        for (size_t k = 0; k < old->blocks; ++k) {
            bool complete = k < N / sizes[j];
            CHECK((old->chunks[k] == next->chunks[k]) == complete);
        }
        auk_db_close(db);
        CHECK(auk_db_open(path, false, &db, NULL) == AUK_OK);
        auk_snapshot *restored;
        CHECK(auk_db_snapshot(db, &restored) == AUK_OK);
        auk_db_close(db);
        const auk_table *tables[] = {old, next, auk_snapshot_table(restored)};
        for (int v = 0; v < 3; ++v) {
            auk_range_plan plan;
            CHECK(auk_prepare_range(tables[v], AUK_SUM_AMOUNT, &plan) == AUK_OK);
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
                    auk_result r;
                    CHECK(auk_execute_range(&plan, lo, lo+5, prune, &r) == AUK_OK);
                    CHECK(r.rows_matched == count * (v ? 2u : 1u) && r.is_null == !count);
                    CHECK(!count || r.value == total * (v ? 2 : 1));
                }
            }
        }
        auk_snapshot_release(restored);
        auk_snapshot_release(a);
        auk_snapshot_release(b);
        CHECK(!remove(path));
    }
    auk_table_destroy(batch);
}

/* Simulate a process ignoring the advisory lock between open and append. */
static void changed_base(const char *path) {
    int64_t value = 1;
    auk_column col = {&value, NULL};
    auk_table *batch;
    CHECK(auk_table_create(col, col, 1, 1, &batch) == AUK_OK);
    for (int mode = 0; mode < 3; ++mode) {
        auk_db *db;
        CHECK(auk_db_create(path, batch, 8, &db, NULL) == AUK_OK);
        FILE *f = fopen(path, mode == 0 ? "wb" : "r+b");
        CHECK(f != NULL);
        if (mode == 1) CHECK(fputc(0, f) == 0);
        if (mode == 2) CHECK(!fseek(f, -1, SEEK_END) && fputc(42, f) == 42);
        CHECK(!fclose(f));
        CHECK(auk_db_append(db, batch, NULL) == AUK_CORRUPT);
        auk_snapshot *pin;
        CHECK(auk_db_snapshot(db, &pin) == AUK_OK && check_sum(pin, 1, 1));
        auk_snapshot_release(pin);
        auk_db_close(db);
        CHECK(!remove(path));
    }
    auk_table_destroy(batch);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    char path[512], copy[512];
    CHECK(snprintf(path, sizeof(path), "%s/native-%ld.auk", argv[1], (long)getpid()) < 512);
    CHECK(snprintf(copy, sizeof(copy), "%s/copy-%ld.auk", argv[1], (long)getpid()) < 512);
    lifecycle(path, copy);
    concurrent(path);
    shared_blocks(path);
    changed_base(path);
    printf("Auk storage tests passed (%zu assertions)\n", checks);
    return 0;
}
