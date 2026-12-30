/* Exercise the adapter's table provider through the catalog with pruning
 * enabled and disabled. Compare both paths with a separate scalar loop. */
#include "adapter.h"
#include <limits.h>

static unsigned checks;
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        if (!(x)) {                                                                                     \
            fprintf(stderr, "column test failed at line %d: %s\n", __LINE__, #x);                       \
            exit(1);                                                                                    \
        }                                                                                               \
        checks++;                                                                                       \
    } while (0)

static duckdb_result query(duckdb_connection conn, const char *sql) {
    duckdb_result r;
    if (duckdb_query(conn, sql, &r)) {
        fprintf(stderr, "%s\n%s\n", sql, duckdb_result_error(&r));
        exit(1);
    }
    return r;
}
static void exec_sql(duckdb_connection conn, const char *sql) {
    duckdb_result r = query(conn, sql);
    duckdb_destroy_result(&r);
}

enum { BLOCK = TEAL_DEFAULT_BLOCK_ROWS, ROWS = BLOCK * 3 + 17 };
typedef struct {
    int64_t key, value;
    bool null_key, null_value;
} sample;

static sample fixture(int i) {
    sample v = {.key = 0, .value = (i * 53 % 997) - 500, .null_value = i % 13 == 0};
    if (i < BLOCK)
        v.null_key = true;
    else if (i < 2 * BLOCK)
        v.key = (i - 2 * BLOCK) / 2 - 1; /* sorted, repeated, negative */
    else if (i < 3 * BLOCK) {
        v.key = (i * 3253) % BLOCK;
        v.null_key = i % 11 == 0;
    } else {
        v.key = i == 3 * BLOCK ? INT64_MIN : INT64_MAX - (ROWS - 1 - i);
    }
    return v;
}

static void populate(duckdb_connection conn) {
    exec_sql(conn, "CREATE TABLE t(k BIGINT, v BIGINT)");
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(conn, "INSERT INTO t VALUES (?,?)", &p));
    for (int i = 0; i < ROWS; i++) {
        sample v = fixture(i);
        CHECK(!(v.null_key ? duckdb_bind_null(p, 1) : duckdb_bind_int64(p, 1, v.key)));
        CHECK(!(v.null_value ? duckdb_bind_null(p, 2) : duckdb_bind_int64(p, 2, v.value)));
        CHECK(!duckdb_execute_prepared(p, NULL));
    }
    duckdb_destroy_prepare(&p);
}

static void compare(duckdb_connection conn, const teal_program *p, int64_t lo, int64_t hi,
                    bool null_lo) {
    int64_t sum = 0, count = 0, valid = 0, min = INT64_MAX, max = INT64_MIN;
    size_t scanned = 0, skipped = 0;
    const int edges[] = {0, 16, 64, 256, 1024, 4096, BLOCK, 2 * BLOCK, 3 * BLOCK, ROWS};
    for (size_t block = 1; block < sizeof(edges) / sizeof(*edges); block++) {
        int64_t first = INT64_MAX, last = INT64_MIN;
        int b = edges[block - 1], end = edges[block];
        for (int i = b; i < end; i++) {
            sample v = fixture(i);
            if (v.null_key)
                continue;
            if (v.key < first)
                first = v.key;
            if (v.key > last)
                last = v.key;
            if (null_lo || v.key < lo || v.key >= hi)
                continue;
            count++;
            if (v.null_value)
                continue;
            valid++;
            if (v.value < min)
                min = v.value;
            if (v.value > max)
                max = v.value;
            sum += v.value;
        }
        if (null_lo || (lo < hi && first <= last && first < hi && last >= lo))
            scanned += end - b;
        else
            skipped++;
    }
    cell args[] = {{.as.i = lo, .is_null = null_lo}, {.as.i = hi}};
    for (int prune = 0; prune <= 1; prune++) {
        teal_run_options options = {.no_prune = !prune};
        teal_output *out = NULL;
        CHECK(!teal_run(dc_conn(conn)->db->catalog, p, args, 2, &options, &out, NULL));
        teal_run_stats stats = teal_output_stats(out);
        CHECK(stats.scanned == (prune ? scanned : ROWS));
        CHECK(stats.skipped == (prune ? skipped : 0));
        const cell *row;
        CHECK(!teal_output_next(out, &row) && row);
        CHECK(!row[0].is_null && row[0].as.i == count);
        CHECK(!row[1].is_null && row[1].as.i == valid);
        for (int j = 2; j < 6; j++)
            CHECK(row[j].is_null == !valid);
        if (valid) {
            CHECK(row[2].as.i == sum);
            CHECK(row[3].as.i == min);
            CHECK(row[4].as.i == max);
            CHECK(row[5].as.real == (double)sum / valid);
        }
        CHECK(!teal_output_next(out, &row) && !row);
        teal_output_destroy(out);
    }
}

static void ranges(duckdb_connection conn) {
    populate(conn);
    const char *sql = "SELECT COUNT(*), COUNT(v), SUM(v)::BIGINT, MIN(v), MAX(v), AVG(v) FROM t "
                      "WHERE k >= ? AND k < ?";
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(conn, sql, &p));
    const int64_t edges[][2] = {{INT64_MIN, INT64_MAX},
                                {INT64_MIN, INT64_MIN + 1},
                                {INT64_MAX - 1, INT64_MAX},
                                {-512, -4},
                                {-1, 1},
                                {0, BLOCK},
                                {123, 134},
                                {BLOCK, BLOCK + 10},
                                {7, 7},
                                {42, -42},
                                {INT64_MAX, INT64_MIN}};
    for (size_t i = 0; i < sizeof(edges) / sizeof(*edges); i++)
        compare(conn, dc_stmt(p)->program, edges[i][0], edges[i][1], false);
    compare(conn, dc_stmt(p)->program, 0, 20, true);
    duckdb_destroy_prepare(&p);

    /* Different inputs and DISTINCT must use ordinary expression evaluation. */
    duckdb_result r = query(conn, "SELECT COUNT(DISTINCT k),SUM(k)::BIGINT,SUM(v+1)::BIGINT "
                                  "FROM t WHERE k >= -5 AND k < 0");
    int64_t keys = 0, increments = 0;
    for (int i = BLOCK; i < 2 * BLOCK; i++) {
        sample v = fixture(i);
        if (v.key >= -5) {
            keys += v.key;
            if (!v.null_value)
                increments += v.value + 1;
        }
    }
    CHECK(duckdb_value_int64(&r, 0, 0) == 5);
    CHECK(duckdb_value_int64(&r, 1, 0) == keys);
    CHECK(duckdb_value_int64(&r, 2, 0) == increments);
    duckdb_destroy_result(&r);
    exec_sql(conn, "DROP TABLE t");
}

static void rollback(duckdb_connection conn) {
    exec_sql(conn, "CREATE TABLE undo(label VARCHAR, k INTEGER)");
    duckdb_prepared_statement insert, read;
    CHECK(!duckdb_prepare(conn, "INSERT INTO undo VALUES (?,?)", &insert));
    CHECK(!duckdb_bind_varchar(insert, 1, "a retained string in an older block"));
    CHECK(!duckdb_prepare(conn, "SELECT SUM(k)::BIGINT FROM undo WHERE k>=? AND k<?", &read));
    CHECK(!duckdb_bind_int32(read, 1, 8000));
    CHECK(!duckdb_bind_int32(read, 2, 9000));
    int64_t sum = 0;
    for (int i = 0; i < 8191; i++) {
        CHECK(!duckdb_bind_int32(insert, 2, i));
        CHECK(!duckdb_execute_prepared(insert, NULL));
        if (i >= 8000)
            sum += i;
    }
    duckdb_destroy_prepare(&insert);
    dc_database *db = dc_conn(conn)->db;
    size_t before = db->memory.used;
    duckdb_result r;
    CHECK(duckdb_query(conn,
                       "INSERT INTO undo VALUES ('tail',NULL),('new block',-10),"
                       "('bad',2147483648)",
                       &r) == DuckDBError);
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_CONVERSION);
    duckdb_destroy_result(&r);
    CHECK(db->memory.used == before);
    CHECK(!duckdb_execute_prepared(read, &r));
    CHECK(duckdb_value_int64(&r, 0, 0) == sum);
    duckdb_destroy_result(&r);
    exec_sql(conn, "INSERT INTO undo VALUES ('last',8191),('new',8192),(NULL,NULL)");
    CHECK(!duckdb_execute_prepared(read, &r));
    CHECK(duckdb_value_int64(&r, 0, 0) == sum + 8191 + 8192);
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&read);
    r = query(conn, "SELECT label FROM undo WHERE k>=8190 AND k<8193 ORDER BY k");
    CHECK(duckdb_row_count(&r) == 3);
    CHECK(!strcmp(duckdb_value_varchar_internal(&r, 0, 0), "a retained string in an older block"));
    CHECK(!strcmp(duckdb_value_varchar_internal(&r, 0, 1), "last"));
    CHECK(!strcmp(duckdb_value_varchar_internal(&r, 0, 2), "new"));
    duckdb_destroy_result(&r);
    exec_sql(conn, "DROP TABLE undo");
    CHECK(!db->memory.used);
}

static void boundaries(duckdb_connection conn) {
    exec_sql(conn, "CREATE TABLE limits(k INTEGER, x BIGINT)");
    exec_sql(conn, "INSERT INTO limits VALUES (0,9223372036854775807),(1,1),(2,-1),(3,NULL)");
    CHECK(dc_conn(conn)->db->memory.used < 1024);
    duckdb_result r = query(conn, "SELECT SUM(x) FROM limits WHERE k>=0 AND k<2");
    duckdb_hugeint v = duckdb_value_hugeint(&r, 0, 0);
    CHECK(v.upper == 0 && v.lower == UINT64_C(9223372036854775808));
    duckdb_destroy_result(&r);
    CHECK(duckdb_query(conn, "SELECT SUM(x)::BIGINT FROM limits WHERE k>=0 AND k<2", &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_CONVERSION);
    duckdb_destroy_result(&r);
    r = query(conn, "SELECT SUM(x)::BIGINT FROM limits HAVING COUNT(*)=4");
    CHECK(duckdb_value_int64(&r, 0, 0) == INT64_MAX);
    duckdb_destroy_result(&r);
    r = query(conn, "SELECT SUM(x), COUNT(x), COUNT(*) FROM limits WHERE k>=3 AND k<4");
    CHECK(duckdb_value_is_null(&r, 0, 0));
    CHECK(duckdb_value_int64(&r, 1, 0) == 0 && duckdb_value_int64(&r, 2, 0) == 1);
    duckdb_destroy_result(&r);
    exec_sql(conn, "CREATE TABLE copy AS SELECT k, x::HUGEINT AS wide, k::DOUBLE AS d FROM limits");
    exec_sql(conn, "DROP TABLE limits");
    r = query(conn, "SELECT wide,d FROM copy WHERE k>=0 AND k<4 ORDER BY k");
    CHECK(duckdb_row_count(&r) == 4);
    CHECK(duckdb_value_hugeint(&r, 0, 0).lower == INT64_MAX);
    CHECK(duckdb_value_hugeint(&r, 0, 2).upper == -1 && duckdb_value_double(&r, 1, 2) == 2.0);
    CHECK(duckdb_value_is_null(&r, 0, 3));
    duckdb_destroy_result(&r);
    exec_sql(conn, "DROP TABLE copy");
}

/* The incoming dictionary assigns different codes to existing labels.
 * Transfer into an indexed table, then use the same handle again. */
static void linked_batches(duckdb_connection c) {
    exec_sql(
        c, "CREATE TABLE growing AS SELECT i AS id,CASE WHEN i%2=0 THEN 'old' ELSE 'same' END AS label "
           "FROM range(8192) t(i)");
    dc_database *db = dc_conn(c)->db;
    source *src = r_find(db->catalog, "growing");
    column_store *t = src->store;
    CHECK(t->indexed);
    dc_block *tail = t->last;
    duckdb_appender a;
    CHECK(!duckdb_appender_create(c, NULL, "growing", &a));
    for (int i = 0; i < BLOCK + 1; i++) {
        CHECK(!duckdb_append_int64(a, 8192 + i));
        char buf[40];
        snprintf(buf, sizeof(buf), "item-%d", i % 587);
        if (i % 13 == 0)
            CHECK(!duckdb_append_null(a));
        else
            CHECK(!duckdb_append_varchar(a, i % 3 == 0 ? "same" : buf));
        CHECK(!duckdb_appender_end_row(a));
    }
    CHECK(t->n == 8192 && t->indexed && !tail->next);
    CHECK(!duckdb_appender_flush(a));
    CHECK(t->n == 8192 + BLOCK + 1 && !t->indexed && tail->next && tail->next->count == 16);
    CHECK(!duckdb_append_int64(a, -1));
    CHECK(!duckdb_append_varchar(a, "old"));
    CHECK(!duckdb_appender_end_row(a));
    CHECK(!duckdb_appender_destroy(&a));
    duckdb_result r = query(c, "SELECT label FROM growing WHERE id>=8192 ORDER BY id");
    CHECK(duckdb_row_count(&r) == BLOCK + 1);
    for (int i = 0; i < BLOCK + 1; i++) {
        char buf[40];
        snprintf(buf, sizeof(buf), "item-%d", i % 587);
        const char *v = duckdb_value_varchar_internal(&r, 0, i);
        if (i % 13 == 0)
            CHECK(!v);
        else
            CHECK(v && !strcmp(v, i % 3 == 0 ? "same" : buf));
    }
    duckdb_destroy_result(&r);
    /* A failed chunk can leave rolled-back codes behind the last
     * committed row. Reuse those positions as NULL in a large flush. */
    CHECK(!duckdb_appender_create(c, NULL, "growing", &a));
    CHECK(!duckdb_append_int64(a, -2));
    CHECK(!duckdb_append_varchar(a, "same"));
    CHECK(!duckdb_appender_end_row(a));
    duckdb_logical_type types[] = {duckdb_appender_column_type(a, 0), duckdb_appender_column_type(a, 1)};
    duckdb_data_chunk chunk = duckdb_create_data_chunk(types, 2);
    CHECK(chunk);
    duckdb_destroy_logical_type(types);
    duckdb_destroy_logical_type(types + 1);
    duckdb_vector labels = duckdb_data_chunk_get_vector(chunk, 1);
    for (unsigned i = 0; i < 15; i++) {
        char tmp[12];
        snprintf(tmp, sizeof(tmp), "extra-%u", i);
        duckdb_vector_assign_string_element(labels, i, tmp);
    }
    duckdb_data_chunk_set_size(chunk, 15);
    ((duckdb_string_t *)duckdb_vector_get_data(labels))[14].value.inlined.inlined[0] = (char)0xff;
    CHECK(duckdb_append_data_chunk(a, chunk) == DuckDBError);
    duckdb_destroy_data_chunk(&chunk);
    for (int i = 1; i < BLOCK; i++) {
        CHECK(!duckdb_append_int64(a, -2 - i));
        CHECK(!duckdb_append_null(a));
        CHECK(!duckdb_appender_end_row(a));
    }
    CHECK(!duckdb_appender_destroy(&a));
    r = query(c, "SELECT COUNT(*),COUNT(label) FROM growing WHERE id<=-2");
    CHECK(duckdb_value_int64(&r, 0, 0) == BLOCK && duckdb_value_int64(&r, 1, 0) == 1);
    duckdb_destroy_result(&r);
    /* A failed dictionary translation must undo the entire flush. */
    size_t used = db->memory.used, max = db->memory.max, words = t->dict.count;
    CHECK(!duckdb_appender_create(c, NULL, "growing", &a));
    for (int i = 0; i < BLOCK; i++) {
        char buf[48];
        snprintf(buf, sizeof(buf), "new-value-%d", i);
        CHECK(!duckdb_append_int64(a, i));
        CHECK(!duckdb_append_varchar(a, buf));
        CHECK(!duckdb_appender_end_row(a));
    }
    db->memory.max = used + 400000;
    CHECK(duckdb_appender_flush(a) == DuckDBError);
    CHECK(duckdb_appender_destroy(&a) == DuckDBError);
    db->memory.max = max;
    CHECK(db->memory.used == used && t->dict.count == words && t->n == 8192 + 2 * BLOCK + 2);
    exec_sql(c, "DROP TABLE growing");
    CHECK(!db->memory.used);
}

int main(void) {
    duckdb_database db;
    duckdb_connection conn;
    CHECK(!duckdb_open(NULL, &db));
    CHECK(!duckdb_connect(db, &conn));
    linked_batches(conn);
    ranges(conn);
    CHECK(!dc_conn(conn)->db->memory.used);
    rollback(conn);
    boundaries(conn);
    CHECK(!dc_conn(conn)->db->memory.used);
    duckdb_disconnect(&conn);
    duckdb_close(&db);
    printf("Teal adapter column tests passed (%u assertions)\n", checks);
    return 0;
}
