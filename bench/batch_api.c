/* Reuse one statement per workload and vary the range on every call. */
#define _POSIX_C_SOURCE 200809L
#include "api_client.h"
#include <string.h>

#ifndef TEAL_API_CALLS
#define TEAL_API_CALLS 20
#endif

enum { ROWS = 131072, WIDTH = 65536, GROUPS = 32, WARM = 4, N = TEAL_API_CALLS };
_Static_assert(N > 0 && N <= 10000, "batch calls must be between 1 and 10000");

#define FILTER " WHERE f.id >= ? AND f.id < ?"
#define LOOKUP " stores d ON f.store_id = d.k"
static const char *const queries[] = {
    "SELECT SUM(amount * units + 7)::BIGINT FROM facts f" FILTER,
    "SELECT dept, SUM(amount)::BIGINT, COUNT(*) FROM facts f" FILTER " GROUP BY dept ORDER BY dept",
    "SELECT id%32, SUM(amount * units)::BIGINT, COUNT(*) FROM facts f" FILTER
    " GROUP BY id%32 ORDER BY id%32",
    "SELECT SUM(f.amount * d.factor)::BIGINT FROM facts f JOIN" LOOKUP FILTER,
    "SELECT dept, SUM(f.amount * d.factor)::BIGINT, COUNT(*) FROM facts f LEFT JOIN" LOOKUP FILTER
    " GROUP BY dept ORDER BY dept"};
static const char *const names[] = {"expression", "group", "group_expr", "join", "join_group"};

static void populate(duckdb_connection c) {
    setup(c, "CREATE TABLE ids(i BIGINT)");
    setup(c, "INSERT INTO ids VALUES (0)");
    for (int n = 1; n < ROWS; n *= 2) {
        char sql[128];
        snprintf(sql, sizeof(sql), "INSERT INTO ids SELECT i+%d FROM ids ORDER BY i", n);
        setup(c, sql);
    }
    setup(c, "CREATE TABLE facts AS SELECT i AS id, (i*37)%8191 AS store_id, (i*13)%32 AS dept,"
             " (i%1009)-400 AS amount, i%9+1 AS units FROM ids ORDER BY i");
    setup(c, "CREATE TABLE stores AS SELECT i*2 AS k, i%11+1 AS factor FROM ids WHERE i<4096");
}

typedef struct {
    int64_t sum[GROUPS], count[GROUPS];
} answer;

static answer reference(int q, int lo) {
    answer a = {0};
    for (int i = lo; i < lo + WIDTH; i++) {
        int store = (i * 37) % 8191, dept = (i * 13) % GROUPS;
        int amount = i % 1009 - 400, units = i % 9 + 1;
        int group = q == 2 ? i % GROUPS : q == 1 || q == 4 ? dept : 0;
        a.count[group]++;
        if (q >= 3) {
            if (!(store % 2))
                a.sum[group] += amount * ((store / 2) % 11 + 1);
        } else if (q == 1)
            a.sum[group] += amount;
        else
            a.sum[group] += amount * units + (q == 0 ? 7 : 0);
    }
    return a;
}

static answer execute(duckdb_prepared_statement stmt, int lo, int groups) {
    answer a = {0};
    check(!duckdb_bind_int64(stmt, 1, lo) && !duckdb_bind_int64(stmt, 2, lo + WIDTH), "bind");
    duckdb_result r;
    duckdb_state state = duckdb_execute_prepared(stmt, &r);
    check(!state, duckdb_result_error(&r));
    check(duckdb_row_count(&r) == (idx_t)groups && duckdb_column_count(&r) == (groups == 1 ? 1u : 3u),
          "result shape");
    for (int g = 0; g < groups; g++) {
        if (groups != 1) {
            check(!duckdb_value_is_null(&r, 0, g) && duckdb_value_int64(&r, 0, g) == g, "group order");
            check(!duckdb_value_is_null(&r, 2, g), "count");
            a.count[g] = duckdb_value_int64(&r, 2, g);
        }
        check(!duckdb_value_is_null(&r, groups != 1, g), "missing sum");
        a.sum[g] = duckdb_value_int64(&r, groups != 1, g);
    }
    duckdb_destroy_result(&r);
    return a;
}

int run_trial(int trial, int defaults) {
    duckdb_database db;
    duckdb_connection c = NULL;
    duckdb_config cfg;
    check(!duckdb_create_config(&cfg), "config");
    if (!defaults)
        check(!duckdb_set_config(cfg, "threads", "1"), "threads");
    check(!duckdb_open_ext(NULL, &db, cfg, NULL) && !duckdb_connect(db, &c), "open");
    duckdb_destroy_config(&cfg);
    populate(c);
    for (int j = 0; j < 5; j++) {
        int q = (j + trial - 1) % 5;
        int groups = q == 0 || q == 3 ? 1 : GROUPS;
        duckdb_prepared_statement stmt = prepare(c, queries[q]);
        uint32_t seed = 8123u * trial;
        uint64_t elapsed = 0;
        for (int i = 0; i < WARM + N; i++) {
            seed = seed * 1664525u + 1013904223u;
            int lo = (int)(seed % (ROWS - WIDTH + 1));
            answer expected = reference(q, lo);
            uint64_t start = now();
            answer actual = execute(stmt, lo, groups);
            uint64_t duration = now() - start;
            if (i >= WARM)
                elapsed += duration;
            check(!memcmp(actual.sum, expected.sum, sizeof(actual.sum)), "sum mismatch");
            if (groups > 1)
                check(!memcmp(actual.count, expected.count, sizeof(actual.count)), "count mismatch");
        }
        printf("%s,%d,%" PRIu64 "\n", names[q], N, elapsed);
        fflush(stdout);
        duckdb_destroy_prepare(&stmt);
    }
    duckdb_disconnect(&c);
    duckdb_close(&db);
    return 0;
}

#ifndef SHARED_CLIENT
int main(int argc, char **argv) {
    return run_trial(argc > 1 ? atoi(argv[1]) : 1, 0);
}
#endif
