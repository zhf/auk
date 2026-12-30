/* Time the complete Appender lifecycle for the same prebuilt input.
 * Setup, table creation, readback and comparison stay outside the timer. */
#define _POSIX_C_SOURCE 200809L
#include "api_client.h"
#include <string.h>

#ifndef TEAL_API_CALLS
#define TEAL_API_CALLS 4
#endif
enum { ROWS = 65536, LABELS = 64, WARMUPS = 1, CALLS = TEAL_API_CALLS };
_Static_assert(CALLS > 0 && CALLS <= 10000, "invalid number of batches");

typedef struct {
    int64_t id;
    const char *label;
    int32_t units;
    bool missing;
} reading;

static void write_rows(duckdb_appender a, const reading *input) {
    for (int i = 0; i < ROWS; i++) {
        const reading *r = input + i;
        check(!duckdb_appender_begin_row(a) && !duckdb_append_int64(a, r->id) &&
                  !(r->missing ? duckdb_append_null(a) : duckdb_append_int32(a, r->units)) &&
                  !duckdb_append_varchar(a, r->label) && !duckdb_appender_end_row(a),
              "append row");
    }
}

static void write_chunks(duckdb_appender a, const reading *input) {
    duckdb_logical_type types[3];
    for (int i = 0; i < 3; i++) {
        types[i] = duckdb_appender_column_type(a, i);
        check(types[i] != NULL, "appender column");
    }
    duckdb_data_chunk chunk = duckdb_create_data_chunk(types, 3);
    check(chunk != NULL, "create chunk");
    for (int i = 0; i < 3; i++)
        duckdb_destroy_logical_type(types + i);
    idx_t size = duckdb_vector_size();
    check(size > 0, "vector size");
    for (idx_t first = 0; first < ROWS; first += size) {
        if (first)
            duckdb_data_chunk_reset(chunk);
        idx_t n = ROWS - first < size ? ROWS - first : size;
        duckdb_vector values = duckdb_data_chunk_get_vector(chunk, 1);
        duckdb_vector labels = duckdb_data_chunk_get_vector(chunk, 2);
        int64_t *ids = duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 0));
        int32_t *units = duckdb_vector_get_data(values);
        duckdb_vector_ensure_validity_writable(values);
        uint64_t *mask = duckdb_vector_get_validity(values);
        check(ids && units && labels && mask, "chunk vectors");
        for (idx_t j = 0; j < n; j++) {
            const reading *r = input + first + j;
            ids[j] = r->id;
            units[j] = r->units;
            duckdb_validity_set_row_validity(mask, j, !r->missing);
            duckdb_vector_assign_string_element(labels, j, r->label);
        }
        duckdb_data_chunk_set_size(chunk, n);
        check(!duckdb_append_data_chunk(a, chunk), "append chunk");
    }
    duckdb_destroy_data_chunk(&chunk);
}

static void verify(duckdb_connection c, const reading *input) {
    duckdb_prepared_statement p = prepare(c, "SELECT * FROM readings ORDER BY id");
    duckdb_result r;
    check(!duckdb_execute_prepared(p, &r), "readback");
    check(duckdb_row_count(&r) == ROWS && duckdb_column_count(&r) == 3, "shape");
    for (int i = 0; i < ROWS; i++) {
        const reading *expected = input + i;
        check(!duckdb_value_is_null(&r, 0, i) && duckdb_value_int64(&r, 0, i) == expected->id, "id");
        check(duckdb_value_is_null(&r, 1, i) == expected->missing, "missing");
        if (!expected->missing)
            check(duckdb_value_int32(&r, 1, i) == expected->units, "units");
        const char *label = duckdb_value_varchar_internal(&r, 2, i);
        check(label && !strcmp(label, expected->label), "label");
    }
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
}

int run_trial(int trial, int defaults) {
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    duckdb_config config = NULL;
    check(!duckdb_create_config(&config), "config");
    if (!defaults)
        check(!duckdb_set_config(config, "threads", "1"), "threads");
    check(!duckdb_open_ext(NULL, &db, config, NULL) && !duckdb_connect(db, &c), "open");
    duckdb_destroy_config(&config);
    reading *input = malloc(ROWS * sizeof(*input));
    check(input != NULL, "input");
    char names[LABELS][32];
    for (int i = 0; i < LABELS; i++)
        snprintf(names[i], sizeof(names[i]), "weather-station-%02d", i);
    for (int i = 0; i < ROWS; i++)
        input[i] = (reading){i, names[(i + trial) % LABELS], i % 1009 - 504, i % 16 == 0};

    for (int q = 0; q < 2; q++) {
        bool chunks = (trial + q) % 2 != 0;
        uint64_t elapsed = 0;
        for (int j = 0; j < WARMUPS + CALLS; j++) {
            setup(c, "CREATE TABLE readings(id BIGINT, units INTEGER, label VARCHAR)");
            duckdb_appender a = NULL;
            uint64_t start = now();
            check(!duckdb_appender_create(c, NULL, "readings", &a), "create appender");
            if (chunks)
                write_chunks(a, input);
            else
                write_rows(a, input);
            check(!duckdb_appender_close(a) && !duckdb_appender_destroy(&a), "flush and release");
            uint64_t ns = now() - start;
            if (j >= WARMUPS)
                elapsed += ns;
            verify(c, input);
            setup(c, "DROP TABLE readings");
        }
        printf("%s,%d,%" PRIu64 "\n", chunks ? "append_chunks" : "append_rows", CALLS, elapsed);
    }
    free(input);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    return 0;
}
#ifndef SHARED_CLIENT
int main(int argc, char **argv) {
    return run_trial(argc > 1 ? atoi(argv[1]) : 1, 0);
}
#endif
