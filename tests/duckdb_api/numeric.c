/* Compare accelerated numeric reductions and direct vectors with the same
 * program in the row executor. Also check the public result/chunk lifetime. */
#include "adapter.h"
#include <float.h>

static unsigned checks;
static const char *current = "open";
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        checks++;                                                                                       \
        if (!(x)) {                                                                                     \
            fprintf(stderr, "numeric.c:%d: %s\n%s\n", __LINE__, #x, current);                           \
            exit(1);                                                                                    \
        }                                                                                               \
    } while (0)

static duckdb_result query(duckdb_connection c, const char *sql) {
    current = sql;
    duckdb_result r;
    if (duckdb_query(c, sql, &r)) {
        fprintf(stderr, "%s\n%s\n", sql, duckdb_result_error(&r));
        exit(1);
    }
    return r;
}

static void setup(duckdb_connection c, const char *sql) {
    duckdb_result r = query(c, sql);
    duckdb_destroy_result(&r);
}

static size_t width(duckdb_result *r, idx_t i) {
    duckdb_type type = duckdb_column_type(r, i);
    if (type == DUCKDB_TYPE_DECIMAL) {
        duckdb_logical_type t = duckdb_column_logical_type(r, i);
        type = duckdb_decimal_internal_type(t);
        duckdb_destroy_logical_type(&t);
    }
    switch (type) {
    case DUCKDB_TYPE_BOOLEAN:
        return sizeof(bool);
    case DUCKDB_TYPE_SMALLINT:
        return 2;
    case DUCKDB_TYPE_DATE:
    case DUCKDB_TYPE_INTEGER:
        return 4;
    case DUCKDB_TYPE_HUGEINT:
        return 16;
    case DUCKDB_TYPE_DOUBLE:
    case DUCKDB_TYPE_TIMESTAMP:
    case DUCKDB_TYPE_BIGINT:
        return 8;
    default:
        CHECK(false);
        return 0;
    }
}

static void compare(duckdb_connection c, const char *sql, bool direct, size_t budget) {
    current = sql;
    duckdb_prepared_statement h;
    if (duckdb_prepare(c, sql, &h)) {
        fprintf(stderr, "%s\n%s\n", sql, duckdb_prepare_error(h));
        exit(1);
    }
    dc_statement *stmt = dc_stmt(h);
    duckdb_result results[2] = {0};
    for (int j = 0; j < 2; j++) {
        teal_run_options opt = {.max_bytes = j ? 0 : budget, .no_prune = j != 0};
        column_sink sink = {.stmt = stmt};
        teal_output *out = NULL;
        teal_status rc = r_run_into(stmt->db->catalog, stmt->program, NULL, 0, &opt, &out, NULL, &sink);
        if (rc)
            fprintf(stderr, "mode %d: %s\n", j, teal_status_string(rc));
        CHECK(!rc);
        CHECK((sink.result.internal_data != NULL) == (!j && direct));
        if (sink.result.internal_data)
            results[j] = sink.result;
        else
            CHECK(!dc_result(results + j, stmt, out, 0));
        teal_output_destroy(out);
    }
    duckdb_destroy_prepare(&h);
    duckdb_result *a = results, *b = results + 1;
    idx_t n = duckdb_row_count(a);
    CHECK(duckdb_row_count(b) == n);
    CHECK(duckdb_column_count(a) == duckdb_column_count(b));
    for (idx_t j = 0; j < duckdb_column_count(a); j++) {
        CHECK(duckdb_column_type(a, j) == duckdb_column_type(b, j));
        CHECK(!strcmp(duckdb_column_name(a, j), duckdb_column_name(b, j)));
        if (n) {
            CHECK(!memcmp(duckdb_nullmask_data(a, j), duckdb_nullmask_data(b, j), n * sizeof(bool)));
            CHECK(!memcmp(duckdb_column_data(a, j), duckdb_column_data(b, j), n * width(a, j)));
        }
    }
    duckdb_destroy_result(a);
    duckdb_destroy_result(b);
}

static void populate(duckdb_connection c) {
    setup(c, "CREATE TABLE ids(i BIGINT)");
    setup(c, "INSERT INTO ids VALUES (0)");
    for (int n = 1; n < 8192; n *= 2) {
        char text[128];
        snprintf(text, sizeof(text), "INSERT INTO ids SELECT i+%d FROM ids ORDER BY i", n);
        setup(c, text);
    }
    setup(c, "CREATE TABLE t AS SELECT i,(i%19)::INTEGER AS k,"
             "CASE WHEN i%7=0 THEN NULL ELSE (i%113-55)::DOUBLE/8 END AS x,"
             "CASE WHEN i%11=0 THEN NULL ELSE ((i%123-61)*0.01)::DECIMAL(12,2) END AS price"
             " FROM ids ORDER BY i");
}

static void reductions(duckdb_connection c) {
    compare(c,
            "SELECT k,SUM(x*1.25::DOUBLE),AVG(x),MIN(x),MAX(x),COUNT(x),SUM(price*k),"
            "AVG(price),MIN(price),MAX(price),COUNT(price) FROM t GROUP BY k ORDER BY k",
            false, 131072);
    compare(c, "SELECT price, SUM(x*x),COUNT(*) FROM t GROUP BY price ORDER BY price", false, 131072);
    compare(c, "SELECT SUM(x/8),AVG(-x+1),SUM(price*0.0125+3.9),AVG(price/2) FROM t", false, 0);
    compare(c, "SELECT SUM(x),AVG(x),MIN(price),MAX(price) FROM t WHERE i<0", false, 0);
    compare(c, "SELECT SUM(price), COUNT(*),SUM(x),MIN(x) FROM t WHERE i<1", false, 0);
    compare(c,
            "SELECT k, SUM(price*1.1)::DECIMAL(8,2) FROM t WHERE i>=251 AND i<7800 "
            "GROUP BY k HAVING SUM(x)>0 ORDER BY k LIMIT 7",
            false, 65536);
    /* A float key must use SQL equality, not the integer bit pattern. */
    compare(c, "SELECT x, SUM(price), COUNT(*) FROM t GROUP BY x ORDER BY x", false, 0);
    setup(c, "CREATE TABLE delta AS SELECT i, CASE WHEN i=255 THEN 10000000000000000::DOUBLE "
             "ELSE CASE WHEN i=256 THEN -10000000000000000::DOUBLE ELSE CASE WHEN i=257 THEN 1::DOUBLE "
             "ELSE 0::DOUBLE END END END AS v FROM ids");
    duckdb_result r = query(c, "SELECT SUM(v) FROM delta");
    CHECK(duckdb_value_double(&r, 0, 0) == 1);
    duckdb_destroy_result(&r);
    setup(c, "CREATE TABLE d(k INTEGER,x DOUBLE)");
    setup(c, "INSERT INTO d VALUES(1,10000000000000000::DOUBLE),(1,-10000000000000000::DOUBLE),"
             "(1,1::DOUBLE),(2,NULL),(NULL,2::DOUBLE)");
    r = query(c, "SELECT SUM(d.x) FROM ids JOIN d ON ids.i=d.k");
    CHECK(duckdb_value_double(&r, 0, 0) == 1);
    duckdb_destroy_result(&r);
    compare(c, "SELECT t.k,d.x,t.price+0.01 FROM t LEFT JOIN d ON t.k=d.k WHERE t.i<1400", true, 0);
    compare(c,
            "SELECT t.k,SUM(t.x*d.x),SUM(t.price*2) FROM t LEFT JOIN d ON t.k=d.k "
            "WHERE t.i<1400 GROUP BY t.k",
            false, 0);
}

static void projections(duckdb_connection c) {
    compare(c, "SELECT i,x,price FROM t WHERE i>=100 AND i<4196", true, 160 * 1024);
    compare(c,
            "SELECT k,i+1,x*3-1,x/3,price+0.01,-price,price*k,price::DOUBLE,"
            "price::DECIMAL(4,1),price::DECIMAL(8,3),price::INTEGER FROM t WHERE k>=2",
            true, 0);
    compare(c, "SELECT x,price FROM t WHERE i<0", true, 0);
    compare(c, "SELECT i,k,x,price FROM t LIMIT 0", true, 0);
    compare(c, "SELECT i,x,price FROM t WHERE k<>5 LIMIT 4139 OFFSET 243", true, 0);
    compare(c, "SELECT i,x,price FROM t ORDER BY i DESC LIMIT 3", false, 0);
    compare(c, "SELECT DISTINCT k FROM t ORDER BY k", false, 0);
    compare(c, "SELECT i,x FROM t LIMIT 3", false, 512);
    setup(c, "CREATE TABLE stamps(flag BOOLEAN, d DATE, ts TIMESTAMP)");
    setup(c, "INSERT INTO stamps VALUES (TRUE,DATE '2001-01-01',TIMESTAMP '1999-12-31 12:34:56'),"
             "(NULL, NULL,NULL),(FALSE,DATE '1970-01-01',NULL)");
    compare(c, "SELECT flag,d,ts FROM stamps", true, 0);
    duckdb_result r = query(c, "SELECT i,price,x FROM t WHERE k<>5 LIMIT 4231 OFFSET 111");
    size_t i = 0, seen = 0;
    duckdb_data_chunk chunk;
    while ((chunk = duckdb_fetch_chunk(r))) {
        idx_t n = duckdb_data_chunk_get_size(chunk);
        duckdb_vector p = duckdb_data_chunk_get_vector(chunk, 1),
                      x = duckdb_data_chunk_get_vector(chunk, 2);
        int64_t *ids = duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 0));
        int64_t *prices = duckdb_vector_get_data(p);
        double *doubles = duckdb_vector_get_data(x);
        for (idx_t j = 0; j < n; j++) {
            while (i % 19 == 5 || seen < 111) {
                if (i % 19 != 5)
                    seen++;
                i++;
            }
            CHECK(ids[j] == (int64_t)i);
            CHECK(duckdb_validity_row_is_valid(duckdb_vector_get_validity(p), j) == (i % 11 != 0));
            CHECK(duckdb_validity_row_is_valid(duckdb_vector_get_validity(x), j) == (i % 7 != 0));
            if (i % 11)
                CHECK(prices[j] == (int64_t)(i % 123) - 61);
            if (i % 7)
                CHECK(doubles[j] == ((int)(i % 113) - 55) / 8.0);
            i++;
            seen++;
        }
        duckdb_destroy_data_chunk(&chunk);
    }
    CHECK(seen == 111 + 4231);
    duckdb_destroy_result(&r);
}

static void errors(duckdb_connection c) {
    /* Errors after a successful first vector must discard every partial row.
     * Rows beyond a LIMIT must never be evaluated. */
    duckdb_result r;
    CHECK(duckdb_query(c, "SELECT 1::DOUBLE/(i-513) FROM ids", &r) == DuckDBError);
    CHECK(duckdb_row_count(&r) == 0 && duckdb_result_error(&r));
    duckdb_destroy_result(&r);
    compare(c, "SELECT 1::DOUBLE/(i-513) FROM ids LIMIT 513", true, 0);
    CHECK(duckdb_query(c, "SELECT i::DECIMAL(3,0) FROM ids", &r) == DuckDBError);
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_CONVERSION);
    duckdb_destroy_result(&r);
    CHECK(duckdb_query(c, "SELECT 999999999999999999::DECIMAL(18,0)+i FROM ids", &r) == DuckDBError);
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_OUT_OF_RANGE);
    duckdb_destroy_result(&r);
    setup(c, "CREATE TABLE big(x DECIMAL(18,0))");
    setup(c, "INSERT INTO big VALUES (999999999999999999),(1)");
    CHECK(duckdb_query(c, "SELECT SUM(x) FROM big", &r) == DuckDBError);
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_OUT_OF_RANGE);
    duckdb_destroy_result(&r);
    setup(c, "INSERT INTO big VALUES (-1)");
    r = query(c, "SELECT SUM(x) FROM big");
    CHECK(duckdb_value_decimal(&r, 0, 0).value.lower == UINT64_C(999999999999999999));
    duckdb_destroy_result(&r);
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, "SELECT i*?::DOUBLE FROM ids", &p));
    CHECK(!duckdb_bind_double(p, 1, DBL_MAX));
    CHECK(duckdb_execute_prepared(p, &r) == DuckDBError);
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_OUT_OF_RANGE);
    duckdb_destroy_result(&r);
    CHECK(!duckdb_bind_double(p, 1, -0.0));
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(signbit(duckdb_value_double(&r, 0, 3)));
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
}

static duckdb_data_chunk retained(duckdb_connection c) {
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, "SELECT i,price*?::DECIMAL(3,1),x+?::DOUBLE FROM t WHERE i>=?", &p));
    CHECK(!duckdb_bind_decimal(p, 1, (duckdb_decimal){3, 1, {15, 0}}));
    CHECK(!duckdb_bind_double(p, 2, 1.25));
    CHECK(!duckdb_bind_int64(p, 3, 1));
    duckdb_result r;
    CHECK(!duckdb_execute_prepared(p, &r));
    duckdb_data_chunk chunk = duckdb_fetch_chunk(r);
    CHECK(chunk && duckdb_data_chunk_get_size(chunk) == 2048);
    duckdb_destroy_result(&r);
    CHECK(!duckdb_bind_null(p, 2));
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(duckdb_value_is_null(&r, 2, 0));
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
    setup(c, "DROP TABLE t");
    return chunk;
}

int main(void) {
    duckdb_database db;
    duckdb_connection c;
    CHECK(!duckdb_open(NULL, &db));
    CHECK(!duckdb_connect(db, &c));
    populate(c);
    reductions(c);
    projections(c);
    errors(c);
    duckdb_data_chunk chunk = retained(c);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    int64_t *ids = duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 0));
    int64_t *coefficients = duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 1));
    double *values = duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 2));
    CHECK(ids[0] == 1 && ids[2047] == 2048);
    CHECK(coefficients[0] == -60 * 15);
    CHECK(values[0] == -54 / 8.0 + 1.25);
    duckdb_destroy_data_chunk(&chunk);
    printf("Teal numeric and result tests passed (%u assertions)\n", checks);
    return 0;
}
