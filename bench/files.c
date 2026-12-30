/* The caller stages identical files for both builds in a scratch directory.
 * Measure materialization separately from prepared in-memory reads. */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef WITH_DUCKDB
#include "reference/baseline/duckdb.h"
#else
#include "../src/internal.h"
#endif

enum { KEYS = 65536, REPEATS = 16, WARM = 2, SAMPLES = 10 };

static void check(int ok, const char *message) {
    if (!ok) {
        fprintf(stderr, "file benchmark failed: %s\n", message ? message : "unexpected error");
        exit(EXIT_FAILURE);
    }
}

static uint64_t clock_ns(void) {
    struct timespec t;
    check(!clock_gettime(CLOCK_MONOTONIC, &t), "clock");
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

#ifdef WITH_DUCKDB
static void setup(duckdb_connection conn, const char *sql) {
    duckdb_result result = {0};
    duckdb_state rc = duckdb_query(conn, sql, &result);
    check(rc == DuckDBSuccess, duckdb_result_error(&result));
    duckdb_destroy_result(&result);
}
#endif

#ifndef WITH_DUCKDB
static void profile_join(const teal_table *right, int trial, const char *codec) {
    uint64_t build = 0, probe = 0;
    for (int i = 0; i < WARM + SAMPLES; ++i) {
        teal_join_index index = {0};
        size_t budget = TEAL_DEFAULT_QUERY_BYTES;
        uint64_t start = clock_ns();
        check(teal_build_join(right, &budget, &index) == TEAL_OK, "build index");
        uint64_t ready = clock_ns();
        int64_t sum = 0;
        for (int j = 0; j < KEYS * REPEATS; ++j) {
            int64_t key = j % KEYS;
            size_t match = teal_find_join(&index, right, key, 0);
            if (match) sum += right->amounts.values[match - 1];
        }
        uint64_t end = clock_ns();
        check(sum == (int64_t)(KEYS / 2) * (KEYS / 2) * REPEATS, "probe sum");
        free(index.heads);
        if (i >= WARM) {
            build += ready - start;
            probe += end - ready;
        }
    }
    printf("teal,%s,%d,build_index,%d,%" PRIu64 "\n", codec, trial, SAMPLES, build);
    printf("teal,%s,%d,probe_index,%d,%" PRIu64 "\n", codec, trial, SAMPLES, probe);
}

static void profile_projection(int trial, const char *codec) {
    for (int j = 0; j < 2; ++j) {
        bool filtered = (trial + j) % 2 == 0;
        teal_input *input;
        teal_error error;
        teal_parquet_stats stats = {0};
        int64_t lo = 523000, hi = lo + 4096;
        uint64_t start = clock_ns();
        teal_status rc = filtered ?
            teal_load_parquet_range("ordered.parquet", 16384, lo, hi, &input, &stats, &error) :
            teal_load_parquet("ordered.parquet", 16384, &input, &error);
        uint64_t elapsed = clock_ns() - start;
        check(rc == TEAL_OK, error.message);
        if (filtered) {
            check(stats.rows_total == KEYS * REPEATS && stats.rows_selected == 4096 &&
                  stats.row_groups == 9 && stats.amount_chunks_skipped == 8, "group selection");
        }
        teal_range_plan plan;
        teal_result result;
        check(teal_prepare_range(teal_input_table(input), TEAL_SUM_AMOUNT, &plan) == TEAL_OK, "prepare");
        int64_t expected = 0;
        for (int64_t i = lo; i < hi; ++i) expected += i % 1009 + 1;
        check(teal_execute_range(&plan, lo, hi, true, &result) == TEAL_OK && !result.is_null &&
              result.value == expected && result.rows_matched == 4096, "ordered result");
        teal_input_destroy(input);
        printf("teal,%s,%d,%s,1,%" PRIu64 "\n", codec, trial,
               filtered ? "ordered_filtered" : "ordered_full", elapsed);
    }
}
#endif

int run_files(int trial, const char *codec) {
#ifdef WITH_DUCKDB
    const char *name = "duckdb";
    duckdb_database db = NULL;
    duckdb_connection conn = NULL;
    check(duckdb_open(NULL, &db) == DuckDBSuccess && duckdb_connect(db, &conn) == DuckDBSuccess, "open");
    setup(conn, "SET threads=1");
    uint64_t start = clock_ns();
    setup(conn, "CREATE TABLE events AS SELECT * FROM read_parquet('events.parquet')");
    setup(conn, "CREATE TABLE lookup AS SELECT * FROM read_parquet('lookup.parquet')");
#else
    const char *name = "teal";
    teal_input *events, *lookup;
    teal_error error;
    uint64_t start = clock_ns();
    teal_status rc = teal_load_parquet("events.parquet", TEAL_DEFAULT_BLOCK_ROWS, &events, &error);
    check(rc == TEAL_OK, error.message);
    rc = teal_load_parquet("lookup.parquet", TEAL_DEFAULT_BLOCK_ROWS, &lookup, &error);
    check(rc == TEAL_OK, error.message);
#endif
    uint64_t elapsed = clock_ns() - start;
    printf("%s,%s,%d,load,1,%" PRIu64 "\n", name, codec, trial, elapsed);
    for (int join = 0; join < 2; ++join) {
        const char *sql = join ?
            "SELECT CAST(SUM(l.amount) AS BIGINT) FROM events e LEFT JOIN lookup l "
            "ON e.event_id=l.event_id WHERE e.event_id>=? AND e.event_id<?" :
            "SELECT CAST(SUM(amount) AS BIGINT) FROM events WHERE event_id>=? AND event_id<?";
#ifdef WITH_DUCKDB
        duckdb_prepared_statement stmt = NULL;
        duckdb_state status = duckdb_prepare(conn, sql, &stmt);
        check(status == DuckDBSuccess, duckdb_prepare_error(stmt));
#else
        teal_statement *stmt;
        rc = teal_prepare_ex(teal_input_table(events), join ? teal_input_table(lookup) : NULL,
                             TEAL_NATIVE, sql, strlen(sql), &stmt, &error);
        check(rc == TEAL_OK, error.message);
#endif
        elapsed = 0;
        for (int i = 0; i < WARM + SAMPLES; ++i) {
            int64_t bounds[] = {i * 13, KEYS - i * 7};
            int64_t expected = 0;
            for (int64_t key = bounds[0]; key < bounds[1]; ++key) {
                int64_t value = join ? (key % 2 == 0 ? key + 1 : 0) : key % 1009 + 1;
                expected += value * REPEATS;
            }
            start = clock_ns();
#ifdef WITH_DUCKDB
            duckdb_result r = {0};
            check(duckdb_bind_int64(stmt, 1, bounds[0]) == DuckDBSuccess &&
                  duckdb_bind_int64(stmt, 2, bounds[1]) == DuckDBSuccess, "bind");
            status = duckdb_execute_prepared(stmt, &r);
            check(status == DuckDBSuccess, duckdb_result_error(&r));
            check(duckdb_row_count(&r) == 1 && duckdb_column_count(&r) == 1 &&
                  duckdb_column_type(&r, 0) == DUCKDB_TYPE_BIGINT &&
                  !duckdb_value_is_null(&r, 0, 0), "result shape");
            int64_t value = duckdb_value_int64(&r, 0, 0);
            duckdb_destroy_result(&r);
#else
            teal_rows r;
            rc = teal_execute_rows(stmt, bounds, 2, true, TEAL_DEFAULT_QUERY_BYTES, &r);
            check(rc == TEAL_OK, teal_status_string(rc));
            check(r.row_count == 1 && r.column_count == 1 && !r.rows[0].nulls, "result shape");
            int64_t value = r.rows[0].values[0];
            teal_rows_destroy(&r);
#endif
            uint64_t duration = clock_ns() - start;
            check(value == expected, "incorrect sum");
            if (i >= WARM) elapsed += duration;
        }
        printf("%s,%s,%d,%s,%d,%" PRIu64 "\n", name, codec, trial,
               join ? "left_join" : "scan", SAMPLES, elapsed);
#ifdef WITH_DUCKDB
        duckdb_destroy_prepare(&stmt);
#else
        teal_release(stmt);
#endif
    }
#ifdef WITH_DUCKDB
    duckdb_disconnect(&conn);
    duckdb_close(&db);
#else
    profile_join(teal_input_table(lookup), trial, codec);
    teal_input_destroy(lookup);
    teal_input_destroy(events);
    profile_projection(trial, codec);
#endif
    fflush(stdout);
    return 0;
}

#ifndef WITH_DUCKDB
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    return run_files(atoi(argv[1]), argv[2]);
}
#endif
