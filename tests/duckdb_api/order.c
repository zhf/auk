/* Exercise direct ordered results against the same bound programs
 * executed by the original row sorter. */
#include "oracle.h"

static void populate(duckdb_connection c) {
    setup(c, "CREATE TABLE ids(i BIGINT)");
    setup(c, "INSERT INTO ids VALUES (0)");
    for (int n = 1; n < 8192; n *= 2) {
        char sql[100];
        snprintf(sql, sizeof(sql), "INSERT INTO ids SELECT i+%d FROM ids", n);
        setup(c, sql);
    }
    setup(
        c,
        "CREATE TABLE f AS SELECT i, CASE WHEN i%13=0 THEN NULL ELSE ((i*137)%83-41)::INTEGER END AS k,"
        "CASE WHEN i%7=0 THEN NULL ELSE ((i*23)%97)::VARCHAR END AS label,"
        " (i%17-8)::DOUBLE/4 AS x, ((i%251-125)*0.01)::DECIMAL(8,2) AS price FROM ids");
}

static void sorted(duckdb_connection c) {
    compare(c, "SELECT i,k FROM f ORDER BY k DESC NULLS FIRST", true, 0);
    compare(c, "SELECT i FROM f ORDER BY k ASC NULLS LAST,i DESC", true, 0);
    compare(c, "SELECT label,k,i FROM f ORDER BY label DESC NULLS LAST,k NULLS FIRST,i", true, 0);
    compare(c, "SELECT i,k,x,price FROM f WHERE i>=4 AND i<7603 ORDER BY price,x DESC,2 NULLS FIRST",
            true, 0);
    compare(c, "SELECT i FROM f ORDER BY (i%47)*k DESC NULLS LAST,x,price DESC OFFSET 29", true, 0);
    compare(c, "SELECT i,k FROM f WHERE k IS NULL ORDER BY k, i DESC", true, 0);
    compare(c, "SELECT i FROM f WHERE k=9999 ORDER BY label", true, 0);
    compare(c, "SELECT i,k FROM f ORDER BY k DESC, i LIMIT 10 OFFSET 11", true, 32768);
    compare(c, "SELECT i FROM f ORDER BY label NULLS FIRST,x DESC LIMIT 17", true, 32768);
    compare(c, "SELECT i FROM f ORDER BY k LIMIT 0", true, 0);
    compare(c, "SELECT i FROM f ORDER BY k LIMIT 1 OFFSET 10000", true, 0);
    compare(c, "SELECT i FROM f ORDER BY k LIMIT 9223372036854775807 OFFSET 9223372036854775807", true,
            0);
    compare(c, "SELECT i,k FROM f ORDER BY k DESC NULLS FIRST LIMIT 8192", true, 0);
    compare(c, "SELECT i,k FROM f ORDER BY k DESC NULLS FIRST LIMIT 8193", true, 0);
    compare(c, "SELECT i,k FROM f WHERE i<5 ORDER BY k", false, 1024);
    compare(c, "SELECT DISTINCT k FROM f ORDER BY k", false, 0);
    compare(c, "SELECT i,(i+1)::HUGEINT AS h FROM ids ORDER BY h LIMIT 3", false, 0);
    /* Multiple batches, hidden keys, exact ties, heap replacement and partial tails. */
    const int limits[] = {1, 7, 63, 255, 256, 257, 513, 1025};
    for (int i = 0; i < 8; i++) {
        char text[240];
        snprintf(text, sizeof(text),
                 "SELECT i,label FROM f WHERE i>=1 AND i<6601 "
                 "ORDER BY k%%9 %s NULLS %s, label %s NULLS %s LIMIT %d OFFSET %d",
                 i & 1 ? "ASC" : "DESC", i & 2 ? "FIRST" : "LAST", i & 4 ? "DESC" : "ASC",
                 i & 1 ? "FIRST" : "LAST", limits[i], i * 11);
        compare(c, text, true, 0);
    }
    setup(c, "CREATE TABLE bounds(i BIGINT, x DOUBLE, n INTEGER)");
    setup(c, "INSERT INTO bounds VALUES(-9223372036854775808,0,0),(9223372036854775807,0,1),"
             "(0,-0.25,2),(0,0.25,3),(1,NULL,4),(NULL,1,5),(-1,-1,6),(0,-0.25,7)");
    compare(c, "SELECT i,x,n FROM bounds ORDER BY i DESC NULLS FIRST,x ASC NULLS LAST", true, 0);
    compare(c, "SELECT i,x,n FROM bounds ORDER BY x DESC NULLS LAST LIMIT 5 OFFSET 1", true, 0);
    duckdb_result r;
    CHECK(duckdb_query(c, "SELECT i FROM ids ORDER BY 1::DOUBLE/(i-701) DESC LIMIT 1", &r));
    CHECK(duckdb_row_count(&r) == 0);
    duckdb_destroy_result(&r);
    CHECK(duckdb_query(c, "SELECT 1::DOUBLE/(i-701) FROM ids ORDER BY i LIMIT 0", &r));
    duckdb_destroy_result(&r);
}

static void joins(duckdb_connection c) {
    setup(c, "CREATE TABLE d(k BIGINT,v BIGINT)");
    setup(c, "INSERT INTO d VALUES(-1,17),(1,19),(0,11),(NULL,9),(4,NULL)");
    const char *sql =
        "SELECT f.i,d.v FROM f LEFT JOIN d ON f.k=d.k ORDER BY d.v DESC NULLS LAST,f.i LIMIT 21";
    compare(c, sql, true, 0);
    compare(c, "SELECT f.i,d.v FROM f JOIN d ON f.k=d.k ORDER BY f.k DESC,d.v", true, 0);
    compare(c, "SELECT COUNT(*),COUNT(d.k),SUM(f.i*d.v) FROM f LEFT JOIN d ON f.k=d.k", false, 65536);
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, sql, &p));
    duckdb_result r;
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(duckdb_value_int64(&r, 1, 0) == 19);
    duckdb_destroy_result(&r);
    setup(c, "INSERT INTO d VALUES (1,300),(1,300)");
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(duckdb_value_int64(&r, 1, 0) == 300 &&
          duckdb_value_int64(&r, 0, 0) == duckdb_value_int64(&r, 0, 1));
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
    compare(c, sql, true, 0);
    compare(c, "SELECT f.i,d.v FROM f LEFT JOIN d ON f.k=d.k ORDER BY f.i", true, 0);
    setup(c, "INSERT INTO d VALUES (-9223372036854775808,13),(9223372036854775807,10)");
    compare(c, sql, true, 0);
}

static void dictionary(duckdb_connection c) {
    setup(c, "CREATE TABLE words(s VARCHAR,n INTEGER)");
    setup(c, "INSERT INTO words SELECT i::VARCHAR,i FROM ids WHERE i<300 ORDER BY i");
    dc_database *db = dc_conn(c)->db;
    column_store *t = r_find(db->catalog, "words")->store;
    CHECK(t->dict.count == 300 && !t->dict.pages[0].packed_bytes);
    size_t before = db->memory.used;
    /* Fail after completing an old partial page and several new pages. */
    duckdb_result r;
    CHECK(duckdb_query(c,
                       "INSERT INTO words SELECT i::VARCHAR,CASE WHEN i=2000 THEN 2147483648 ELSE i END "
                       "FROM ids WHERE i>=300 AND i<2100 ORDER BY i",
                       &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_CONVERSION);
    duckdb_destroy_result(&r);
    CHECK(db->memory.used == before && t->dict.count == 300 && !t->dict.pages[0].packed_bytes);
    setup(c, "INSERT INTO words SELECT i::VARCHAR,i FROM ids WHERE i>=300 AND i<2048 ORDER BY i");
    CHECK(t->dict.count == 2048 && t->dict.pages[0].packed_bytes && t->dict.pages[0].stride == 3);
    CHECK(t->dict.pages[2].packed_bytes && !t->dict.pages[2].stride);
    for (int i = 0; i < 2048; i++) {
        char text[32];
        int len = snprintf(text, sizeof(text), "%d", i);
        cell v = dc_text(&t->dict, (uint32_t)i + 1);
        CHECK(v.length == (unsigned)len && !memcmp(text, v.as.text, v.length));
        CHECK(dc_find_word(&t->dict, v) == (uint32_t)i + 1);
    }
    compare(c, "SELECT n,s FROM words ORDER BY s", true, 0);
    compare(c, "SELECT n,s FROM words ORDER BY s DESC LIMIT 19 OFFSET 10", true, 0);
    setup(c, "CREATE TABLE reverse_words AS SELECT s,n FROM words ORDER BY n DESC");
    compare(c, "SELECT w.s,r.n FROM words w JOIN reverse_words r ON w.s=r.s ORDER BY r.n", true, 0);
    compare(c, "SELECT s,COUNT(*) FROM words GROUP BY s", false, 0);
    setup(c, "INSERT INTO words SELECT s,n FROM reverse_words");
    CHECK(t->dict.count == 2048);
    r = query(c, "SELECT s FROM words ORDER BY n DESC LIMIT 4");
    setup(c, "DROP TABLE words");
    CHECK(!strcmp(duckdb_value_varchar_internal(&r, 0, 0), "2047"));
    duckdb_destroy_result(&r);
    setup(c, "DROP TABLE reverse_words");
    /* Variable-length payload with a zero-length final word. */
    setup(c, "CREATE TABLE mix AS SELECT i::VARCHAR AS s FROM ids WHERE i<510 ORDER BY i");
    setup(c, "INSERT INTO mix VALUES ('東京'),('')");
    t = r_find(db->catalog, "mix")->store;
    CHECK(t->dict.count == 512 && t->dict.pages[0].packed_bytes && !t->dict.pages[0].stride);
    compare(c, "SELECT s FROM mix ORDER BY s", true, 0);
    r = query(c, "SELECT s FROM mix WHERE s=''");
    CHECK(duckdb_row_count(&r) == 1 && !strcmp(duckdb_value_varchar_internal(&r, 0, 0), ""));
    duckdb_destroy_result(&r);
    setup(c, "DROP TABLE mix");
}
int main(void) {
    duckdb_database db;
    duckdb_connection c;
    CHECK(!duckdb_open(NULL, &db));
    CHECK(!duckdb_connect(db, &c));
    populate(c);
    sorted(c);
    joins(c);
    dictionary(c);
    const char *tables[] = {"ids", "f", "d", "bounds"};
    for (size_t i = 0; i < 4; i++) {
        char sql[80];
        snprintf(sql, sizeof(sql), "DROP TABLE %s", tables[i]);
        setup(c, sql);
    }
    current = "release";
    CHECK(dc_conn(c)->db->memory.used == 0);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    printf("Teal adaptive text and order tests passed (%u assertions)\n", checks);
    return 0;
}
