/* Identical C client for resident text filters, grouping, joins and projection. */
#define _POSIX_C_SOURCE 200809L
#include "api_client.h"
#include <string.h>

#ifndef TEAL_API_CALLS
#define TEAL_API_CALLS 20
#endif
enum {
    ROWS = 131072,
    WIDTH = 65536,
    LABELS = 128,
    MATCHES = 96,
    BYTES = 48,
    WARM = 4,
    N = TEAL_API_CALLS
};
_Static_assert(N > 0 && N <= 10000, "text calls must be between 1 and 10000");

#define FILTER " WHERE f.id >= ? AND f.id < ?"
static const char *const sql[] = {
    "SELECT COUNT(*),SUM(amount)::BIGINT FROM facts WHERE label=?",
    "SELECT label,COUNT(*),SUM(amount)::BIGINT FROM facts f" FILTER
    " GROUP BY label ORDER BY label NULLS LAST",
    "SELECT COUNT(*),SUM(f.amount*d.rate)::BIGINT FROM facts f JOIN rates d ON f.label=d.code" FILTER,
    "SELECT COUNT(*),COUNT(d.code),SUM(f.amount*d.rate)::BIGINT FROM facts f LEFT JOIN rates d ON "
    "f.label=d.code" FILTER,
    "SELECT id,label FROM facts f" FILTER};
static const char *const phases[] = {"text_equal", "text_groups", "text_join", "text_left",
                                     "text_columns"};
static char labels[LABELS][BYTES];

static void populate(duckdb_connection c) {
    setup(c, "CREATE TABLE seed(i BIGINT,tag VARCHAR)");
    setup(c, "CREATE TABLE rates(code VARCHAR,rate BIGINT)");
    duckdb_prepared_statement p = prepare(c, "INSERT INTO seed VALUES (?,?)");
    for (int i = 0; i < LABELS; i++) {
        snprintf(labels[i], BYTES, i % 3 ? "code%03d-東京-warehouse" : "code%03d", i);
        check(!duckdb_bind_int64(p, 1, i) && !duckdb_bind_varchar(p, 2, labels[i]), "seed bind");
        check(!duckdb_execute_prepared(p, NULL), "seed insert");
    }
    duckdb_destroy_prepare(&p);
    p = prepare(c, "INSERT INTO rates VALUES (?,?)");
    for (int i = MATCHES - 1; i >= 0; i--) {
        check(!duckdb_bind_varchar(p, 1, labels[i]) && !duckdb_bind_int64(p, 2, i % 7 + 1), "rate bind");
        check(!duckdb_execute_prepared(p, NULL), "rate insert");
    }
    duckdb_destroy_prepare(&p);
    for (int n = LABELS; n < ROWS; n *= 2) {
        char text[128];
        snprintf(text, sizeof(text), "INSERT INTO seed SELECT i+%d,tag FROM seed ORDER BY i", n);
        setup(c, text);
    }
    setup(c, "CREATE TABLE facts AS SELECT i AS id, CASE WHEN i%211=0 THEN NULL ELSE tag END AS label,"
             " i%997-400 AS amount FROM seed ORDER BY i");
    setup(c, "DROP TABLE seed");
}
typedef struct {
    int64_t ids[WIDTH], cnt[LABELS + 1], sums[LABELS + 1], matched;
    char text[WIDTH][BYTES];
    bool missing[WIDTH];
} result;

static void fetch_text(duckdb_result *r, int q, result *a) {
    idx_t rows = q == 4 ? WIDTH : LABELS + 1;
    idx_t at = 0;
    duckdb_data_chunk chunk;
    while ((chunk = duckdb_fetch_chunk(*r))) {
        idx_t n = duckdb_data_chunk_get_size(chunk);
        check(n > 0 && n <= rows - at, "text rows");
        duckdb_vector v = duckdb_data_chunk_get_vector(chunk, q == 4);
        duckdb_string_t *words = duckdb_vector_get_data(v);
        uint64_t *bits = duckdb_vector_get_validity(v);
        for (idx_t i = 0; i < n; i++) {
            a->missing[at + i] = bits && !duckdb_validity_row_is_valid(bits, i);
            if (a->missing[at + i])
                continue;
            size_t len = duckdb_string_t_length(words[i]);
            check(len < BYTES, "text width");
            memcpy(a->text[at + i], duckdb_string_t_data(words + i), len);
            a->text[at + i][len] = 0;
        }
        for (int j = 0; j < (q == 4 ? 1 : 2); j++) {
            v = duckdb_data_chunk_get_vector(chunk, q == 4 ? 0 : j + 1);
            bits = duckdb_vector_get_validity(v);
            if (bits)
                for (idx_t i = 0; i < n; i++)
                    check(duckdb_validity_row_is_valid(bits, i), "NULL number");
            int64_t *dst = q == 4 ? a->ids : j ? a->sums : a->cnt;
            memcpy(dst + at, duckdb_vector_get_data(v), n * sizeof(*dst));
        }
        at += n;
        duckdb_destroy_data_chunk(&chunk);
    }
    check(at == rows && !duckdb_result_error(r), "text fetch");
}

static void verify(int q, int lo, const result *a) {
    int64_t counts[LABELS + 1] = {0}, sums[LABELS + 1] = {0}, matched = 0;
    for (int id = q == 0 ? 0 : lo; id < (q == 0 ? ROWS : lo + WIDTH); id++) {
        int label = id % 211 ? id % LABELS : LABELS;
        int amount = id % 997 - 400;
        if (q == 4) {
            int j = id - lo;
            check(a->ids[j] == id && a->missing[j] == (label == LABELS),
                  "projection order and validity");
            if (label != LABELS)
                check(!strcmp(labels[label], a->text[j]), "projected label");
        } else if (q == 1) {
            counts[label]++;
            sums[label] += amount;
        } else if (q == 0) {
            if (label == lo) {
                counts[0]++;
                sums[0] += amount;
            }
        } else {
            if (label < MATCHES) {
                matched++;
                sums[0] += amount * (label % 7 + 1);
            }
            if (q == 3 || label < MATCHES)
                counts[0]++;
        }
    }
    if (q == 4)
        return;
    for (int i = 0; i < (q == 1 ? LABELS + 1 : 1); i++) {
        if (q == 1) {
            check(a->missing[i] == (i == LABELS), "group validity");
            if (i < LABELS)
                check(!strcmp(labels[i], a->text[i]), "group key");
        }
        check(counts[i] == a->cnt[i] && sums[i] == a->sums[i], "counts and sums");
    }
    if (q == 3)
        check(matched == a->matched, "left join matches");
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
    check(a != NULL, "allocation");
    for (int j = 0; j < 5; j++) {
        int q = (j + trial - 1) % 5;
        duckdb_prepared_statement stmt = prepare(c, sql[q]);
        uint32_t seed = 8123u * trial;
        uint64_t ns = 0;
        for (int i = 0; i < WARM + N; i++) {
            seed = seed * 1664525u + 1013904223u;
            int lo = (int)(seed % (q == 0 ? LABELS : ROWS - WIDTH + 1));
            uint64_t start = now();
            if (q == 0)
                check(!duckdb_bind_varchar(stmt, 1, labels[lo]), "bind label");
            else
                check(!duckdb_bind_int64(stmt, 1, lo) && !duckdb_bind_int64(stmt, 2, lo + WIDTH),
                      "bind range");
            duckdb_result r;
            duckdb_state state = duckdb_execute_prepared(stmt, &r);
            check(!state, duckdb_result_error(&r));
            check(duckdb_column_count(&r) == (q == 1 || q == 3 ? 3u : 2u), "field count");
            if (q == 1 || q == 4)
                fetch_text(&r, q, a);
            else {
                check(duckdb_row_count(&r) == 1, "single row");
                for (idx_t k = 0; k < duckdb_column_count(&r); k++)
                    check(!duckdb_value_is_null(&r, k, 0), "NULL result");
                a->cnt[0] = duckdb_value_int64(&r, 0, 0);
                if (q == 3)
                    a->matched = duckdb_value_int64(&r, 1, 0);
                a->sums[0] = duckdb_value_int64(&r, q == 3 ? 2 : 1, 0);
            }
            duckdb_destroy_result(&r);
            uint64_t end = now();
            if (i >= WARM)
                ns += end - start;
            verify(q, lo, a);
        }
        printf("%s,%d,%" PRIu64 "\n", phases[q], N, ns);
        fflush(stdout);
        duckdb_destroy_prepare(&stmt);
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
