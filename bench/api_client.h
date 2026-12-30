#ifndef TEAL_BENCH_API_CLIENT_H
#define TEAL_BENCH_API_CLIENT_H
#include <duckdb.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void check(int ok, const char *why) {
    if (!ok) {
        fprintf(stderr, "failed at %s\n", why ? why : "API operation");
        exit(1);
    }
}
static uint64_t now(void) {
    struct timespec t;
    check(!clock_gettime(CLOCK_MONOTONIC, &t), "clock");
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}
static duckdb_prepared_statement prepare(duckdb_connection c, const char *sql) {
    duckdb_prepared_statement stmt = NULL;
    duckdb_state state = duckdb_prepare(c, sql, &stmt);
    check(!state, duckdb_prepare_error(stmt));
    return stmt;
}
static void setup(duckdb_connection c, const char *sql) {
    duckdb_result r = {0};
    duckdb_state state = duckdb_query(c, sql, &r);
    check(!state, duckdb_result_error(&r));
    duckdb_destroy_result(&r);
}
#endif
