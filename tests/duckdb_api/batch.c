/* Compare identical bound programs with the optimized provider enabled
 * and disabled. Check error identity, NULLs, row order and workspace use. */
#include "adapter.h"

static unsigned checks;
static const char *current;
#define CHECK(expr)                                                                                     \
    do {                                                                                                \
        checks++;                                                                                       \
        if (!(expr)) {                                                                                  \
            fprintf(stderr, "batch.c:%d: %s\n%s\n", __LINE__, #expr, current);                          \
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

static void compare(duckdb_connection c, const char *sql, const cell *args, unsigned n, size_t budget,
                    teal_status expected) {
    current = sql;
    const dc_database *db = dc_conn(c)->db;
    dtype types[2] = {KIND(TEAL_BIGINT), KIND(TEAL_BIGINT)};
    teal_program *p = NULL;
    teal_error e[2] = {0};
    teal_output *out[2] = {0};
    teal_status rc = teal_compile_ex(db->catalog, sql, types, n, &db->options.sql, &p, e);
    if (rc)
        fprintf(stderr, "compile error %s\n", e[0].message);
    CHECK(rc == TEAL_OK);
    for (int i = 0; i < 2; ++i) {
        teal_run_options options = {.no_prune = i == 1, .max_bytes = i ? 0 : budget};
        rc = teal_run(db->catalog, p, args, n, &options, out + i, e + i);
        if (rc != expected)
            fprintf(stderr, "mode %d returned %s\n", i, teal_status_string(rc));
        CHECK(rc == expected);
    }
    if (expected) {
        CHECK(!out[0] && !out[1]);
        CHECK((!e[0].message && !e[1].message) ||
              (e[0].message && e[1].message && !strcmp(e[0].message, e[1].message)));
    } else {
        const teal_schema *schema = teal_output_schema(out[0]);
        CHECK(r_equal_schema(schema, teal_output_schema(out[1])));
        if (budget)
            CHECK(teal_output_stats(out[0]).peak_bytes <= budget);
        for (;;) {
            const cell *a, *b;
            CHECK(!teal_output_next(out[0], &a));
            CHECK(!teal_output_next(out[1], &b));
            CHECK((a != NULL) == (b != NULL));
            if (!a)
                break;
            for (unsigned i = 0; i < schema->count; ++i) {
                CHECK(a[i].is_null == b[i].is_null);
                if (!a[i].is_null)
                    CHECK(r_compare(a[i], b[i], schema->fields[i].type) == 0);
            }
        }
    }
    teal_output_destroy(out[0]);
    teal_output_destroy(out[1]);
    teal_program_destroy(p);
}

static void grouped(duckdb_connection c) {
    setup(c, "CREATE TABLE ids(i BIGINT)");
    setup(c, "INSERT INTO ids VALUES (0)");
    for (int n = 1; n < 32768; n *= 2) {
        char sql[128];
        snprintf(sql, sizeof(sql), "INSERT INTO ids SELECT i+%d FROM ids", n);
        setup(c, sql);
    }
    setup(c, "CREATE TABLE f AS SELECT i,CASE WHEN i%17=0 THEN NULL ELSE i%771-390 END AS k,"
             "CASE WHEN i%7=0 THEN NULL ELSE (i%115)-57 END AS v FROM ids");
    /* A row-per-input sort would exceed the restricted budgets here. */
    compare(c, "SELECT k,COUNT(*),COUNT(v),SUM(v*2+1),MIN(v),MAX(v),AVG(v) FROM f GROUP BY k", NULL, 0,
            1536 * 1024, TEAL_OK);
    compare(c,
            "SELECT k%17 AS g,SUM(-v),AVG(i+v) FROM f GROUP BY k%17 HAVING COUNT(*)>100 "
            "ORDER BY g DESC NULLS FIRST LIMIT 12 OFFSET 2",
            NULL, 0, 128 * 1024, TEAL_OK);
    compare(c, "SELECT k FROM f GROUP BY k", NULL, 0, 256 * 1024, TEAL_OK);
    compare(c, "SELECT k,COUNT(*) FROM f WHERE k IS NULL GROUP BY k", NULL, 0, 65536, TEAL_OK);
    compare(c, "SELECT k,COUNT(v) FROM f WHERE k IS NOT NULL GROUP BY k", NULL, 0, 512 * 1024, TEAL_OK);
    compare(c, "SELECT k, SUM(i*v) FROM f WHERE k>=-16 AND k<9 GROUP BY k", NULL, 0, 65536, TEAL_OK);
    compare(c, "SELECT k,COUNT(*) FROM f WHERE i>=20 AND i<20 GROUP BY k", NULL, 0, 65536, TEAL_OK);
    compare(c, "SELECT i%32 AS g, SUM(v) FROM f WHERE i>=16380 AND i<16489 GROUP BY i%32", NULL, 0,
            65536, TEAL_OK);
    cell args[2] = {{.as.i = 3}, {.as.i = -307}};
    const char *sql = "SELECT SUM((v+?)*i),MAX(i),COUNT(*) FROM f WHERE k>=?";
    compare(c, sql, args, 2, 65536, TEAL_OK);
    args[0].is_null = 1;
    compare(c, sql, args, 2, 65536, TEAL_OK);
    args[1].is_null = 1;
    compare(c, sql, args, 2, 65536, TEAL_OK);
    /* Unsupported conditional inputs and DISTINCT use ordinary evaluation. */
    compare(c, "SELECT k%3,COUNT(DISTINCT v),SUM(COALESCE(v,1)) FROM f GROUP BY k%3", NULL, 0, 0,
            TEAL_OK);
    compare(c, "SELECT k%5,v%7,COUNT(*) FROM f GROUP BY k%5,v%7", NULL, 0, 256 * 1024, TEAL_OK);
    compare(c, "SELECT v,k%7,COUNT(*) FROM f GROUP BY v,k%7", NULL, 0, 1024 * 1024, TEAL_OK);
}

static void joins(duckdb_connection c) {
    setup(c, "CREATE TABLE d(k BIGINT, factor BIGINT)");
    setup(c, "INSERT INTO d SELECT i%231-117,i%9 FROM ids WHERE i<4096");
    setup(c, "INSERT INTO d VALUES(NULL,21),(0,NULL)");
    compare(c,
            "SELECT f.k%31, SUM(f.v*d.factor), COUNT(d.factor),COUNT(*) FROM f "
            "LEFT JOIN d ON f.k=d.k WHERE f.i>=31 AND f.i<4048 GROUP BY f.k%31",
            NULL, 0, 512 * 1024, TEAL_OK);
    compare(c,
            "SELECT d.factor, MIN(f.i),MAX(f.v*d.factor) FROM f JOIN d ON f.k=d.k "
            "GROUP BY d.factor ORDER BY d.factor",
            NULL, 0, 512 * 1024, TEAL_OK);
    compare(c, "SELECT COUNT(*), COUNT(d.k) FROM f LEFT JOIN d ON f.k=d.k WHERE d.factor IS NULL", NULL,
            0, 256 * 1024, TEAL_OK);
    compare(c, "SELECT COUNT(*) FROM f JOIN d ON f.k=d.k", NULL, 0, 256 * 1024, TEAL_OK);
    setup(c, "CREATE TABLE sparse(k BIGINT,v BIGINT)");
    setup(c, "INSERT INTO sparse VALUES (-9223372036854775808,7),(9223372036854775807,3),"
             "(0,NULL),(NULL,4),(2,-2),(0,17)");
    setup(c, "INSERT INTO sparse SELECT 0,i FROM ids WHERE i<601");
    compare(c,
            "SELECT a.k, SUM(a.v*b.v), COUNT(*) FROM sparse a LEFT JOIN sparse b "
            "ON a.k=b.k WHERE a.v<3 GROUP BY a.k",
            NULL, 0, 65536, TEAL_OK);
    compare(c, "SELECT COUNT(*),SUM(a.v+b.v) FROM sparse a JOIN sparse b ON a.k=b.k", NULL, 0, 65536,
            TEAL_OK);
    setup(c, "CREATE TABLE empty(k INTEGER)");
    compare(c, "SELECT COUNT(*),SUM(d.k) FROM f LEFT JOIN empty d ON f.k=d.k", NULL, 0, 65536, TEAL_OK);
    compare(c, "SELECT COUNT(*),SUM(d.k) FROM f JOIN empty d ON f.k=d.k", NULL, 0, 65536, TEAL_OK);
    compare(c, "SELECT k,COUNT(*) FROM empty GROUP BY k", NULL, 0, 65536, TEAL_OK);
}

static void errors(duckdb_connection c) {
    setup(c, "CREATE TABLE bounds(i INTEGER,k BIGINT)");
    setup(c, "INSERT INTO bounds VALUES (0,1),(1,9223372036854775807),(2,-9223372036854775808),"
             "(2147483647,NULL)");
    compare(c, "SELECT SUM(k+1) FROM bounds", NULL, 0, 0, TEAL_OVERFLOW);
    compare(c, "SELECT SUM(-k) FROM bounds", NULL, 0, 0, TEAL_OVERFLOW);
    compare(c, "SELECT SUM(i+1) FROM bounds", NULL, 0, 0, TEAL_OVERFLOW);
    compare(c, "SELECT SUM(k::INTEGER) FROM bounds", NULL, 0, 0, TEAL_CONVERSION);
    compare(c, "SELECT SUM(k+1) FROM bounds WHERE i=0", NULL, 0, 0, TEAL_OK);
    compare(c, "SELECT SUM(k%-1) FROM bounds", NULL, 0, 0, TEAL_OK);
    compare(c, "SELECT SUM(k+(1::BIGINT)) FROM bounds WHERE i!=1", NULL, 0, 512, TEAL_OK);
    compare(c, "SELECT SUM(k*2) FROM bounds WHERE i=1", NULL, 0, 0, TEAL_OVERFLOW);
    compare(c, "SELECT SUM(k+0)::BIGINT FROM bounds WHERE i<2", NULL, 0, 0, TEAL_CONVERSION);
    compare(c, "SELECT SUM(k+0)::BIGINT FROM bounds", NULL, 0, 0, TEAL_OK);
    compare(c, "SELECT i, SUM(k+0) FROM bounds GROUP BY i", NULL, 0, 2048, TEAL_OK);
}

int main(void) {
    duckdb_database db;
    duckdb_connection c;
    current = "open";
    CHECK(!duckdb_open(NULL, &db));
    CHECK(!duckdb_connect(db, &c));
    grouped(c);
    joins(c);
    errors(c);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    printf("Teal batch execution passed (%u assertions)\n", checks);
    return 0;
}
