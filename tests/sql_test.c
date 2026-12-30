#include "teal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

#define FILTER " FROM events WHERE event_id>=? AND event_id<?"
#define SUM "SELECT CAST(SUM(amount) AS BIGINT)" FILTER
#define COUNT_ALL "SELECT COUNT(*)" FILTER
#define COUNT_AMOUNT "SELECT COUNT(amount)" FILTER
#define HEADER "event_id,amount"

/* Neither a trailing NUL nor the underlying bytes survive preparation. */
static teal_statement *prepare(const teal_table *table, const char *sql) {
    size_t length = strlen(sql);
    char *text = malloc(length);
    CHECK(text != NULL);
    memcpy(text, sql, length);
    teal_statement *s = NULL;
    teal_error error;
    CHECK(teal_prepare(table, text, length, &s, &error) == TEAL_OK);
    CHECK(s && !error.message);
    memset(text, 0, length);
    free(text);
    return s;
}

static void reuse(void) {
    const int64_t k[] = {1, 2, 3, 4, 5, 6, 7, 8};
    const int64_t a[] = {INT64_MAX, 1, -1, 99, INT64_MIN, -1, 1, 42};
    const uint8_t keys[] = {0x7f}, amounts[] = {0xf7};
    teal_table *table = NULL;
    CHECK(teal_table_create((teal_column){k, keys}, (teal_column){a, amounts}, 8, 2, &table) == TEAL_OK);
    teal_statement *sum = prepare(table, SUM);
    teal_statement *all = prepare(table, COUNT_ALL);
    teal_statement *count = prepare(table, COUNT_AMOUNT);
    teal_statement *literal = prepare(table,
        " \vSeLeCt cOuNt( AMOUNT ) FrOm EVENTS\fWHERE EVENT_ID >= -0001 AND event_id < 5;\r\n");
    teal_result r;
    int64_t bounds[] = {1, 3};
    CHECK(teal_execute(NULL, bounds, 2, true, &r) == TEAL_INVALID);
    CHECK(teal_execute(sum, bounds, 2, true, NULL) == TEAL_INVALID);
    CHECK(teal_execute(sum, NULL, 2, true, &r) == TEAL_INVALID);
    CHECK(teal_execute(sum, NULL, 0, true, &r) == TEAL_ARGUMENT_COUNT);
    CHECK(teal_execute(sum, bounds, 1, true, &r) == TEAL_ARGUMENT_COUNT);
    CHECK(teal_execute(sum, bounds, SIZE_MAX, true, &r) == TEAL_ARGUMENT_COUNT);
    CHECK(teal_execute(literal, bounds, 2, true, &r) == TEAL_ARGUMENT_COUNT);
    for (int prune = 0; prune < 2; ++prune) {
        bounds[0] = 1;
        bounds[1] = 3;
        CHECK(teal_execute(sum, bounds, 2, prune, &r) == TEAL_OVERFLOW);
        bounds[1] = 5;
        CHECK(teal_execute(sum, bounds, 2, prune, &r) == TEAL_OK);
        CHECK(!r.is_null && r.value == INT64_MAX && r.rows_matched == 4);
        CHECK(r.blocks_total == 4 && r.blocks_skipped == (prune ? 2u : 0u));
        CHECK(r.rows_scanned == (prune ? 4u : 8u));
        CHECK(teal_execute(literal, NULL, 0, prune, &r) == TEAL_OK);
        CHECK(!r.is_null && r.value == 3 && r.rows_matched == 4);
        bounds[0] = 4;
        CHECK(teal_execute(sum, bounds, 2, prune, &r) == TEAL_OK && r.is_null && r.rows_matched == 1);
        CHECK(teal_execute(all, bounds, 2, prune, &r) == TEAL_OK && r.value == 1 && !r.is_null);
        CHECK(teal_execute(count, bounds, 2, prune, &r) == TEAL_OK && r.value == 0 && !r.is_null);
        bounds[0] = 5;
        bounds[1] = 7;
        CHECK(teal_execute(sum, bounds, 2, prune, &r) == TEAL_OVERFLOW);
        bounds[1] = 9;
        CHECK(teal_execute(sum, bounds, 2, prune, &r) == TEAL_OK);
        CHECK(!r.is_null && r.value == INT64_MIN && r.rows_matched == 3);
        bounds[1] = 1;
        CHECK(teal_execute(sum, bounds, 2, prune, &r) == TEAL_OK && r.is_null && !r.rows_matched);
        CHECK(r.blocks_skipped == (prune ? 4u : 0u) && r.rows_scanned == (prune ? 0u : 8u));
    }
    teal_release(literal);
    teal_release(count);
    teal_release(all);
    teal_release(sum);
    teal_table_destroy(table);
}

static void diagnostics(void) {
    const struct {
        const char *sql;
        const char *at;
        teal_status status;
    } bad[] = {
        {"", NULL, TEAL_SYNTAX},
        {"SELECT COUNT(*", NULL, TEAL_SYNTAX},
        {"SELECT COUNT(*) FROM events WHERE event_id >= ? AND event_id <", NULL, TEAL_SYNTAX},
        {"SELECT COUNT(1)" FILTER, "1", TEAL_SYNTAX},
        {"SELECT COUNT(unknown)" FILTER, "unknown", TEAL_BINDING},
        {"SELECT CAST(SUM(id) AS BIGINT)" FILTER, "id", TEAL_BINDING},
        {"SELECT CAST(SUM(amount) AS INT)" FILTER, "INT", TEAL_SYNTAX},
        {"SELECT COUNT(*) FROM events2 WHERE event_id>=? AND event_id<?", "events2", TEAL_BINDING},
        {"SELECT COUNT(*) FROM events WHERE amount>=? AND event_id<?", "amount", TEAL_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=? AND id<?", "id<?", TEAL_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=0 AND event_id<?", "?", TEAL_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=? AND event_id<0", "0", TEAL_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=-9223372036854775809 AND event_id<0",
            "-922", TEAL_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=0 AND event_id<9223372036854775808",
            "922", TEAL_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=- 1 AND event_id<2", "-", TEAL_SYNTAX},
        {COUNT_ALL "; ;x", ";x", TEAL_SYNTAX},
        {COUNT_ALL ";\xff", "\xff", TEAL_SYNTAX},
        {COUNT_ALL " --", "--", TEAL_SYNTAX},
    };
    teal_column empty = {NULL, NULL};
    teal_table *t = NULL;
    CHECK(teal_table_create(empty, empty, 0, 1, &t) == TEAL_OK);
    teal_statement *s = NULL;
    teal_error error;
    CHECK(teal_prepare(NULL, "", 0, &s, NULL) == TEAL_INVALID && !s);
    CHECK(teal_prepare(t, NULL, 0, &s, NULL) == TEAL_INVALID && !s);
    CHECK(teal_prepare(t, "", 0, NULL, NULL) == TEAL_INVALID);
    CHECK(teal_prepare(t, "", 0, &s, NULL) == TEAL_SYNTAX && !s);
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        const char *sql = bad[i].sql;
        const char *at = bad[i].at ? strstr(sql, bad[i].at) : sql + strlen(sql);
        CHECK(at != NULL);
        CHECK(teal_prepare(t, sql, strlen(sql), &s, &error) == bad[i].status);
        CHECK(!s && error.message && error.offset == (size_t)(at - sql));
    }
    const char embedded[] = COUNT_ALL "\0SELECT";
    CHECK(teal_prepare(t, embedded, sizeof(embedded) - 1, &s, &error) == TEAL_SYNTAX);
    CHECK(!s && error.offset == strlen(COUNT_ALL));
    CHECK(teal_prepare(t, embedded, strlen(COUNT_ALL), &s, &error) == TEAL_OK && !error.message);
    teal_release(s);
    teal_release(NULL);
    teal_table_destroy(t);
}

static void write_file(const char *path, const char *data, size_t length) {
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL);
    CHECK(fwrite(data, 1, length, file) == length);
    CHECK(fclose(file) == 0);
}

static void csv_errors(const char *path) {
    const struct {
        const char *data;
        size_t row;
        size_t field;
    } bad[] = {
        {"", 1, 0},
        {"event_id,amount ", 1, 0},
        {HEADER "\r", 1, 0},
        {HEADER "\n\n", 2, 2},
        {HEADER "\n1,2\r", 2, 2},
        {HEADER "\n1,2\r3,4", 2, 2},
        {HEADER "\n-,2", 2, 1},
        {HEADER "\n1,2\n3,-", 3, 2},
        {HEADER "\r\n1,2\r\n3,4,", 3, 3},
        {HEADER "\n\xff,8", 2, 1},
        {HEADER "\n1,-9223372036854775809", 2, 2},
        {HEADER "\n9223372036854775808,0", 2, 1}
    };
    teal_input *input = NULL;
    teal_error error;
    CHECK(teal_load_csv(NULL, 1, &input, NULL) == TEAL_INVALID && !input);
    CHECK(teal_load_csv(path, 0, &input, NULL) == TEAL_INVALID && !input);
    CHECK(teal_load_csv(path, 1, NULL, NULL) == TEAL_INVALID);
    CHECK(teal_input_table(NULL) == NULL);
    teal_input_destroy(NULL);
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        write_file(path, bad[i].data, strlen(bad[i].data));
        CHECK(teal_load_csv(path, 2, &input, &error) == TEAL_INPUT);
        CHECK(!input && error.message && error.row == bad[i].row && error.field == bad[i].field);
    }
    const char nul[] = HEADER "\n4,2\0\n";
    write_file(path, nul, sizeof(nul) - 1);
    CHECK(teal_load_csv(path, 2, &input, &error) == TEAL_INPUT);
    CHECK(!input && error.row == 2 && error.field == 2);
    CHECK(remove(path) == 0);
    CHECK(teal_load_csv(path, 2, &input, &error) == TEAL_INPUT && !input && !error.row);
}

static void csv_edges(const char *path) {
    const char *headers[] = {HEADER, HEADER "\n", HEADER "\r\n"};
    teal_result r;
    const int64_t bounds[] = {INT64_MIN, INT64_MAX};
    for (size_t i = 0; i < sizeof(headers) / sizeof(*headers); ++i) {
        write_file(path, headers[i], strlen(headers[i]));
        teal_input *input = NULL;
        CHECK(teal_load_csv(path, 1, &input, NULL) == TEAL_OK);
        teal_statement *s = prepare(teal_input_table(input), SUM);
        CHECK(teal_execute(s, bounds, 2, true, &r) == TEAL_OK && r.is_null && !r.blocks_total);
        teal_release(s);
        teal_input_destroy(input);
    }

    /* Long leading zeros with a CRLF split over a read boundary. */
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL);
    fputs(HEADER "\r\n", file);
    for (size_t i = sizeof(HEADER) + 1; i < 16384 - 4; ++i) fputc('0', file);
    fputs("1,7\r\n,-1\r\n-9223372036854775808,-9223372036854775808\r\n"
          "9223372036854775807,1\r\n0,", file);
    CHECK(fclose(file) == 0);
    teal_input *input = NULL;
    CHECK(teal_load_csv(path, 2, &input, NULL) == TEAL_OK);
    CHECK(remove(path) == 0);
    teal_statement *s = prepare(teal_input_table(input), SUM);
    for (int prune = 0; prune < 2; ++prune) {
        CHECK(teal_execute(s, bounds, 2, prune, &r) == TEAL_OK);
        CHECK(!r.is_null && r.value == INT64_MIN + 7 && r.rows_matched == 3);
    }
    teal_release(s);
    teal_input_destroy(input);
}

static void csv_blocks(const char *path) {
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL);
    fputs(HEADER "\n", file);
    int64_t total = 0;
    for (size_t i = 0; i < TEAL_DEFAULT_BLOCK_ROWS; ++i) {
        if (i % 9 == 0) fputs("1,\n", file);
        else {
            fprintf(file, "1,%zu\n", i);
            total += (int64_t)i;
        }
    }
    fputs("2,7\n,5\n2,", file);
    CHECK(fclose(file) == 0);
    teal_input *input = NULL;
    CHECK(teal_load_csv(path, TEAL_DEFAULT_BLOCK_ROWS, &input, NULL) == TEAL_OK);
    const teal_table *table = teal_input_table(input);
    teal_statement *s = prepare(table, SUM);
    teal_range_plan plan;
    CHECK(teal_prepare_range(table, TEAL_SUM_AMOUNT, &plan) == TEAL_OK);
    for (int prune = 0; prune < 2; ++prune) {
        for (int64_t lo = 1; lo <= 2; ++lo) {
            int64_t bounds[] = {lo, lo + 1};
            teal_result sql, direct;
            CHECK(teal_execute(s, bounds, 2, prune, &sql) == TEAL_OK);
            CHECK(teal_execute_range(&plan, lo, lo + 1, prune, &direct) == TEAL_OK);
            CHECK(!sql.is_null && sql.value == (lo == 1 ? total : 7));
            CHECK(sql.rows_matched == (lo == 1 ? TEAL_DEFAULT_BLOCK_ROWS : 2));
            CHECK(sql.blocks_total == 2 && sql.blocks_skipped == (prune ? 1u : 0u));
            size_t scanned = lo == 1 ? TEAL_DEFAULT_BLOCK_ROWS : 3;
            CHECK(sql.rows_scanned == (prune ? scanned : TEAL_DEFAULT_BLOCK_ROWS + 3));
            CHECK(sql.value == direct.value && sql.is_null == direct.is_null &&
                  sql.rows_scanned == direct.rows_scanned && sql.rows_matched == direct.rows_matched &&
                  sql.blocks_total == direct.blocks_total && sql.blocks_skipped == direct.blocks_skipped);
        }
    }
    teal_release(s);
    teal_input_destroy(input);

    /* A late invalid field must discard both grown columns and their bitmaps. */
    file = fopen(path, "ab");
    CHECK(file != NULL);
    fputs("\n2,bad", file);
    CHECK(fclose(file) == 0);
    teal_error error;
    CHECK(teal_load_csv(path, TEAL_DEFAULT_BLOCK_ROWS, &input, &error) == TEAL_INPUT);
    CHECK(!input && error.message && error.row == TEAL_DEFAULT_BLOCK_ROWS + 5 && error.field == 2);
    CHECK(remove(path) == 0);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    reuse();
    diagnostics();
    csv_errors(argv[1]);
    csv_edges(argv[1]);
    csv_blocks(argv[1]);
    printf("Teal SQL tests passed (%zu assertions)\n", checks);
    return 0;
}
