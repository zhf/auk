/* With no arguments run the original small FTLC benchmark. The comparison
 * also compiles this client once against the pinned upstream header, loading
 * one provider per process. Verification is outside the timed loops. */
#define _POSIX_C_SOURCE 200809L
#include "api_client.h"

#ifndef TEAL_API_CALLS
#define TEAL_API_CALLS 200
#endif
enum { BASE = 8192, LARGE = 1048576, WARM = 20, N = TEAL_API_CALLS };
_Static_assert(N > 0 && N <= 10000, "API calls must be between 1 and 10000");

static void emit(const char *what, int n, uint64_t ns, int smoke) {
    check(ns > 0, "interval");
    if (smoke)
        printf("%s,%d,256,%d,%d,%" PRIu64 ",%.2f\n", what, BASE, WARM, n, ns, n * 1e9 / (double)ns);
    else
        printf("%s,%d,%" PRIu64 "\n", what, n, ns);
    fflush(stdout);
}
static void populate(duckdb_connection c, int smoke) {
    setup(c, "CREATE TABLE events(id INTEGER, amount INTEGER)");
    duckdb_prepared_statement stmt = prepare(c, "INSERT INTO events VALUES (?,?)");
    uint64_t begin = 0;
    for (int i = 0; i < BASE; i++) {
        if (i == 192)
            begin = now();
        check(!duckdb_bind_int32(stmt, 1, i) && !duckdb_bind_int32(stmt, 2, i % 1009 + 1),
              "insert bind");
        check(!duckdb_execute_prepared(stmt, NULL), "insert");
    }
    if (!smoke)
        emit("insert_single", BASE - 192, now() - begin, 0);
    duckdb_destroy_prepare(&stmt);
}
static void verify(duckdb_connection c, int n) {
    duckdb_result r = {0};
    duckdb_state rc = duckdb_query(
        c, n == BASE ? "SELECT id,amount FROM events" : "SELECT event_id,amount FROM big", &r);
    check(!rc, duckdb_result_error(&r));
    check(duckdb_row_count(&r) == (idx_t)n && duckdb_column_count(&r) == 2, "loaded shape");
    for (int i = 0; i < n; i++) {
        check(!duckdb_value_is_null(&r, 0, i) && !duckdb_value_is_null(&r, 1, i) &&
                  duckdb_value_int64(&r, 0, i) == i && duckdb_value_int64(&r, 1, i) == i % 1009 + 1,
              "loaded values");
    }
    duckdb_destroy_result(&r);
}
static void measure(duckdb_connection c, const char *name, const char *sql, int rows, int width,
                    int trial) {
    int smoke = trial == 0;
    int lo[WARM + N];
    int64_t expect[WARM + N] = {0}, actual[WARM + N];
    uint32_t seed = 379u + 8651u * trial;
    for (int i = 0; i < WARM + N; ++i) {
        seed = seed * 1664525u + 1013904223u;
        lo[i] = rows == LARGE ? (int)(seed % (LARGE - width + 1)) : (i * 7919) % (BASE - width + 1);
        if (!rows)
            expect[i] = 2 * lo[i] + width;
        else
            for (int j = lo[i]; j < lo[i] + width; ++j)
                expect[i] += j % 1009 + 1;
    }
    uint64_t begin = 0;
    if (rows == BASE) {
        for (int i = 0; i < WARM + N; ++i) {
            if (i == WARM)
                begin = now();
            duckdb_prepared_statement s = prepare(c, sql);
            duckdb_destroy_prepare(&s);
        }
        emit("prepare_release", N, now() - begin, smoke);
    }
    duckdb_prepared_statement s = prepare(c, sql);
    for (int i = 0; i < WARM + N; ++i) {
        if (i == WARM)
            begin = now();
        int hi = lo[i] + width;
        if (rows == BASE)
            check(!duckdb_bind_int32(s, 1, lo[i]) && !duckdb_bind_int32(s, 2, hi), "i32");
        else
            check(!duckdb_bind_int64(s, 1, lo[i]) && !duckdb_bind_int64(s, 2, hi), "i64");
        duckdb_result r;
        duckdb_state state = duckdb_execute_prepared(s, &r);
        check(!state, duckdb_result_error(&r));
        check(duckdb_column_count(&r) == 1 && duckdb_row_count(&r) == 1 &&
                  duckdb_column_type(&r, 0) == DUCKDB_TYPE_BIGINT && !duckdb_value_is_null(&r, 0, 0),
              "shape");
        actual[i] = duckdb_value_int64(&r, 0, 0);
        duckdb_destroy_result(&r);
    }
    uint64_t elapsed = now() - begin;
    for (int i = 0; i < WARM + N; ++i)
        check(actual[i] == expect[i], "query result");
    emit(name, N, elapsed, smoke);
    duckdb_destroy_prepare(&s);
}
int run_trial(int trial, int defaults) {
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    duckdb_config cfg = NULL;
    check(!duckdb_create_config(&cfg), "config");
    if (!defaults)
        check(!duckdb_set_config(cfg, "threads", "1"), "threads");
    check(!duckdb_open_ext(NULL, &db, cfg, NULL) && !duckdb_connect(db, &c), "open");
    duckdb_destroy_config(&cfg);
    populate(c, trial == 0);
    const char *small = "SELECT SUM(amount)::BIGINT AS total FROM events WHERE id >= ? AND id < ?";
    if (!trial) {
        puts("phase,rows,width,warmups,checks,monotonic_ns,qps");
        measure(c, "bind_execute_fetch_destroy", small, BASE, 256, trial);
        duckdb_disconnect(&c);
        duckdb_close(&db);
        return 0;
    }
    verify(c, BASE);
    measure(c, "scalar", "SELECT ?::BIGINT + ?::BIGINT AS total", 0, 256, trial);
    measure(c, "range_8192", small, BASE, 256, trial);
    setup(c, "CREATE TABLE big AS SELECT id::BIGINT AS event_id, amount::BIGINT AS amount FROM events "
             "ORDER BY id");
    for (int n = BASE; n < LARGE; n *= 2) {
        char sql[192];
        snprintf(sql, sizeof(sql),
                 "INSERT INTO big SELECT event_id+%d,(event_id+%d)%%1009+1 FROM big ORDER BY event_id",
                 n, n);
        setup(c, sql);
    }
    verify(c, LARGE);
    measure(c, "range_1048576",
            "SELECT CAST(SUM(amount) AS BIGINT) FROM big WHERE event_id >= ? AND event_id < ?", LARGE,
            4096, trial);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    return 0;
}
#ifndef SHARED_CLIENT
int main(int argc, char **argv) {
    return run_trial(argc > 1 ? atoi(argv[1]) : 0, 0);
}
#endif
