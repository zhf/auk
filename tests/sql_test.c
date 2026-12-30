#include "auk.h"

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
static auk_statement *prepare(const auk_table *table, const char *sql) {
    size_t length = strlen(sql);
    char *text = malloc(length);
    CHECK(text != NULL);
    memcpy(text, sql, length);
    auk_statement *s = NULL;
    auk_error error;
    CHECK(auk_prepare(table, text, length, &s, &error) == AUK_OK);
    CHECK(s && !error.message);
    memset(text, 0, length);
    free(text);
    return s;
}

static void reuse(void) {
    const int64_t k[] = {1, 2, 3, 4, 5, 6, 7, 8};
    const int64_t a[] = {INT64_MAX, 1, -1, 99, INT64_MIN, -1, 1, 42};
    const uint8_t keys[] = {0x7f}, amounts[] = {0xf7};
    auk_table *table = NULL;
    CHECK(auk_table_create((auk_column){k, keys}, (auk_column){a, amounts}, 8, 2, &table) == AUK_OK);
    auk_statement *sum = prepare(table, SUM);
    auk_statement *all = prepare(table, COUNT_ALL);
    auk_statement *count = prepare(table, COUNT_AMOUNT);
    auk_statement *literal = prepare(table,
        " \vSeLeCt cOuNt( AMOUNT ) FrOm EVENTS\fWHERE EVENT_ID >= -0001 AND event_id < 5;\r\n");
    auk_result r;
    int64_t bounds[] = {1, 3};
    CHECK(auk_execute(NULL, bounds, 2, true, &r) == AUK_INVALID);
    CHECK(auk_execute(sum, bounds, 2, true, NULL) == AUK_INVALID);
    CHECK(auk_execute(sum, NULL, 2, true, &r) == AUK_INVALID);
    CHECK(auk_execute(sum, NULL, 0, true, &r) == AUK_ARGUMENT_COUNT);
    CHECK(auk_execute(sum, bounds, 1, true, &r) == AUK_ARGUMENT_COUNT);
    CHECK(auk_execute(sum, bounds, SIZE_MAX, true, &r) == AUK_ARGUMENT_COUNT);
    CHECK(auk_execute(literal, bounds, 2, true, &r) == AUK_ARGUMENT_COUNT);
    for (int prune = 0; prune < 2; ++prune) {
        bounds[0] = 1;
        bounds[1] = 3;
        CHECK(auk_execute(sum, bounds, 2, prune, &r) == AUK_OVERFLOW);
        bounds[1] = 5;
        CHECK(auk_execute(sum, bounds, 2, prune, &r) == AUK_OK);
        CHECK(!r.is_null && r.value == INT64_MAX && r.rows_matched == 4);
        CHECK(r.blocks_total == 4 && r.blocks_skipped == (prune ? 2u : 0u));
        CHECK(r.rows_scanned == (prune ? 4u : 8u));
        CHECK(auk_execute(literal, NULL, 0, prune, &r) == AUK_OK);
        CHECK(!r.is_null && r.value == 3 && r.rows_matched == 4);
        bounds[0] = 4;
        CHECK(auk_execute(sum, bounds, 2, prune, &r) == AUK_OK && r.is_null && r.rows_matched == 1);
        CHECK(auk_execute(all, bounds, 2, prune, &r) == AUK_OK && r.value == 1 && !r.is_null);
        CHECK(auk_execute(count, bounds, 2, prune, &r) == AUK_OK && r.value == 0 && !r.is_null);
        bounds[0] = 5;
        bounds[1] = 7;
        CHECK(auk_execute(sum, bounds, 2, prune, &r) == AUK_OVERFLOW);
        bounds[1] = 9;
        CHECK(auk_execute(sum, bounds, 2, prune, &r) == AUK_OK);
        CHECK(!r.is_null && r.value == INT64_MIN && r.rows_matched == 3);
        bounds[1] = 1;
        CHECK(auk_execute(sum, bounds, 2, prune, &r) == AUK_OK && r.is_null && !r.rows_matched);
        CHECK(r.blocks_skipped == (prune ? 4u : 0u) && r.rows_scanned == (prune ? 0u : 8u));
    }
    auk_release(literal);
    auk_release(count);
    auk_release(all);
    auk_release(sum);
    auk_table_destroy(table);
}

static void diagnostics(void) {
    const struct {
        const char *sql;
        const char *at;
        auk_status status;
    } bad[] = {
        {"", NULL, AUK_SYNTAX},
        {"SELECT COUNT(*", NULL, AUK_SYNTAX},
        {"SELECT COUNT(*) FROM events WHERE event_id >= ? AND event_id <", NULL, AUK_SYNTAX},
        {"SELECT COUNT(1)" FILTER, "1", AUK_SYNTAX},
        {"SELECT COUNT(unknown)" FILTER, "unknown", AUK_BINDING},
        {"SELECT CAST(SUM(id) AS BIGINT)" FILTER, "id", AUK_BINDING},
        {"SELECT CAST(SUM(amount) AS INT)" FILTER, "INT", AUK_SYNTAX},
        {"SELECT COUNT(*) FROM events2 WHERE event_id>=? AND event_id<?", "events2", AUK_BINDING},
        {"SELECT COUNT(*) FROM events WHERE amount>=? AND event_id<?", "amount", AUK_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=? AND id<?", "id<?", AUK_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=0 AND event_id<?", "?", AUK_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=? AND event_id<0", "0", AUK_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=-9223372036854775809 AND event_id<0",
            "-922", AUK_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=0 AND event_id<9223372036854775808",
            "922", AUK_BINDING},
        {"SELECT COUNT(*) FROM events WHERE event_id>=- 1 AND event_id<2", "-", AUK_SYNTAX},
        {COUNT_ALL "; ;x", ";x", AUK_SYNTAX},
        {COUNT_ALL ";\xff", "\xff", AUK_SYNTAX},
        {COUNT_ALL " --", "--", AUK_SYNTAX},
    };
    auk_column empty = {NULL, NULL};
    auk_table *t = NULL;
    CHECK(auk_table_create(empty, empty, 0, 1, &t) == AUK_OK);
    auk_statement *s = NULL;
    auk_error error;
    CHECK(auk_prepare(NULL, "", 0, &s, NULL) == AUK_INVALID && !s);
    CHECK(auk_prepare(t, NULL, 0, &s, NULL) == AUK_INVALID && !s);
    CHECK(auk_prepare(t, "", 0, NULL, NULL) == AUK_INVALID);
    CHECK(auk_prepare(t, "", 0, &s, NULL) == AUK_SYNTAX && !s);
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        const char *sql = bad[i].sql;
        const char *at = bad[i].at ? strstr(sql, bad[i].at) : sql + strlen(sql);
        CHECK(at != NULL);
        CHECK(auk_prepare(t, sql, strlen(sql), &s, &error) == bad[i].status);
        CHECK(!s && error.message && error.offset == (size_t)(at - sql));
    }
    const char embedded[] = COUNT_ALL "\0SELECT";
    CHECK(auk_prepare(t, embedded, sizeof(embedded) - 1, &s, &error) == AUK_SYNTAX);
    CHECK(!s && error.offset == strlen(COUNT_ALL));
    CHECK(auk_prepare(t, embedded, strlen(COUNT_ALL), &s, &error) == AUK_OK && !error.message);
    auk_release(s);
    auk_release(NULL);
    auk_table_destroy(t);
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
    auk_input *input = NULL;
    auk_error error;
    CHECK(auk_load_csv(NULL, 1, &input, NULL) == AUK_INVALID && !input);
    CHECK(auk_load_csv(path, 0, &input, NULL) == AUK_INVALID && !input);
    CHECK(auk_load_csv(path, 1, NULL, NULL) == AUK_INVALID);
    CHECK(auk_input_table(NULL) == NULL);
    auk_input_destroy(NULL);
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        write_file(path, bad[i].data, strlen(bad[i].data));
        CHECK(auk_load_csv(path, 2, &input, &error) == AUK_INPUT);
        CHECK(!input && error.message && error.row == bad[i].row && error.field == bad[i].field);
    }
    const char nul[] = HEADER "\n4,2\0\n";
    write_file(path, nul, sizeof(nul) - 1);
    CHECK(auk_load_csv(path, 2, &input, &error) == AUK_INPUT);
    CHECK(!input && error.row == 2 && error.field == 2);
    CHECK(remove(path) == 0);
    CHECK(auk_load_csv(path, 2, &input, &error) == AUK_INPUT && !input && !error.row);
}

static void csv_edges(const char *path) {
    const char *headers[] = {HEADER, HEADER "\n", HEADER "\r\n"};
    auk_result r;
    const int64_t bounds[] = {INT64_MIN, INT64_MAX};
    for (size_t i = 0; i < sizeof(headers) / sizeof(*headers); ++i) {
        write_file(path, headers[i], strlen(headers[i]));
        auk_input *input = NULL;
        CHECK(auk_load_csv(path, 1, &input, NULL) == AUK_OK);
        auk_statement *s = prepare(auk_input_table(input), SUM);
        CHECK(auk_execute(s, bounds, 2, true, &r) == AUK_OK && r.is_null && !r.blocks_total);
        auk_release(s);
        auk_input_destroy(input);
    }

    /* Long leading zeros with a CRLF split over a read boundary. */
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL);
    fputs(HEADER "\r\n", file);
    for (size_t i = sizeof(HEADER) + 1; i < 16384 - 4; ++i) fputc('0', file);
    fputs("1,7\r\n,-1\r\n-9223372036854775808,-9223372036854775808\r\n"
          "9223372036854775807,1\r\n0,", file);
    CHECK(fclose(file) == 0);
    auk_input *input = NULL;
    CHECK(auk_load_csv(path, 2, &input, NULL) == AUK_OK);
    CHECK(remove(path) == 0);
    auk_statement *s = prepare(auk_input_table(input), SUM);
    for (int prune = 0; prune < 2; ++prune) {
        CHECK(auk_execute(s, bounds, 2, prune, &r) == AUK_OK);
        CHECK(!r.is_null && r.value == INT64_MIN + 7 && r.rows_matched == 3);
    }
    auk_release(s);
    auk_input_destroy(input);
}

static void csv_blocks(const char *path) {
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL);
    fputs(HEADER "\n", file);
    int64_t total = 0;
    for (size_t i = 0; i < AUK_DEFAULT_BLOCK_ROWS; ++i) {
        if (i % 9 == 0) fputs("1,\n", file);
        else {
            fprintf(file, "1,%zu\n", i);
            total += (int64_t)i;
        }
    }
    fputs("2,7\n,5\n2,", file);
    CHECK(fclose(file) == 0);
    auk_input *input = NULL;
    CHECK(auk_load_csv(path, AUK_DEFAULT_BLOCK_ROWS, &input, NULL) == AUK_OK);
    const auk_table *table = auk_input_table(input);
    auk_statement *s = prepare(table, SUM);
    auk_range_plan plan;
    CHECK(auk_prepare_range(table, AUK_SUM_AMOUNT, &plan) == AUK_OK);
    for (int prune = 0; prune < 2; ++prune) {
        for (int64_t lo = 1; lo <= 2; ++lo) {
            int64_t bounds[] = {lo, lo + 1};
            auk_result sql, direct;
            CHECK(auk_execute(s, bounds, 2, prune, &sql) == AUK_OK);
            CHECK(auk_execute_range(&plan, lo, lo + 1, prune, &direct) == AUK_OK);
            CHECK(!sql.is_null && sql.value == (lo == 1 ? total : 7));
            CHECK(sql.rows_matched == (lo == 1 ? AUK_DEFAULT_BLOCK_ROWS : 2));
            CHECK(sql.blocks_total == 2 && sql.blocks_skipped == (prune ? 1u : 0u));
            size_t scanned = lo == 1 ? AUK_DEFAULT_BLOCK_ROWS : 3;
            CHECK(sql.rows_scanned == (prune ? scanned : AUK_DEFAULT_BLOCK_ROWS + 3));
            CHECK(sql.value == direct.value && sql.is_null == direct.is_null &&
                  sql.rows_scanned == direct.rows_scanned && sql.rows_matched == direct.rows_matched &&
                  sql.blocks_total == direct.blocks_total && sql.blocks_skipped == direct.blocks_skipped);
        }
    }
    auk_release(s);
    auk_input_destroy(input);

    /* A late invalid field must discard both grown columns and their bitmaps. */
    file = fopen(path, "ab");
    CHECK(file != NULL);
    fputs("\n2,bad", file);
    CHECK(fclose(file) == 0);
    auk_error error;
    CHECK(auk_load_csv(path, AUK_DEFAULT_BLOCK_ROWS, &input, &error) == AUK_INPUT);
    CHECK(!input && error.message && error.row == AUK_DEFAULT_BLOCK_ROWS + 5 && error.field == 2);
    CHECK(remove(path) == 0);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    reuse();
    diagnostics();
    csv_errors(argv[1]);
    csv_edges(argv[1]);
    csv_blocks(argv[1]);
    printf("Auk SQL tests passed (%zu assertions)\n", checks);
    return 0;
}
