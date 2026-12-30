/* Paired resident numeric workload. Independently verify every returned cell. */
#define _POSIX_C_SOURCE 200809L
#include "api_client.h"
#include <string.h>

#ifndef TEAL_API_CALLS
#define TEAL_API_CALLS 20
#endif
enum { ROWS = 131072, WIDTH = 65536, WARM = 4, N = TEAL_API_CALLS };
_Static_assert(N > 0 && N <= 10000, "numeric calls must be between 1 and 10000");

#define FILTER " FROM facts WHERE id>=? AND id<?"
static const char *const sql[] = {
    "SELECT SUM(x * units + 0.125::DOUBLE)" FILTER,
    "SELECT SUM(price * units + 0.05)::DECIMAL(18,2)" FILTER,
    "SELECT dept, SUM(x * units), SUM(price * units)::DECIMAL(18,2)" FILTER
    " GROUP BY dept ORDER BY dept",
    "SELECT id, x, price" FILTER,
    "SELECT id+7, x * units + 0.125::DOUBLE, (price * units + 0.05)::DECIMAL(18,2)" FILTER};
static const char *const names[] = {"floating_sum", "decimal_sum", "mixed_groups", "columns",
                                    "computed"};

typedef struct {
    int64_t id[WIDTH], cents[WIDTH];
    double x[WIDTH];
} result;

static void fixture(duckdb_connection c) {
    setup(c, "CREATE TABLE ids(i BIGINT)");
    setup(c, "INSERT INTO ids VALUES (0)");
    for (int n = 1; n < ROWS; n *= 2) {
        char text[128];
        snprintf(text, sizeof(text), "INSERT INTO ids SELECT i+%d FROM ids ORDER BY i", n);
        setup(c, text);
    }
    setup(c, "CREATE TABLE facts AS SELECT i AS id, (i*13)%32 AS dept, (i%9+1)::INTEGER AS units,"
             " (i%997-500)::DOUBLE/8 AS x, ((i%1009-400)*0.01)::DECIMAL(12,2) AS price"
             " FROM ids ORDER BY i");
}

static void verify(int q, int lo, const result *r) {
    double sums[32] = {0};
    int64_t cents[32] = {0};
    for (int j = 0; j < WIDTH; j++) {
        int id = lo + j, u = id % 9 + 1, g = q == 2 ? (id * 13) % 32 : 0;
        double x = (id % 997 - 500) / 8.0;
        int64_t price = id % 1009 - 400;
        if (q >= 3) {
            check(r->id[j] == id + (q == 4 ? 7 : 0), "id");
            check(r->x[j] == (q == 4 ? x * u + 0.125 : x), "double projection");
            check(r->cents[j] == (q == 4 ? price * u + 5 : price), "decimal projection");
        } else {
            sums[g] += x * u + (q == 0 ? 0.125 : 0);
            cents[g] += price * u + (q == 1 ? 5 : 0);
        }
    }
    if (q >= 3)
        return;
    for (int j = 0; j < (q == 2 ? 32 : 1); j++) {
        if (q == 2)
            check(r->id[j] == j, "group");
        if (q != 1)
            check(r->x[j] == sums[j], "double sum");
        if (q != 0)
            check(r->cents[j] == cents[j], "decimal sum");
    }
}

static void copy_vector(duckdb_data_chunk chunk, idx_t col, void *dest, idx_t n) {
    duckdb_vector v = duckdb_data_chunk_get_vector(chunk, col);
    uint64_t *bits = duckdb_vector_get_validity(v);
    if (bits) {
        for (idx_t j = 0; j < n / 64; j++)
            check(bits[j] == UINT64_MAX, "NULL");
        for (idx_t j = n / 64 * 64; j < n; j++)
            check(duckdb_validity_row_is_valid(bits, j), "NULL");
    }
    memcpy(dest, duckdb_vector_get_data(v), n * 8);
}

static void retrieve(int q, duckdb_result *r, result *values) {
    idx_t rows = q >= 3 ? WIDTH : q == 2 ? 32 : 1;
    check(duckdb_column_count(r) == (q >= 2 ? 3u : 1u), "columns");
    if (q >= 2)
        check(duckdb_column_type(r, 0) == DUCKDB_TYPE_BIGINT, "BIGINT");
    if (q != 1)
        check(duckdb_column_type(r, q >= 2) == DUCKDB_TYPE_DOUBLE, "DOUBLE");
    if (q != 0) {
        duckdb_logical_type t = duckdb_column_logical_type(r, q >= 2 ? 2 : 0);
        check(duckdb_get_type_id(t) == DUCKDB_TYPE_DECIMAL && duckdb_decimal_scale(t) == 2 &&
                  duckdb_decimal_internal_type(t) == DUCKDB_TYPE_BIGINT,
              "decimal storage");
        duckdb_destroy_logical_type(&t);
    }
    idx_t at = 0;
    duckdb_data_chunk chunk;
    while ((chunk = duckdb_fetch_chunk(*r)) != NULL) {
        idx_t n = duckdb_data_chunk_get_size(chunk);
        check(n && n <= rows - at, "extra rows");
        if (q >= 2)
            copy_vector(chunk, 0, values->id + at, n);
        if (q != 1)
            copy_vector(chunk, q >= 2, values->x + at, n);
        if (q != 0)
            copy_vector(chunk, q >= 2 ? 2 : 0, values->cents + at, n);
        at += n;
        duckdb_destroy_data_chunk(&chunk);
    }
    check(at == rows && !duckdb_result_error(r), "row count");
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
    fixture(c);
    result *values = malloc(sizeof(*values));
    check(values != NULL, "allocation");
    for (int j = 0; j < 5; j++) {
        int q = (j + trial - 1) % 5;
        duckdb_prepared_statement p = prepare(c, sql[q]);
        uint32_t seed = 8123u * trial;
        uint64_t elapsed = 0, execution = 0;
        for (int i = 0; i < WARM + N; i++) {
            seed = seed * 1664525u + 1013904223u;
            int lo = (int)(seed % (ROWS - WIDTH + 1));
            duckdb_result r;
            uint64_t start = now();
            check(!duckdb_bind_int64(p, 1, lo) && !duckdb_bind_int64(p, 2, lo + WIDTH), "bind");
            duckdb_state state = duckdb_execute_prepared(p, &r);
            uint64_t ready = now();
            check(!state, duckdb_result_error(&r));
            retrieve(q, &r, values);
            duckdb_destroy_result(&r);
            uint64_t end = now();
            if (i >= WARM) {
                elapsed += end - start;
                execution += ready - start;
            }
            verify(q, lo, values);
        }
        printf("%s,%d,%" PRIu64 "\n", names[q], N, elapsed);
        if (q >= 3) {
            printf("%s_execute,%d,%" PRIu64 "\n", names[q], N, execution);
            printf("%s_fetch_release,%d,%" PRIu64 "\n", names[q], N, elapsed - execution);
        }
        fflush(stdout);
        duckdb_destroy_prepare(&p);
    }
    free(values);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    return 0;
}
#ifndef SHARED_CLIENT
int main(int argc, char **argv) {
    return run_trial(argc > 1 ? atoi(argv[1]) : 1, 0);
}
#endif
