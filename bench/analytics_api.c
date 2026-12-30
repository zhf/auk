/* One client for distinct aggregation, partitioned windows and a joined
 * report. The scalar reference runs outside the request timer. */
#define _POSIX_C_SOURCE 200809L
#include "api_client.h"
#include <string.h>

#ifndef TEAL_API_CALLS
#define TEAL_API_CALLS 10
#endif
enum { ROWS = 65536, WIDTH = 32768, GROUPS = 32, WARM = 3, N = TEAL_API_CALLS };
_Static_assert(N > 0 && N <= 10000, "invalid sample count");
#define RANGE " WHERE id>=? AND id<?"
#define FILTER " FROM facts" RANGE
#define PART "PARTITION BY dept ORDER BY id"
static const char *const queries[] = {
    "SELECT COUNT(DISTINCT code), SUM(DISTINCT amount)::BIGINT, COUNT(*)" FILTER,
    "SELECT dept,COUNT(DISTINCT code),SUM(DISTINCT amount)::BIGINT" FILTER
    " GROUP BY dept ORDER BY dept",
    "SELECT id,RANK() OVER(PARTITION BY dept ORDER BY score),"
    "DENSE_RANK() OVER(PARTITION BY dept ORDER BY score)" FILTER " ORDER BY id",
    "SELECT id,ROW_NUMBER() OVER(" PART "),LAG(amount,2) OVER(" PART "),"
    "LEAD(amount) OVER(" PART ")" FILTER " ORDER BY id",
    "SELECT id,SUM(amount) OVER(" PART " ROWS UNBOUNDED PRECEDING),"
    "SUM(amount) OVER(" PART " ROWS BETWEEN 7 PRECEDING AND 2 FOLLOWING)" FILTER " ORDER BY id",
    "SELECT d.zone,COUNT(DISTINCT f.code),SUM(f.amount*d.weight)::BIGINT FROM facts f "
    "JOIN dim d ON f.dept=d.k" RANGE " GROUP BY d.zone ORDER BY d.zone"};
static const char *const names[] = {"distinct", "group_distinct", "ranks",
                                    "offsets",  "frames",         "join_distinct"};

static void populate(duckdb_connection c) {
    setup(c, "CREATE TABLE ids(i BIGINT)");
    setup(c, "INSERT INTO ids VALUES (0)");
    for (int n = 1; n < ROWS; n *= 2) {
        char text[128];
        snprintf(text, sizeof(text), "INSERT INTO ids SELECT i+%d FROM ids ORDER BY i", n);
        setup(c, text);
    }
    setup(c,
          "CREATE TABLE facts AS SELECT i AS id,i%32 AS dept, i%59 AS score,"
          "CASE WHEN i%17=0 THEN NULL ELSE i%251 END AS code, i%997-400 AS amount FROM ids ORDER BY i");
    setup(c, "CREATE TABLE dim AS SELECT i AS k, i%8 AS zone, i%7+1 AS weight FROM ids WHERE i<32");
}

typedef struct {
    int64_t value[4][WIDTH];
    bool missing[4][WIDTH];
} result;

static void verify(int q, int lo, const result *r) {
    int scores[GROUPS][59] = {0};
    bool codes[GROUPS][251] = {0}, values[GROUPS][997] = {0};
    int64_t sums[GROUPS] = {0}, counts[GROUPS] = {0};
    int groups = q == 0 ? 1 : q == 5 ? 8 : GROUPS;
    for (int i = lo; i < lo + WIDTH; i++) {
        int g = i % groups;
        if (q == 2)
            scores[g][i % 59]++;
        if (q == 0 || q == 1 || q == 5) {
            if (i % 17 && !codes[g][i % 251]) {
                codes[g][i % 251] = true;
                counts[g]++;
            }
            if (q == 5)
                sums[g] += (i % 997 - 400) * ((i % 32) % 7 + 1);
            else if (!values[g][i % 997]) {
                sums[g] += i % 997 - 400;
                values[g][i % 997] = true;
            }
        }
    }
    if (q == 0 || q == 1 || q == 5) {
        for (int i = 0; i < groups; i++) {
            check(!r->missing[0][i] && !r->missing[1][i] && !r->missing[2][i], "aggregate NULL");
            check(r->value[q != 0][i] == counts[i] && r->value[q ? 2 : 1][i] == sums[i], "distinct");
            check(q ? r->value[0][i] == i : r->value[2][i] == WIDTH, "group or count");
        }
        return;
    }
    for (int j = 0; j < WIDTH; j++) {
        int i = j + lo, g = i % GROUPS;
        check(!r->missing[0][j] && r->value[0][j] == i, "window order");
        check(!r->missing[1][j], "missing window");
        if (q == 2) {
            int rank = 1, dense = 1;
            for (int k = 0; k < i % 59; k++) {
                rank += scores[g][k];
                if (scores[g][k])
                    dense++;
            }
            check(!r->missing[2][j] && r->value[1][j] == rank && r->value[2][j] == dense, "rank");
        } else if (q == 3) {
            check(r->value[1][j] == j / GROUPS + 1, "row number");
            check(r->missing[2][j] == (j < 2 * GROUPS) && r->missing[3][j] == (j + GROUPS >= WIDTH),
                  "offset validity");
            if (j >= 2 * GROUPS)
                check(r->value[2][j] == (i - 2 * GROUPS) % 997 - 400, "lag");
            if (j + GROUPS < WIDTH)
                check(r->value[3][j] == (i + GROUPS) % 997 - 400, "lead");
        } else {
            sums[g] += i % 997 - 400;
            int64_t frame = 0;
            for (int k = i - 7 * GROUPS; k <= i + 2 * GROUPS; k += GROUPS)
                if (k >= lo && k < lo + WIDTH)
                    frame += k % 997 - 400;
            check(!r->missing[2][j] && r->value[1][j] == sums[g] && r->value[2][j] == frame, "frame");
        }
    }
}

static void fetch(duckdb_result *r, int q, result *a) {
    idx_t at = 0, cols = q == 3 ? 4 : 3, rows = q == 0 ? 1 : q == 1 ? GROUPS : q == 5 ? 8 : WIDTH;
    check(duckdb_column_count(r) == cols, "columns");
    for (idx_t j = 0; j < cols; j++)
        check(duckdb_column_type(r, j) == (q == 4 && j ? DUCKDB_TYPE_HUGEINT : DUCKDB_TYPE_BIGINT),
              "type");
    duckdb_data_chunk chunk;
    while ((chunk = duckdb_fetch_chunk(*r))) {
        idx_t n = duckdb_data_chunk_get_size(chunk);
        check(n && n <= rows - at, "row count");
        for (idx_t j = 0; j < cols; j++) {
            duckdb_vector v = duckdb_data_chunk_get_vector(chunk, j);
            uint64_t *valid = duckdb_vector_get_validity(v);
            void *data = duckdb_vector_get_data(v);
            for (idx_t k = 0; k < n; k++)
                a->missing[j][at + k] = valid && !duckdb_validity_row_is_valid(valid, k);
            if (q == 4 && j) {
                duckdb_hugeint *x = data;
                for (idx_t k = 0; k < n; k++) {
                    check(x[k].upper == ((int64_t)x[k].lower < 0 ? -1 : 0), "wide sum");
                    a->value[j][at + k] = (int64_t)x[k].lower;
                }
            } else
                memcpy(a->value[j] + at, data, n * sizeof(int64_t));
        }
        at += n;
        duckdb_destroy_data_chunk(&chunk);
    }
    check(at == rows && !duckdb_result_error(r), "fetch");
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
    populate(c);
    result *a = malloc(sizeof(*a));
    check(a != NULL, "result buffer");
    for (int j = 0; j < 6; j++) {
        int q = (j + trial - 1) % 6;
        duckdb_prepared_statement s = prepare(c, queries[q]);
        uint32_t seed = 8123u * trial;
        uint64_t elapsed = 0;
        for (int i = 0; i < WARM + N; i++) {
            seed = seed * 1664525u + 1013904223u;
            int lo = (int)(seed % (ROWS - WIDTH + 1));
            uint64_t start = now();
            check(!duckdb_bind_int64(s, 1, lo) && !duckdb_bind_int64(s, 2, lo + WIDTH), "bind");
            duckdb_result r;
            duckdb_state state = duckdb_execute_prepared(s, &r);
            check(!state, duckdb_result_error(&r));
            fetch(&r, q, a);
            duckdb_destroy_result(&r);
            uint64_t ns = now() - start;
            if (i >= WARM)
                elapsed += ns;
            verify(q, lo, a);
        }
        printf("%s,%d,%" PRIu64 "\n", names[q], N, elapsed);
        fflush(stdout);
        duckdb_destroy_prepare(&s);
    }
    free(a);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    return 0;
}
#ifndef SHARED_CLIENT
int main(int argc, char **argv) {
    return run_trial(argc > 1 ? atoi(argv[1]) : 1, 0);
}
#endif
