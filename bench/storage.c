#define _POSIX_C_SOURCE 200809L
#include "teal.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { ROWS = 1048576, HALF = ROWS / 2 };

static uint64_t now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) exit(1);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

static void check(teal_status rc) {
    if (rc == TEAL_OK) return;
    fprintf(stderr, "storage benchmark failed: %s\n", teal_status_string(rc));
    exit(1);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    size_t block_rows = (size_t)atoi(argv[2]);
    int64_t *keys = malloc(ROWS * sizeof(*keys));
    int64_t *amounts = malloc(ROWS * sizeof(*amounts));
    uint8_t *valid = calloc(ROWS / 8, 1);
    if (!keys || !amounts || !valid) return 1;
    for (size_t i = 0; i < ROWS; ++i) {
        keys[i] = (int64_t)i;
        amounts[i] = (int64_t)(i % 1009) + 1;
        if (i % 17) valid[i / 8] |= (uint8_t)(1u << (i % 8));
    }
    teal_table *a, *b;
    check(teal_table_create((teal_column){keys, NULL}, (teal_column){amounts, valid},
                            HALF, block_rows, &a));
    check(teal_table_create((teal_column){keys + HALF, NULL},
                            (teal_column){amounts + HALF, valid + HALF / 8},
                            HALF, block_rows, &b));
    teal_db *db;
    uint64_t start = now();
    check(teal_db_create(argv[1], a, block_rows, &db, NULL));
    uint64_t created = now();
    check(teal_db_append(db, b, NULL));
    uint64_t appended = now();
    teal_db_close(db);
    teal_table_destroy(a);
    teal_table_destroy(b);
    free(keys);
    free(amounts);
    free(valid);
    printf("%" PRIu64 ",%" PRIu64 "\n", created - start, appended - created);
    return 0;
}
