/* Order the same changing ranges on both providers. Compare every output
 * pair with a separate scalar reference sorted outside the query timer. */
#define _POSIX_C_SOURCE 200809L
#include "api_client.h"
#include <string.h>

#ifndef TEAL_API_CALLS
#define TEAL_API_CALLS 10
#endif
enum { ROWS = 131072, WIDTH = 65536, WARM = 3, N = TEAL_API_CALLS };
_Static_assert(N > 0 && N <= 10000, "invalid samples");
#define INPUT "SELECT id,score FROM facts WHERE id>=? AND id<? ORDER BY "
static const char *const queries[] = {INPUT "score DESC, id", INPUT "score DESC, id LIMIT 10",
                                      INPUT "score%97, score DESC, id LIMIT 100 OFFSET 37",
                                      INPUT "label NULLS FIRST, score DESC, id LIMIT 100",
                                      INPUT "label NULLS FIRST, score DESC, id"};
static const char *const names[] = {"sort", "top10", "expression_top", "text_top", "text_sort"};
typedef struct {
    int64_t id, score;
    int label;
} pair;
static int query_id;
static int compare(const void *aa, const void *bb) {
    const pair *a = aa, *b = bb;
    if (query_id >= 3 && a->label != b->label)
        return a->label - b->label;
    if (query_id == 2 && a->score % 97 != b->score % 97)
        return (int)(a->score % 97 - b->score % 97);
    if (a->score != b->score)
        return a->score > b->score ? -1 : 1;
    return (a->id > b->id) - (a->id < b->id);
}
static void populate(duckdb_connection c) {
    setup(c, "CREATE TABLE seed(i BIGINT, tag VARCHAR)");
    duckdb_prepared_statement p = prepare(c, "INSERT INTO seed VALUES (?,?)");
    for (int i = 0; i < 64; i++) {
        char tag[40];
        snprintf(tag, sizeof(tag), "category-%02d-東京", (i * 13) % 64);
        check(!duckdb_bind_int64(p, 1, i) && !duckdb_bind_varchar(p, 2, tag), "insert bind");
        check(!duckdb_execute_prepared(p, NULL), "insert");
    }
    duckdb_destroy_prepare(&p);
    for (int n = 64; n < ROWS; n *= 2) {
        char text[128];
        snprintf(text, sizeof(text), "INSERT INTO seed SELECT i+%d,tag FROM seed ORDER BY i", n);
        setup(c, text);
    }
    setup(c, "CREATE TABLE facts AS SELECT i AS id, (i*48271)%65521-32760 AS score,"
             "CASE WHEN i%31=0 THEN NULL ELSE tag END AS label FROM seed ORDER BY i");
    setup(c, "DROP TABLE seed");
}

static void fetch(duckdb_result *r, int64_t *ids, int64_t *scores, size_t n) {
    check(duckdb_column_count(r) == 2 && duckdb_column_type(r, 0) == DUCKDB_TYPE_BIGINT &&
              duckdb_column_type(r, 1) == DUCKDB_TYPE_BIGINT,
          "types");
    size_t pos = 0;
    duckdb_data_chunk chunk;
    while ((chunk = duckdb_fetch_chunk(*r))) {
        idx_t count = duckdb_data_chunk_get_size(chunk);
        check(count && count <= n - pos, "extra rows");
        for (int j = 0; j < 2; j++) {
            duckdb_vector v = duckdb_data_chunk_get_vector(chunk, j);
            uint64_t *valid = duckdb_vector_get_validity(v);
            if (valid) {
                for (idx_t k = 0; k < count / 64; k++)
                    check(valid[k] == UINT64_MAX, "NULL");
                for (idx_t k = count / 64 * 64; k < count; k++)
                    check(duckdb_validity_row_is_valid(valid, k), "NULL");
            }
            memcpy((j ? scores : ids) + pos, duckdb_vector_get_data(v), count * sizeof(*ids));
        }
        pos += count;
        duckdb_destroy_data_chunk(&chunk);
    }
    check(pos == n && !duckdb_result_error(r), "row count");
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
    pair *ref = malloc(WIDTH * sizeof(*ref));
    int64_t *ids = malloc(WIDTH * sizeof(*ids)), *scores = malloc(WIDTH * sizeof(*scores));
    check(ref && ids && scores, "workspace");
    for (int j = 0; j < 5; j++) {
        int q = (j + trial - 1) % 5;
        query_id = q;
        size_t n = q == 0 || q == 4 ? WIDTH : q == 1 ? 10 : 100, offset = q == 2 ? 37 : 0;
        duckdb_prepared_statement stmt = prepare(c, queries[q]);
        uint32_t seed = 8123u * trial;
        uint64_t ns = 0;
        for (int i = 0; i < WARM + N; i++) {
            seed = seed * 1664525u + 1013904223u;
            int lo = (int)(seed % (ROWS - WIDTH + 1));
            uint64_t start = now();
            check(!duckdb_bind_int64(stmt, 1, lo) && !duckdb_bind_int64(stmt, 2, lo + WIDTH), "bind");
            duckdb_result r;
            duckdb_state state = duckdb_execute_prepared(stmt, &r);
            check(!state, duckdb_result_error(&r));
            fetch(&r, ids, scores, n);
            duckdb_destroy_result(&r);
            uint64_t elapsed = now() - start;
            if (i >= WARM)
                ns += elapsed;
            for (int k = 0; k < WIDTH; k++) {
                int64_t id = lo + k;
                ref[k] = (pair){id, id * 48271 % 65521 - 32760, id % 31 ? (int)(id * 13 % 64) : -1};
            }
            qsort(ref, WIDTH, sizeof(*ref), compare);
            for (size_t k = 0; k < n; k++)
                check(ids[k] == ref[offset + k].id && scores[k] == ref[offset + k].score,
                      "order mismatch");
        }
        printf("%s,%d,%" PRIu64 "\n", names[q], N, ns);
        fflush(stdout);
        duckdb_destroy_prepare(&stmt);
    }
    free(ref);
    free(ids);
    free(scores);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    return 0;
}
#ifndef SHARED_CLIENT
int main(int argc, char **argv) {
    return run_trial(argc > 1 ? atoi(argv[1]) : 1, 0);
}
#endif
