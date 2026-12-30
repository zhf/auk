/* Identical bound SQL, ordinary row execution versus the resident batch
 * path. The public client benchmark separately checks independent answers. */
#include "oracle.h"

static void populate(duckdb_connection c) {
    setup(c, "CREATE TABLE ids(i BIGINT)");
    setup(c, "INSERT INTO ids VALUES (0)");
    for (int n = 1; n < 4096; n *= 2) {
        char text[128];
        snprintf(text, sizeof(text), "INSERT INTO ids SELECT i+%d FROM ids ORDER BY i", n);
        setup(c, text);
    }
    setup(c, "CREATE TABLE t AS SELECT i, CASE WHEN i%17=0 THEN NULL ELSE i%11 END AS g,"
             "CASE WHEN i%7=0 THEN NULL ELSE i%47-23 END AS v,"
             "(i%101-50)::DOUBLE/8 AS x, ((i%113-60)*0.01)::DECIMAL(8,2) AS price,"
             "CASE WHEN i%9=0 THEN NULL ELSE (i%79)::VARCHAR END AS label FROM ids ORDER BY i");
}

static void distinct(duckdb_connection c) {
    compare(c,
            "SELECT COUNT(DISTINCT v),SUM(DISTINCT v),AVG(DISTINCT v),SUM(v),COUNT(DISTINCT label),"
            "MIN(DISTINCT label),MAX(DISTINCT label) FROM t",
            false, 65536);
    compare(c,
            "SELECT g,COUNT(DISTINCT v),SUM(DISTINCT price),AVG(DISTINCT price),"
            "COUNT(DISTINCT label), COUNT(*) FROM t GROUP BY g ORDER BY g",
            false, 131072);
    compare(c,
            "SELECT g, SUM(DISTINCT v*3-2), AVG(DISTINCT v*3-2) FROM t GROUP BY g "
            "HAVING COUNT(DISTINCT label)>2 ORDER BY g DESC NULLS FIRST LIMIT 8",
            false, 131072);
    compare(c, "SELECT g,COUNT(DISTINCT x),COUNT(DISTINCT i*1000003) FROM t GROUP BY g", false, 0);
    compare(c, "SELECT COUNT(DISTINCT label),SUM(DISTINCT v) FROM t WHERE i<0", false, 0);
    compare(c, "SELECT COUNT(DISTINCT label),SUM(DISTINCT v) FROM t WHERE i=0", false, 0);
    compare(c, "SELECT COUNT(DISTINCT i),SUM(DISTINCT i) FROM ids WHERE i<4", false, 2048);
    compare(c, "SELECT SUM(DISTINCT x),AVG(DISTINCT x) FROM t", false, 0);
    setup(c, "CREATE TABLE dim(k BIGINT,j INTEGER)");
    setup(c, "INSERT INTO dim VALUES (0,1),(1,2),(1,2),(NULL,3),(8,3)");
    compare(c,
            "SELECT dim.j, COUNT(DISTINCT t.label), SUM(DISTINCT t.v),COUNT(*) FROM t "
            "LEFT JOIN dim ON t.g=dim.k GROUP BY dim.j",
            false, 131072);
    setup(c, "CREATE TABLE edges(v BIGINT)");
    setup(c, "INSERT INTO edges VALUES(-9223372036854775808),(9223372036854775807),"
             "(9223372036854775807),(0),(NULL),(-1),(-64),(-65),(64),(63)");
    duckdb_result r = query(c, "SELECT COUNT(DISTINCT v), SUM(DISTINCT v)::BIGINT FROM edges");
    CHECK(duckdb_value_int64(&r, 0, 0) == 8);
    CHECK(duckdb_value_int64(&r, 1, 0) == -4);
    duckdb_destroy_result(&r);
}

#define PART "PARTITION BY g ORDER BY i"
static void windows(duckdb_connection c) {
    compare(c,
            "SELECT i,ROW_NUMBER() OVER (PARTITION BY g ORDER BY v DESC NULLS FIRST),"
            "RANK() OVER (PARTITION BY g ORDER BY v DESC NULLS FIRST),"
            "DENSE_RANK() OVER (PARTITION BY g ORDER BY v DESC NULLS FIRST) FROM t",
            true, 0);
    compare(c,
            "SELECT i,LAG(label,2) OVER (" PART "),LEAD(label) OVER (" PART "),"
            "LAG(v,0) OVER (" PART "), LEAD(price,999999) OVER (" PART ") FROM t "
            "ORDER BY i DESC LIMIT 700 OFFSET 13",
            true, 0);
    compare(c,
            "SELECT i,SUM(v) OVER (" PART " ROWS UNBOUNDED PRECEDING),"
            "SUM(v) OVER (PARTITION BY g ORDER BY v),COUNT(*) OVER (PARTITION BY g),"
            "AVG(price) OVER (" PART " ROWS BETWEEN 6 PRECEDING AND 2 FOLLOWING) FROM t "
            "ORDER BY i",
            true, 0);
    compare(c,
            "SELECT i,MIN(label) OVER (" PART " ROWS BETWEEN 3 PRECEDING AND 4 FOLLOWING),"
            "MAX(x) OVER (" PART " ROWS BETWEEN CURRENT ROW AND 2 FOLLOWING),"
            "COUNT(v) OVER (" PART " ROWS BETWEEN 0 PRECEDING AND 0 FOLLOWING) FROM t",
            true, 0);
    compare(c,
            "SELECT i, SUM(v) OVER (ORDER BY i ROWS BETWEEN 999999 PRECEDING AND 300 FOLLOWING),"
            "COUNT(label) OVER (PARTITION BY v),MIN(price) OVER () FROM t WHERE i<503",
            true, 0);
    compare(c,
            "SELECT i, SUM(price) OVER (PARTITION BY label ORDER BY i ROWS BETWEEN 5 PRECEDING "
            "AND CURRENT ROW),AVG(x) OVER (ORDER BY i ROWS UNBOUNDED PRECEDING) FROM t",
            true, 0);
    compare(c, "SELECT i,ROW_NUMBER() OVER (ORDER BY i DESC) AS rn FROM t ORDER BY rn LIMIT 11", true,
            0);
    compare(c, "SELECT i,RANK() OVER (ORDER BY g) FROM t ORDER BY g", true, 0);
    compare(c, "SELECT i,ROW_NUMBER() OVER (ORDER BY i),COUNT(*) OVER () FROM t WHERE i<0", true, 0);
    compare(c, "SELECT i,LEAD(label,0) OVER (), LAG(i) OVER () FROM t LIMIT 3 OFFSET 257", true, 0);
    compare(c, "SELECT i,ROW_NUMBER() OVER (ORDER BY i) FROM t WHERE i<3", false, 1024);
    compare(c, "SELECT i, SUM(x) OVER (ORDER BY i ROWS 5 PRECEDING) FROM t WHERE i<35", false, 0);
    compare(c, "SELECT i, SUM(v) OVER (ORDER BY i) AS total FROM t WHERE i<23 ORDER BY total", false, 0);
    compare(c,
            "SELECT t.i,dim.j,ROW_NUMBER() OVER(PARTITION BY dim.j ORDER BY t.i) "
            "FROM t LEFT JOIN dim ON t.g=dim.k WHERE t.i<1010 ORDER BY t.i",
            true, 0);
    setup(c, "CREATE TABLE wide(k BIGINT,v BIGINT)");
    setup(c, "INSERT INTO wide VALUES (1,9223372036854775807),(2,1),(3,-1),"
             "(4,-9223372036854775808),(5,-9223372036854775808),(6,NULL)");
    compare(c,
            "SELECT k,SUM(v) OVER(ORDER BY k ROWS UNBOUNDED PRECEDING),"
            "SUM(v) OVER(ORDER BY k ROWS 1 PRECEDING) FROM wide ORDER BY k",
            true, 0);
    duckdb_result r =
        query(c, "SELECT SUM(v) OVER(ORDER BY k ROWS UNBOUNDED PRECEDING) FROM wide ORDER BY k");
    duckdb_hugeint x = duckdb_value_hugeint(&r, 0, 1);
    CHECK(x.upper == 0 && x.lower == (UINT64_C(1) << 63));
    x = duckdb_value_hugeint(&r, 0, 4);
    CHECK(x.upper == -1 && x.lower == INT64_MAX);
    duckdb_destroy_result(&r);
}
int main(void) {
    duckdb_database db;
    duckdb_connection c;
    CHECK(!duckdb_open(NULL, &db));
    CHECK(!duckdb_connect(db, &c));
    populate(c);
    distinct(c);
    windows(c);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    printf("Teal DISTINCT and window tests passed (%u assertions)\n", checks);
    return 0;
}
