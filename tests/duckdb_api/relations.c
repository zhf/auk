/* Correlated scans, temporal filters and residual join predicates on
 * resident tables. Compare the bound program with ordinary evaluation. */
#include "oracle.h"

static void seek(duckdb_connection c) {
    setup(c, "CREATE TABLE ids(i BIGINT)");
    setup(c, "INSERT INTO ids VALUES (0)");
    for (int n = 1; n < 1024; n *= 2) {
        char sql[128];
        snprintf(sql, sizeof(sql), "INSERT INTO ids SELECT i+%d FROM ids", n);
        setup(c, sql);
    }
    setup(c, "CREATE TABLE parents AS SELECT i AS id FROM ids WHERE i<32");
    setup(c, "CREATE TABLE child AS SELECT i%32 AS k,i AS v FROM ids");
    const char *sql = "SELECT id,(SELECT COUNT(*) FROM child WHERE k=id AND v>=0) AS n "
                      "FROM parents ORDER BY id";
    compare(c, sql, false, 0);
    compare(c, sql, false, 4096);
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, sql, &p));
    dc_statement *s = dc_stmt(p);
    for (int i = 0; i < 2; i++) {
        auk_output *out = NULL;
        auk_run_options opt = {.no_prune = i != 0};
        CHECK(!auk_run(s->db->catalog, s->program, NULL, 0, &opt, &out, NULL));
        auk_run_stats stats = auk_output_stats(out);
        CHECK(stats.scanned == (i ? 32 + 32 * 1024 : 32 + 1024 + 1024));
        auk_output_destroy(out);
    }
    duckdb_result r;
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(duckdb_value_int64(&r, 1, 7) == 32);
    duckdb_destroy_result(&r);
    setup(c, "INSERT INTO child VALUES(7,32768)");
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(duckdb_value_int64(&r, 1, 7) == 33);
    duckdb_destroy_result(&r);
    setup(c, "INSERT INTO child VALUES(NULL,1)");
    compare(c, sql, false, 0);
    duckdb_destroy_prepare(&p);
    compare(c,
            "SELECT id FROM parents WHERE EXISTS (SELECT * FROM child WHERE id=k AND v>1000) "
            "ORDER BY id",
            false, 0);
    setup(c, "CREATE TABLE codes AS SELECT i AS code,i%3 AS n FROM ids WHERE i<32");
    compare(c,
            "SELECT p.id,SUM(c.v) FROM parents p,child c,codes x "
            "WHERE p.id=c.k AND x.code=p.id AND x.n=1 GROUP BY p.id ORDER BY p.id",
            false, 0);
    compare(c,
            "SELECT p.id,COUNT(c.v) FROM parents p LEFT JOIN child c ON p.id=c.k "
            "AND c.v>900 GROUP BY p.id ORDER BY p.id",
            false, 0);
}

static void count_distributions(duckdb_connection c) {
    /* 0, 255 and two groups of 256 non-NULL values exercise both sides
     * of the frequency buffer boundary. The SQL result keeps both 256s. */
    setup(c, "CREATE TABLE freq AS SELECT i%4 AS k,"
             "CASE WHEN i%4=0 OR i=1 THEN NULL ELSE i END AS v FROM ids");
    const char *sql = "SELECT n,COUNT(*) FROM (SELECT k,COUNT(v) AS n FROM freq GROUP BY k) d "
                      "GROUP BY n ORDER BY n";
    compare(c, sql, false, 0);
    compare(c, sql, false, 16384);
    /* The outer result fits in 8 KiB. Materializing all 1,024 inner
     * groups as individual rows would exhaust the budget. */
    compare(c, "SELECT n,COUNT(*) FROM (SELECT i,COUNT(*) AS n FROM ids GROUP BY i) d "
               "GROUP BY n", false, 8192);
    duckdb_result r = query(c, sql);
    CHECK(duckdb_row_count(&r) == 3);
    const int keys[] = {0, 255, 256};
    for (int i = 0; i < 3; i++) {
        CHECK(duckdb_value_int64(&r, 0, i) == keys[i]);
        CHECK(duckdb_value_int64(&r, 1, i) == (i == 2 ? 2 : 1));
    }
    duckdb_destroy_result(&r);
    compare(c, "SELECT n,COUNT(*) FROM (SELECT COUNT(*) AS n FROM freq GROUP BY k) d "
               "GROUP BY n ORDER BY COUNT(*) DESC LIMIT 1", false, 0);
    compare(c, "SELECT n,COUNT(*) FROM (SELECT k,COUNT(v) AS n FROM freq GROUP BY k "
               "ORDER BY k LIMIT 3) d WHERE n>0 GROUP BY n ORDER BY n", false, 0);
    compare(c, "WITH d AS (SELECT k,COUNT(v) AS n FROM freq GROUP BY k) "
               "SELECT n,COUNT(*),(SELECT MAX(n) FROM d) FROM d GROUP BY n ORDER BY n", false, 0);
    compare(c, "SELECT n,COUNT(*) FROM (SELECT k,COUNT(DISTINCT v) AS n FROM freq GROUP BY k) d "
               "GROUP BY n ORDER BY n", false, 0);
    compare(c, "SELECT n,COUNT(*) FROM (SELECT p.id,COUNT(x.v) AS n FROM parents p LEFT JOIN "
               "freq x ON p.id=x.k AND x.v>=5 GROUP BY p.id) d GROUP BY n ORDER BY n", false, 0);
    setup(c, "DROP TABLE freq");
}

static void filters(duckdb_connection c) {
    compare(c,
            "SELECT i%4,SUM(i*3),AVG(i*3),AVG(i+3),SUM(i+3),SUM(i+3) FROM ids "
            "WHERE i>=9 AND i<999 AND i<>13 AND i<=660 AND i>17 GROUP BY i%4 ORDER BY 1",
            false, 0);
    compare(c, "SELECT AVG(v),SUM(v),SUM(DISTINCT v) FROM child WHERE v=7", false, 0);
    compare(c, "SELECT AVG(v),SUM(v),COUNT(v) FROM child WHERE v<0", false, 0);
    compare(c,
            "SELECT COUNT(*) FILTER(WHERE i%2=1),SUM(i) FILTER(i>900),FIRST(i),LAST(i),"
            "STDDEV_POP(i),STDDEV_SAMP(i) FROM ids",
            false, 0);
    compare(c,
            "SELECT p.id,x.k FROM parents p INNER JOIN child x ON p.id=x.k AND p.id+x.v<21 "
            "ORDER BY ALL",
            false, 0);
    compare(c, "SELECT id,k FROM parents LEFT JOIN child ON id+v<4 WHERE k IS NULL ORDER BY ALL", false,
            0);
    compare(c, "SELECT id,k FROM parents RIGHT JOIN child ON id=k WHERE v<10 ORDER BY ALL", true, 0);
    compare(c, "SELECT id,COUNT(*) FROM parents CROSS JOIN codes WHERE id=code GROUP BY id ORDER BY ALL",
            false, 0);
    setup(c, "CREATE TABLE events(d DATE,amount DECIMAL(12,2),name VARCHAR)");
    setup(c, "INSERT INTO events VALUES(DATE '2024-02-29',1.05,'東京'),"
             "(DATE '2024-03-01',1.10,'猫'),(NULL,1.02,'ab'),(DATE '2024-02-28',NULL,'x')");
    compare(c,
            "SELECT amount FROM events WHERE d>=CAST('2024-02-01' AS DATE) AND d<DATE '2024-03-01' "
            "AND amount BETWEEN 1.05 AND 1.07",
            true, 0);
    compare(c, "SELECT SUM(amount) FROM events WHERE d IS NOT NULL AND amount<2", false, 0);
    compare(c, "SELECT amount FROM events WHERE amount<1.055", false, 0);
    compare(c, "SELECT name FROM events WHERE name LIKE '東_'", false, 0);
    compare(c, "SELECT substring(name FROM 1 FOR 1) FROM events ORDER BY name", false, 0);
    duckdb_prepared_statement p;
    CHECK(
        !duckdb_prepare(c, "SELECT SUM(amount) FROM events WHERE d>=? AND amount BETWEEN ? AND ?", &p));
    CHECK(!duckdb_bind_date(p, 1, (duckdb_date){0}));
    CHECK(!duckdb_bind_decimal(p, 2, (duckdb_decimal){8, 2, {105, 0}}));
    CHECK(!duckdb_bind_decimal(p, 3, (duckdb_decimal){8, 2, {110, 0}}));
    duckdb_result r;
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(duckdb_value_decimal(&r, 0, 0).value.lower == 215);
    duckdb_destroy_result(&r);
    CHECK(!duckdb_bind_null(p, 1));
    CHECK(!duckdb_execute_prepared(p, &r));
    CHECK(duckdb_value_is_null(&r, 0, 0));
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
}

/* Check literals independently of the row evaluator, which is also used
 * by the unpruned reference. Include a short value and a multibyte prefix. */
static void prefix_membership(duckdb_connection c) {
    setup(c, "CREATE TABLE prefixes(i INTEGER,s VARCHAR)");
    setup(c, "INSERT INTO prefixes VALUES (1,'ab猫'),(2,'cd'),(3,'a'),(4,'éx'),"
             "(5,'12345678x'),(6,''),(7,NULL)");
    duckdb_result r = query(c,
        "SELECT substring(s FROM 1 FOR 2) IN ('ab','cd','xy','ab'),"
        "substring(s FROM 1 FOR 2) IN ('éx','a','cd'),"
        "substring(s FROM 1 FOR 8) IN ('12345678','abcdefgh'),"
        "substring(s FROM 2 FOR 1) IN ('b','x'),"
        "substring(s FROM 1 FOR 1) IN ('0','1','2','3','4','5','6','7','8','9','c','a') "
        "FROM prefixes ORDER BY i");
    CHECK(duckdb_row_count(&r) == 7);
    const unsigned masks[] = {3, 14, 16, 9, 23};
    for (unsigned j = 0; j < sizeof(masks) / sizeof(*masks); j++) {
        for (unsigned i = 0; i < 6; i++) {
            CHECK(!duckdb_value_is_null(&r, j, i));
            CHECK(duckdb_value_boolean(&r, j, i) == ((masks[j] >> i) & 1));
        }
        CHECK(duckdb_value_is_null(&r, j, 6));
    }
    duckdb_destroy_result(&r);
    setup(c, "DROP TABLE prefixes");
}

static void expect_error(duckdb_connection c, const char *sql, auk_status expected) {
    current = sql;
    duckdb_prepared_statement p = NULL;
    CHECK(!duckdb_prepare(c, sql, &p));
    dc_statement *s = dc_stmt(p);
    for (int i = 0; i < 2; i++) {
        auk_output *out = NULL;
        auk_run_options options = {.no_prune = i != 0};
        CHECK(auk_run(s->db->catalog, s->program, NULL, 0, &options, &out, NULL) == expected);
        CHECK(out == NULL);
    }
    duckdb_destroy_prepare(&p);
}

/* The first group spans multiple column blocks. Reuse the prepared
 * query after insertion breaks the cross-block ordering proof. */
static void ordered(duckdb_connection c) {
    setup(c, "CREATE TABLE runs AS SELECT CASE WHEN i<83 THEN -1 WHEN i<200 THEN 4 ELSE 9 END AS k,"
             "CASE WHEN i%7=0 THEN NULL ELSE i END AS v FROM ids ORDER BY i");
    const char *sql = "SELECT k,COUNT(*),COUNT(v),SUM(v),MIN(v),MAX(v),AVG(v) FROM runs "
                      "GROUP BY k HAVING COUNT(*)>1 ORDER BY k";
    compare(c, sql, false, 0);
    compare(c, "SELECT id,(SELECT SUM(v) FROM runs WHERE k=id) FROM parents ORDER BY id", false, 0);
    compare(c,
            "SELECT id FROM parents WHERE EXISTS (SELECT * FROM runs WHERE k=id AND v=199) "
            "AND NOT EXISTS (SELECT * FROM runs WHERE k=id AND v=200) ORDER BY id",
            false, 0);
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, sql, &p));
    for (int j = 0; j < 2; j++) {
        duckdb_result r;
        CHECK(!duckdb_execute_prepared(p, &r));
        CHECK(duckdb_row_count(&r) == 3);
        CHECK(duckdb_value_int64(&r, 1, 0) == 83 + j);
        duckdb_destroy_result(&r);
        if (!j)
            setup(c, "INSERT INTO runs VALUES (-1,28)");
    }
    duckdb_destroy_prepare(&p);
    setup(c, "INSERT INTO runs VALUES (NULL,19),(NULL,NULL)");
    compare(c, sql, false, 0);
    compare(c, "SELECT k,COUNT(DISTINCT v) FROM runs GROUP BY k ORDER BY k", false, 0);
}

static void intermediate(duckdb_connection c) {
    const char *sql = "SELECT p.id,(SELECT MIN(x.v) FROM child x,codes y,parents a WHERE x.k=p.id "
                      "AND y.code=x.k AND y.code=a.id AND y.n=1) FROM parents p ORDER BY id";
    compare(c, sql, false, 0);
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, sql, &p));
    dc_statement *s = dc_stmt(p);
    uint64_t scanned[2];
    for (int i = 0; i < 2; i++) {
        auk_output *out = NULL;
        auk_run_options opt = {.no_prune = i != 0};
        CHECK(!auk_run(s->db->catalog, s->program, NULL, 0, &opt, &out, NULL));
        scanned[i] = auk_output_stats(out).scanned;
        auk_output_destroy(out);
    }
    CHECK(scanned[0] < scanned[1] / 2);
    duckdb_destroy_prepare(&p);
    /* A binding on the build side must be re-evaluated on every call. */
    sql = "SELECT COUNT(*) FROM child x,codes y,parents a WHERE y.code=x.k AND y.code=a.id AND y.n=?";
    CHECK(!duckdb_prepare(c, sql, &p));
    for (int j = 0; j < 3; j++) {
        duckdb_result r;
        CHECK(!duckdb_bind_int64(p, 1, j));
        CHECK(!duckdb_execute_prepared(p, &r));
        CHECK(duckdb_value_int64(&r, 0, 0) == (j == 0 ? 352 : j == 1 ? 353 : 320));
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&p);
}

static void pipelines(duckdb_connection c) {
    setup(c, "CREATE TABLE facts(k BIGINT,d INTEGER,tag VARCHAR)");
    setup(c, "INSERT INTO facts VALUES (1,2,'猫'),(2,1,'A'),(3,3,'B'),(4,4,NULL),"
             "(NULL,1,'C'),(1,3,'A'),(-9223372036854775808,2,'Z'),(9223372036854775807,4,'E')");
    setup(c, "CREATE TABLE dim(k BIGINT,fk INTEGER,s VARCHAR)");
    setup(c, "INSERT INTO dim VALUES (1,7,'Y'),(1,8,'N'),(2,7,'Y'),(3,8,NULL),"
             "(NULL,7,'Y'),(-9223372036854775808,7,'Y'),(9223372036854775807,8,'N')");
    setup(c, "CREATE TABLE labels(fk BIGINT,label VARCHAR)");
    setup(c, "INSERT INTO labels VALUES (7,'a'),(7,'b'),(8,'c')");
    compare(c,
            "SELECT f.tag,d.s,l.label FROM facts f,dim d,labels l WHERE f.k=d.k AND d.fk=l.fk "
            "AND ((f.tag='A' AND l.label='c') OR (f.d=2 AND l.label='a')) ORDER BY 1,2,3",
            false, 0);
    compare(c,
            "SELECT f.tag,d.s,l.label FROM facts f,dim d,labels l WHERE f.k=d.k AND d.fk=l.fk "
            "AND (f.tag='A' OR l.label='b') ORDER BY 1,2,3",
            false, 0);
    compare(c,
            "SELECT f.k,COUNT(d.k) FROM facts f LEFT JOIN dim d ON f.k=d.k "
            "AND d.s NOT LIKE 'N%' GROUP BY f.k ORDER BY f.k",
            false, 0);
    compare(c,
            "SELECT f.k,COUNT(d.k) FROM facts f LEFT JOIN dim d ON f.k=d.k "
            "AND (d.fk=8 OR d.s='Y') GROUP BY f.k ORDER BY f.k",
            false, 0);
    compare(c,
            "SELECT f.k,d.fk FROM facts f LEFT JOIN dim d ON f.k=d.k WHERE d.s IS NULL OR d.fk=0 "
            "ORDER BY f.k,d.fk",
            false, 0);
    compare(c,
            "SELECT f.tag FROM facts f,dim d,labels l WHERE f.k IN (SELECT k FROM dim) "
            "AND f.k=d.k AND d.fk=l.fk ORDER BY 1",
            false, 0);
    compare(c,
            "WITH f AS (SELECT k,d FROM facts WHERE d<=3) SELECT a.d,b.d FROM f a,f b "
            "WHERE a.k=b.k ORDER BY 1,2",
            false, 0);
    compare(c,
            "SELECT f.tag FROM facts f WHERE EXISTS (SELECT 1 FROM dim d WHERE d.k=f.k "
            "AND d.fk<>f.d AND d.s<>f.tag) ORDER BY 1",
            false, 0);
    compare(c,
            "SELECT f.tag FROM facts f,dim d WHERE f.k=d.k AND d.fk=999 "
            "AND CAST(f.tag AS INTEGER)=4",
            false, 0);
    expect_error(c,
                 "SELECT f.tag FROM facts f,dim d WHERE f.k=d.k AND CAST(f.tag AS INTEGER)=4 "
                 "AND d.s='absent'",
                 AUK_CONVERSION);
    expect_error(c,
                 "SELECT f.tag FROM facts f,dim d WHERE f.k=d.k AND d.s='absent' "
                 "AND CAST(f.tag AS INTEGER)=4 AND f.d=3",
                 AUK_CONVERSION);
    expect_error(c,
                 "SELECT id FROM parents WHERE EXISTS (SELECT CAST(s AS INTEGER) FROM dim "
                 "WHERE k=id) AND id=0",
                 AUK_CONVERSION);
}

static atomic_uint partitions;
static auk_status tracked_scan(const column_store *store, visitor emit, void *state,
                                const scan_filter *filter) {
    if (filter && filter->until_row)
        atomic_fetch_add(&partitions, 1);
    return dc_scan(store, emit, state, filter);
}

static void membership_and_groups(duckdb_connection c) {
    compare(c,
            "SELECT k,COUNT(DISTINCT amount%41) FROM readings WHERE i>=2 GROUP BY k "
            "ORDER BY k LIMIT (SELECT '5' FROM range(2) LIMIT 1 OFFSET 1)",
            false, 0);
    /* The same distinct values appear in all partitions. NULLs,
     * negative values and two distinct sets must stay independent. */
    compare(c,
            "SELECT k,COUNT(DISTINCT amount%113),COUNT(DISTINCT i%91),SUM(i) "
            "FROM readings WHERE k IN (SELECT id FROM labels WHERE id<>8) "
            "GROUP BY k ORDER BY 2,1",
            false, 0);
    compare(c,
            "SELECT label,COUNT(DISTINCT amount%109),COUNT(*) "
            "FROM readings,labels,keys WHERE id=k AND k=key_id "
            "AND i NOT IN (SELECT id FROM labels WHERE id<3) GROUP BY label ORDER BY 2 DESC,1",
            false, 0);
    compare(c,
            "SELECT label,COUNT(DISTINCT i%109) FILTER(i%3=2) "
            "FROM readings,labels,keys WHERE id=k AND k=key_id GROUP BY label ORDER BY 1",
            false, 65536);
    compare(c,
            "SELECT i FROM readings WHERE k NOT IN "
            "(SELECT CASE WHEN id=5 THEN NULL ELSE id END FROM labels) ORDER BY i LIMIT 11",
            false, 0);
    compare(c,
            "SELECT k,COUNT(*) FROM readings WHERE k IN (SELECT id FROM labels WHERE id<0) "
            "GROUP BY k",
            false, 0);
    compare(c,
            "SELECT label,COUNT(*) FROM readings,labels,keys WHERE k=id AND id=key_id "
            "GROUP BY label ORDER BY COUNT(*)%3 LIMIT 3 OFFSET 2",
            false, 0);
    compare(c,
            "SELECT k,i%67 AS g,COUNT(*) FROM readings,labels,keys WHERE k=id AND id=key_id "
            "GROUP BY k,g ORDER BY COUNT(*) DESC LIMIT 17 OFFSET 9",
            false, 0);
    compare(c,
            "SELECT i,amount FROM readings WHERE i%7=1 "
            "ORDER BY amount%17 DESC NULLS FIRST LIMIT 11 OFFSET 9",
            false, 0);
    compare(c,
            "SELECT k, SUM(amount) FROM readings WHERE i>=42 "
            "GROUP BY k ORDER BY SUM(amount)%7 LIMIT 5",
            false, 0);
    compare(c,
            "SELECT COUNT(*) FROM readings WHERE k IN "
            "(SELECT key_id FROM keys WHERE zone IN (2,3))",
            false, 0);
}

static void ordered_reductions(duckdb_connection c) {
    /* Each key spans multiple blocks, including worker boundaries. */
    setup(c, "CREATE TABLE spans AS SELECT i//40000 AS g,CASE WHEN i%7=0 THEN NULL ELSE 1 END AS v "
             "FROM range(131072) r(i)");
    compare(c, "SELECT g FROM spans GROUP BY g HAVING SUM(v)>33000", false, 0);
    compare(c, "SELECT g FROM spans GROUP BY g HAVING SUM(v)<=20000", false, 0);
    compare(c, "SELECT g FROM spans GROUP BY g HAVING SUM(v)<>1", false, 0);
    compare(c, "SELECT i FROM readings GROUP BY i HAVING SUM(amount)>0 LIMIT 5", false, 0);
    setup(c, "CREATE TABLE prices AS SELECT i//13 AS k,(i%7-3)::DECIMAL(8,2) AS v "
             "FROM range(98321) r(i)");
    compare(c, "SELECT k FROM prices GROUP BY k HAVING SUM(v)>=2.50 ORDER BY k DESC LIMIT 8", false, 0);
    setup(c, "CREATE TABLE large_values AS SELECT i//1000 AS k, "
             "999999999999999999::DECIMAL(18,0) AS v FROM range(65536) r(i)");
    expect_error(c, "SELECT k FROM large_values GROUP BY k HAVING SUM(v)<1", AUK_OVERFLOW);
}

static void indexes(duckdb_connection c) {
    setup(c, "CREATE TABLE indexed AS SELECT i AS id, i%100 AS key_id FROM range(10000) r(i)");
    source *src = r_find(dc_conn(c)->db->catalog, "indexed");
    CHECK(src->store->indexed && src->store->access[0] && src->store->access[1]);
    compare(c,
            "SELECT label,t.id FROM labels JOIN indexed t ON labels.id=t.key_id "
            "WHERE label LIKE '2%' ORDER BY t.id LIMIT 15",
            false, 0);
    compare(c,
            "SELECT r.id,(SELECT COUNT(*) FROM indexed z WHERE z.key_id=r.id) "
            "FROM labels r ORDER BY r.id",
            false, 0);
    compare(c,
            "SELECT a.id,(SELECT MIN(z.id) FROM indexed z, keys x, labels l "
            "WHERE a.id=z.key_id AND x.key_id=z.key_id AND x.key_id=l.id AND x.zone=2) "
            "FROM labels a ORDER BY a.id",
            false, 0);
    compare(c,
            "SELECT a.id,b.id FROM labels a JOIN indexed b ON a.id=b.key_id "
            "AND a.id+b.id>=7000 ORDER BY 1,2 LIMIT 15",
            false, 0);
    duckdb_prepared_statement p = NULL;
    CHECK(!duckdb_prepare(
        c, "SELECT COUNT(*) FROM labels l, indexed z WHERE z.key_id=l.id AND z.key_id=4", &p));
    for (int i = 0; i < 2; i++) {
        duckdb_result r;
        CHECK(!duckdb_execute_prepared(p, &r));
        CHECK(duckdb_value_int64(&r, 0, 0) == 100 + i);
        duckdb_destroy_result(&r);
        if (!i) {
            setup(c, "INSERT INTO indexed VALUES (10001,4),(10002,NULL)");
            CHECK(!src->store->indexed && !src->store->access[0] && !src->store->access[1]);
        }
    }
    duckdb_destroy_prepare(&p);
    compare(c,
            "SELECT id,(SELECT MIN(z.id) FROM indexed z, keys x, labels l "
            "WHERE a.id=z.key_id AND x.key_id=z.key_id AND x.key_id=l.id AND x.zone=2) "
            "FROM labels a ORDER BY id",
            false, 0);
    /* Hold the resident budget at today's usage to force a sibling
     * insertion to reclaim the optional index before adding a block. */
    setup(c, "CREATE TABLE dense AS SELECT i AS id FROM range(10000) r(i)");
    setup(c, "CREATE TABLE pressure(i BIGINT)");
    dc_database *internal = dc_conn(c)->db;
    source *dense = r_find(internal->catalog, "dense");
    CHECK(dense->store->indexed);
    size_t saved = internal->memory.max;
    internal->memory.max = internal->memory.used;
    setup(c, "INSERT INTO pressure VALUES (99)");
    CHECK(!dense->store->indexed && internal->memory.used <= internal->memory.max);
    internal->memory.max = saved;
    compare(c, "SELECT p.i,COUNT(d.id) FROM pressure p LEFT JOIN dense d ON p.i=d.id GROUP BY p.i",
            false, 0);
}

static void grouped_filters(duckdb_connection c) {
    /* A small signed domain with gaps, NULL dates, and groups having
     * no non-null terms. Include the ends of the half-open interval. */
    setup(c, "CREATE TABLE dated AS SELECT (i%17-8)*3 AS k, "
             "CASE WHEN i%11=0 THEN NULL WHEN i%3=0 THEN DATE '2024-01-01' "
             "WHEN i%3=1 THEN DATE '2024-01-31' ELSE DATE '2024-02-01' END AS d,"
             "CASE WHEN i%17=0 THEN NULL ELSE i%101 END AS v FROM range(80001) t(i)");
    compare(c,
            "SELECT k,COUNT(*),SUM(v),AVG(v) FROM dated "
            "WHERE d>=DATE '2024-01-01' AND d<DATE '2024-02-01' GROUP BY k",
            false, 0);
    compare(c,
            "SELECT k,COUNT(DISTINCT v),SUM(v) FROM dated WHERE d>=DATE '2024-01-01' "
            "AND d<DATE '2024-02-01' AND k<>0 GROUP BY k ORDER BY 2,k",
            false, 0);
    compare(c, "SELECT COUNT(*) FROM dated WHERE d>=DATE '2024-02-01' AND d<DATE '2024-01-31'", false,
            0);
    setup(c, "INSERT INTO dated VALUES(5,DATE '0001-01-01',3),(7, DATE '1969-12-31',7),"
             "(8,DATE '1970-01-01',9),(11,DATE '9999-12-31',13)");
    compare(c,
            "SELECT k, SUM(v),COUNT(*) FROM dated WHERE d>=DATE '1969-12-31' "
            "AND d<DATE '1970-01-02' GROUP BY k ORDER BY k",
            false, 0);
    compare(c,
            "SELECT d,EXTRACT(YEAR FROM d) AS yr FROM dated WHERE d < DATE '1970-01-02' "
            "ORDER BY d",
            true, 0);
    setup(c, "DROP TABLE dated");

    /* Consecutive worker partitions can share the last grouping key.
     * An unordered stream and DISTINCT require general merging. */
    setup(c, "CREATE TABLE runs AS SELECT i//37 AS g, i%31 AS k, i AS v FROM range(98321) t(i)");
    compare(c,
            "SELECT g,MIN(v),MAX(v),SUM(v),COUNT(*) FROM runs,keys WHERE k=key_id AND zone<>3 "
            "GROUP BY g HAVING SUM(v)>1 ORDER BY g DESC",
            false, 0);
    compare(c,
            "SELECT g,COUNT(DISTINCT k),COUNT(DISTINCT zone),SUM(v) FROM runs,keys "
            "WHERE k=key_id AND zone IN (1,3,4) AND v%5<>0 GROUP BY g ORDER BY 2,3,g",
            false, 0);
    compare(c,
            "SELECT g%501, SUM(v) FROM runs,keys WHERE k=key_id AND "
            "(zone=0 OR zone=63 OR zone=64) GROUP BY g%501 ORDER BY 1",
            false, 0);
    compare(c,
            "SELECT COUNT(*) FROM runs,labels WHERE k=id AND "
            "(label='3' OR label='1') AND v%2=0",
            false, 0);
    compare(c,
            "SELECT COUNT(*) FROM runs,keys WHERE k=key_id AND "
            "((zone=2 AND k=2) OR (zone=3 AND k=3)) AND v%3>0",
            false, 0);
    setup(c, "DROP TABLE runs");

    /* Check tie stability and null placement independently of Auk's
     * comparison sort. The final high-cardinality key forces fallback. */
    for (int high = 0; high < 2; high++) {
        duckdb_result r =
            query(c, high ? "SELECT i,CASE WHEN i%4=0 THEN NULL ELSE i%7 END AS v FROM readings WHERE "
                            "i<6000 ORDER BY i DESC,v"
                          : "SELECT i,CASE WHEN i%4=0 THEN NULL ELSE (i%4)::VARCHAR END AS v "
                            "FROM readings WHERE i<6000 ORDER BY v DESC NULLS FIRST");
        CHECK(duckdb_row_count(&r) == 6000);
        for (int i = 0; i < 6000; i++) {
            int bucket = i / 1500;
            int expected = high ? 5999 - i : 4 * (i % 1500) + (bucket ? 4 - bucket : 0);
            CHECK(duckdb_value_int64(&r, 0, i) == expected);
        }
        duckdb_destroy_result(&r);
    }
}

/* Track only successful vectorized join trees. The no-prune reference
 * retains the ordinary executor and independent scalar scans. */
static unsigned trees;
static auk_status track_batch(const batch_query *q, bool *handled) {
    auk_status rc = dc_batch(q, handled);
    if (q->path && !rc && *handled)
        trees++;
    return rc;
}
static uint64_t scan_count(duckdb_connection c, const char *sql) {
    current = sql;
    duckdb_prepared_statement p = NULL;
    CHECK(!duckdb_prepare(c, sql, &p));
    dc_statement *s = dc_stmt(p);
    auk_output *out = NULL;
    CHECK(!auk_run(s->db->catalog, s->program, NULL, 0, NULL, &out, NULL));
    uint64_t scanned = auk_output_stats(out).scanned;
    auk_output_destroy(out);
    duckdb_destroy_prepare(&p);
    return scanned;
}

/* Each successful scalar lookup depends only on its integer key.
 * Bindings and table contents must be observed again on each execute. */
static void repeated_lookup(duckdb_connection c) {
    setup(c, "CREATE TABLE probes AS SELECT i AS seq, i%4 AS fk FROM range(128) t(i)");
    setup(c, "CREATE TABLE targets AS SELECT i AS id,i%3 AS tag FROM range(8192) t(i)");
    setup(c, "CREATE TABLE flags AS SELECT i AS k FROM range(3) t(i)");
    setup(c, "CREATE TABLE links AS SELECT i%4096 AS ref,i AS dest FROM range(8192) t(i)");
    const char *simple = "SELECT seq,(SELECT AVG(dest) FROM links WHERE ref=fk) "
                         "FROM probes ORDER BY seq";
    compare(c, simple, false, 0);
    CHECK(scan_count(c, simple) == 128 + 4 * 2);
    /* Two outer references cannot be summarized by the join key. */
    compare(c,
            "SELECT seq,(SELECT COUNT(*) FROM links WHERE ref=fk AND dest<seq) "
            "FROM probes ORDER BY seq",
            false, 0);
    const char *multi = "SELECT seq,(SELECT MIN(dest) FROM links,targets,flags "
                        "WHERE ref=fk AND dest=id AND tag=k AND k<2) FROM probes ORDER BY seq";
    CHECK(scan_count(c, multi) < 4096);
    compare(c, multi, false, 0);
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c,
                          "SELECT (SELECT COUNT(*) FROM links WHERE ref=fk AND dest>=$1) "
                          "FROM probes WHERE fk=1",
                          &p));
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 2)
            setup(c, "INSERT INTO links VALUES(1,5000)");
        CHECK(!duckdb_bind_int32(p, 1, pass ? 100 : 0));
        duckdb_result r;
        CHECK(!duckdb_execute_prepared(p, &r));
        CHECK(duckdb_row_count(&r) == 32);
        for (int i = 0; i < 32; i++)
            CHECK(duckdb_value_int64(&r, 0, i) == (pass == 1 ? 1 : 2));
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&p);
    setup(c, "INSERT INTO probes VALUES(128,NULL),(129,10001)");
    compare(c, simple, false, 0);
    setup(c, "DROP TABLE links");
    setup(c, "DROP TABLE flags");
    setup(c, "DROP TABLE targets");
    setup(c, "DROP TABLE probes");
}

static void distinct_widths(void) {
    for (unsigned test = 0; test < 2; test++) {
        workspace w = {.max = 16 * 1024 * 1024};
        group_map m = {.count = 1, .bytes = 65536 * sizeof(total)};
        m.state = calloc(65536, sizeof(total));
        CHECK(m.state);
        w.used = m.bytes;
        for (int pass = 0; pass < 2; pass++)
            for (unsigned i = 0; i < 512; i++)
                CHECK(!r_count_distinct(&m, &w, m.state, i));
        CHECK(!r_count_distinct(&m, &w, m.state + 65534, 65535));
        CHECK(m.packed && m.used == 513 && m.state->count == 512);
        CHECK(!r_count_distinct(&m, &w, m.state + (test ? 65535 : 0), test ? 0 : 65536));
        CHECK(!m.packed && m.distinct && m.used == 514);
        CHECK(!r_count_distinct(&m, &w, m.state + 65534, 65535));
        CHECK(!r_count_distinct(&m, &w, m.state, INT64_MIN));
        CHECK(!r_count_distinct(&m, &w, m.state, INT64_MAX));
        CHECK(m.used == 516 && m.state[65534].count == 1);
        r_group_drop(&m, &w);
        CHECK(!w.used);
    }
}

static void shared_aggregates(duckdb_connection c) {
    setup(c, "CREATE TABLE samples AS SELECT i//37 AS g, i%31 AS fk, i%5 AS zone_id, "
             "CASE WHEN i%13=0 THEN NULL ELSE (i%9-4)::DECIMAL(9,2) END AS price, "
             "i%7 AS units FROM range(98321) t(i)");
    setup(c, "CREATE TABLE zones AS SELECT i AS z, (i%3)::VARCHAR AS tag FROM range(5) t(i)");
    auk_catalog *cat = dc_conn(c)->db->catalog;
    source *samples = r_find(cat, "samples"), *keys = r_find(cat, "keys"), *zones = r_find(cat, "zones");
    samples->batch = keys->batch = zones->batch = track_batch;
    const char *common = "SELECT g,SUM(price*units) AS amount FROM samples,keys,zones "
                         "WHERE fk=key_id AND zone=z AND tag='2' GROUP BY g HAVING SUM(price*units) > "
                         "(SELECT SUM(price*units)*0.0001 FROM samples,keys,zones "
                         "WHERE fk=key_id AND zone=z AND tag='2') ORDER BY amount DESC,g";
    trees = 0;
    compare(c, common, false, 0);
    CHECK(trees == 1);
    CHECK(scan_count(c, common) == 98321 + 31 + 5);
    /* Both arms contain the same fields. Distinct predicates, operands
     * and join edges must not accidentally share a total. */
    const char *different =
        "SELECT g,SUM(price) FROM samples,keys,zones WHERE fk=key_id AND zone=z AND tag='2' "
        "GROUP BY g HAVING SUM(price)>(SELECT SUM(price) FROM samples,keys,zones "
        "WHERE fk=key_id AND zone=z AND tag='0') ORDER BY g";
    compare(c, different, false, 0);
    CHECK(scan_count(c, different) > 2 * 98321);
    compare(c,
            "SELECT g,SUM(units),(SELECT SUM(fk) FROM samples,keys,zones WHERE fk=key_id AND zone=z) "
            "FROM samples,keys,zones WHERE fk=key_id AND zone=z GROUP BY g ORDER BY g LIMIT 10",
            false, 0);
    compare(
        c,
        "SELECT g,SUM(units),(SELECT SUM(units) FROM samples,keys,zones WHERE fk=key_id AND zone_id=z "
        "AND tag='1') "
        "FROM samples,keys,zones WHERE fk=key_id AND zone=z AND tag='1' GROUP BY g ORDER BY g LIMIT 10",
        false, 0);
    /* Two independent probes. NULLs and duplicates in the input measure,
     * a partial last batch, repeated aggregates and worker boundary keys. */
    trees = 0;
    compare(
        c,
        "SELECT g,COUNT(*),SUM(price),AVG(price),COUNT(price),MAX(price),MIN(price),SUM(price),COUNT(*) "
        "FROM samples,keys,zones WHERE fk=key_id AND zone_id=z AND tag='2' AND units<>0 "
        "GROUP BY g ORDER BY g",
        false, 0);
    CHECK(trees == 1);
    /* Gather both build columns after compacting a partial batch of
     * leading lookup hits. The secondary tests drop rows between hits. */
    trees = 0;
    compare(c,
            "SELECT zone,tag,SUM(key_id),SUM(units),COUNT(*) FROM samples,keys,zones "
            "WHERE fk=key_id AND zone_id=z AND tag='2' AND key_id<25 AND units<>0 "
            "GROUP BY zone,tag ORDER BY zone,tag",
            false, 0);
    CHECK(trees == 1);
    compare(c,
            "SELECT fk,COUNT(*),AVG(price),(SELECT AVG(price) FROM samples,keys,zones "
            "WHERE fk=key_id AND zone_id=z) FROM samples,keys,zones WHERE fk=key_id AND zone_id=z "
            "GROUP BY fk ORDER BY fk",
            false, 0);
    compare(c,
            "SELECT fk,SUM(price),SUM(price),COUNT(*) FROM samples,keys,zones "
            "WHERE fk=key_id AND zone_id=z GROUP BY fk ORDER BY fk",
            false, 16384);
    compare(c,
            "SELECT fk,COUNT(*),SUM(price),SUM(price) FROM samples,keys,zones "
            "WHERE fk=key_id AND zone_id=z AND tag='absent' GROUP BY fk ORDER BY fk",
            false, 0);

    /* Reuse also applies when working through the row executor. */
    samples->batch = NULL;
    compare(c, common, false, 0);
    CHECK(scan_count(c, common) < 2 * 98321);
    compare(c,
            "SELECT fk,COUNT(DISTINCT units),COUNT(DISTINCT units),"
            "SUM(price) FILTER(WHERE units>0),SUM(price) FILTER(WHERE units=0) "
            "FROM samples GROUP BY fk ORDER BY fk",
            false, 0);
    samples->batch = track_batch;
    /* A repeated matching build key must preserve join multiplicity. */
    setup(c, "INSERT INTO zones VALUES (2,'2'), (NULL,'2')");
    trees = 0;
    compare(c, common, false, 0);
    CHECK(!trees);
    samples->batch = keys->batch = zones->batch = dc_batch;
    setup(c, "DROP TABLE samples");
    setup(c, "DROP TABLE zones");

    setup(c, "CREATE TABLE amounts(k BIGINT, v DECIMAL(18,0))");
    setup(c, "INSERT INTO amounts VALUES (1,999999999999999999),(2,1),(3,NULL)");
    expect_error(c, "SELECT k,SUM(v),(SELECT SUM(v) FROM amounts) FROM amounts GROUP BY k",
                 AUK_OVERFLOW);
    compare(c,
            "SELECT k,SUM(v),CASE WHEN k<0 THEN (SELECT SUM(v) FROM amounts) ELSE 0 END "
            "FROM amounts GROUP BY k ORDER BY k",
            false, 0);
    setup(c, "INSERT INTO amounts VALUES (4,-999999999999999999)");
    compare(c, "SELECT k,SUM(v),(SELECT SUM(v) FROM amounts),SUM(v) FROM amounts GROUP BY k ORDER BY k",
            false, 0);
    compare(c,
            "SELECT k,COUNT(v),(SELECT COUNT(v) FROM amounts),COUNT(*) FROM amounts "
            "GROUP BY k HAVING COUNT(v)>0 ORDER BY k",
            false, 0);
    CHECK(scan_count(c, "SELECT k,COUNT(v),(SELECT COUNT(v) FROM amounts) FROM amounts GROUP BY k") ==
          4);
    /* The same prepared statement must see the current rows and bindings. */
    duckdb_prepared_statement stmt = NULL;
    CHECK(!duckdb_prepare(c,
                          "SELECT k,SUM(v),(SELECT SUM(v) FROM amounts WHERE k>=$1) "
                          "FROM amounts WHERE k>=$1 GROUP BY k ORDER BY k",
                          &stmt));
    for (int pass = 0; pass < 2; pass++) {
        if (pass)
            setup(c, "INSERT INTO amounts VALUES (1, -1)");
        CHECK(!duckdb_bind_int64(stmt, 1, pass ? 1 : 2));
        duckdb_result r;
        CHECK(!duckdb_execute_prepared(stmt, &r));
        CHECK(duckdb_row_count(&r) == (pass ? 4u : 3u));
        char *value = duckdb_value_varchar(&r, 2, 0);
        CHECK(value && !strcmp(value, pass ? "0" : "-999999999999999998"));
        duckdb_free(value);
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&stmt);
    setup(c, "DROP TABLE amounts");
}

/* Compare position-based joins against the complete row executor. */
static void joined_values(duckdb_connection c) {
    setup(c, "CREATE TABLE tx AS SELECT i AS id,i%4096 AS fk,(i//4096)%2 AS leg,"
             "i%13 AS dk,CASE WHEN i%31=0 THEN NULL ELSE i%11 END AS v FROM range(98321) r(i)");
    setup(
        c,
        "CREATE TABLE dims AS SELECT i AS did,CASE WHEN i%3=0 THEN NULL ELSE (i%4)::VARCHAR END AS tag,"
        "CASE WHEN i=5 THEN NULL WHEN i%2=0 THEN DATE '2024-02-29' ELSE DATE '2023-01-01' END AS dt,"
        "i%7 AS zone FROM range(13) r(i)");
    setup(c, "CREATE TABLE rates AS SELECT i//2 AS pid,i%2 AS side,"
             "CASE WHEN i%11=0 THEN NULL ELSE (i%7-3)::DECIMAL(8,2) END AS price FROM range(8192) r(i)");
    auk_catalog *cat = dc_conn(c)->db->catalog;
    source *tx = r_find(cat, "tx"), *dims = r_find(cat, "dims"), *rates = r_find(cat, "rates");
    CHECK(rates->store->access[0] && rates->store->access[0]->next);
    tx->batch = dims->batch = rates->batch = track_batch;
    const char *profit = "SELECT tag,yr,SUM(amount),COUNT(amount) FROM "
                         "(SELECT tag,extract(year FROM dt) AS yr,price*v AS amount FROM tx,dims,rates "
                         "WHERE fk=pid AND side=leg AND dk=did) x GROUP BY tag,yr ORDER BY tag,yr";
    trees = 0;
    compare(c, profit, false, 0);
    CHECK(trees == 1);
    CHECK(scan_count(c, profit) == 98321 + 13); /* rates uses its existing index */
    trees = 0;
    compare(c,
            "SELECT tag,SUM(price),COUNT(*) FROM tx,dims,rates WHERE fk=pid AND leg=side "
            "AND dk=did AND dt>=CAST('2024-01-01' AS DATE) AND dt<CAST('2025-01-01' AS DATE) "
            "AND tag LIKE '%2%' GROUP BY tag ORDER BY tag",
            false, 0);
    CHECK(trees == 1);
    /* An indexed chain returns two matches for a qualifying pair. The
     * partial reduction must be discarded before replaying the join. */
    setup(c, "CREATE TABLE repeats AS SELECT i//2 AS pid,CASE WHEN i=1 THEN 0 ELSE i%2 END AS side,"
             "i%7 AS price FROM range(8192) r(i)");
    tx = r_find(cat, "tx");
    dims = r_find(cat, "dims");
    source *repeats = r_find(cat, "repeats");
    CHECK(repeats->store->access[0] && repeats->store->access[0]->next);
    repeats->batch = track_batch;
    trees = 0;
    compare(c,
            "SELECT tag,SUM(price),COUNT(*) FROM tx,dims,repeats WHERE fk=pid AND leg=side AND dk=did "
            "GROUP BY tag ORDER BY tag",
            false, 0);
    CHECK(!trees);
    setup(c, "DROP TABLE repeats");
    setup(c, "DROP TABLE rates");

    /* Five adjacent rows per key span a block boundary. A repeated
     * match inside the first four or on the following page invalidates
     * the partial totals and must replay the entire join. */
    const char *sides[] = {"i%5", "CASE WHEN i=3 THEN 0 ELSE i%5 END",
                           "CASE WHEN i=16384 THEN 0 ELSE i%5 END"};
    for (unsigned i = 0; i < sizeof(sides) / sizeof(sides[0]); i++) {
        char sql[256];
        snprintf(sql, sizeof(sql), "CREATE TABLE rates AS SELECT i//5 AS pid,%s AS side,"
                                   "i-10000 AS price FROM range(20480) r(i)", sides[i]);
        setup(c, sql);
        r_find(cat, "tx")->batch = r_find(cat, "dims")->batch = r_find(cat, "rates")->batch = track_batch;
        trees = 0;
        compare(c, profit, false, 0);
        CHECK(trees == (i == 0));
        setup(c, "DROP TABLE rates");
    }

    /* A unique leading key determines the other grouping fields, including
     * values on a descendant. Cover multiple build blocks and tied sums. */
    setup(c, "CREATE TABLE owners AS SELECT i AS oid, (i%13) AS region, "
             "CASE WHEN i%101=0 THEN NULL ELSE (i%31)::VARCHAR END AS name, "
             "CASE WHEN i%97=0 THEN NULL ELSE i%7 END AS fee, "
             "(CASE WHEN i=1 THEN 999999999999999999 ELSE 1 END)::DECIMAL(18,0) AS cost "
             "FROM range(8192) r(i)");
    tx = r_find(cat, "tx");
    dims = r_find(cat, "dims");
    source *owners = r_find(cat, "owners");
    tx->batch = dims->batch = owners->batch = track_batch;
    const char *rollup = "SELECT oid,name,tag,SUM(fee) AS total FROM tx,owners,dims "
                         "WHERE fk=oid AND region=did GROUP BY oid,name,tag "
                         "ORDER BY total DESC NULLS FIRST LIMIT 31 OFFSET 9";
    trees = 0;
    compare(c, rollup, false, 0);
    CHECK(trees == 1);
    compare(c,
            "SELECT oid,name,tag,COUNT(*) AS cnt FROM tx,owners,dims WHERE fk=oid AND region=did "
            "GROUP BY oid,name,tag ORDER BY cnt LIMIT 23 OFFSET 10",
            false, 0);
    trees = 0;
    compare(c,
            "SELECT tag,COUNT(*),SUM(v) FROM tx,dims,owners WHERE fk=oid AND dk=did "
            "AND fee=zone GROUP BY tag ORDER BY tag",
            false, 0);
    CHECK(trees == 1);
    /* The probe key determines both the order and the descendant.
     * Equal leading totals still need the secondary ordering terms. */
    trees = 0;
    const char *foreign =
        "SELECT fk,name,tag,COUNT(*) AS n FROM tx,owners,dims "
        "WHERE fk=oid AND region=did AND id>100 AND fee<>2 "
        "GROUP BY fk,name,tag ORDER BY n DESC,tag DESC NULLS LAST,name,fk LIMIT 19 OFFSET 3";
    compare(c, foreign, false, 0);
    CHECK(trees == 1);
    compare(c,
            "SELECT fk,name,tag,SUM(v) AS s FROM tx,owners,dims WHERE fk=oid AND region=did "
            "AND id<1000 GROUP BY fk,name,tag ORDER BY s DESC,tag,fk LIMIT 22",
            false, 0);
    compare(c,
            "SELECT name,COUNT(*) FROM tx,owners,dims WHERE fk=oid AND dk=did AND "
            "v>=7 AND tag='2' AND fee>0 GROUP BY name ORDER BY name",
            false, 0);
    compare(c,
            "SELECT fk,COUNT(*),SUM(v) FROM tx,owners,dims WHERE fk=oid AND dk=did "
            "AND id<0 GROUP BY fk ORDER BY fk",
            false, 0);
    /* Errors in a losing group must not disappear behind the bound. */
    expect_error(c,
                 "SELECT oid,name,tag,SUM(cost) AS total FROM tx,owners,dims "
                 "WHERE fk=oid AND region=did GROUP BY oid,name,tag ORDER BY total LIMIT 1",
                 AUK_OVERFLOW);
    compare(c,
            "SELECT tag,SUM(v) FROM tx,dims,owners WHERE fk=oid AND dk=did "
            "AND fee=zone GROUP BY tag ORDER BY tag",
            false, 16384);
    compare(c,
            "SELECT tag,yr,SUM(m) FROM (SELECT tag, extract(year FROM dt) AS yr, "
            "v*fee AS m FROM tx,dims,owners WHERE fk=oid AND region=did AND tag<>'3') q "
            "GROUP BY tag,yr ORDER BY tag,yr",
            false, 0);
    /* Reusing the SQL after an insert must see the repeated build key. */
    duckdb_prepared_statement prepared = NULL;
    CHECK(!duckdb_prepare(c, rollup, &prepared));
    duckdb_result r;
    CHECK(!duckdb_execute_prepared(prepared, &r));
    duckdb_destroy_result(&r);
    setup(c, "INSERT INTO owners VALUES (5,1,'extra',32,1)");
    trees = 0;
    CHECK(!duckdb_execute_prepared(prepared, &r));
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&prepared);
    CHECK(!trees);
    compare(c, foreign, false, 0);
    CHECK(!trees);
    compare(c, rollup, false, 0);
    setup(c, "DROP TABLE owners");
    setup(c, "DROP TABLE dims");
    setup(c, "DROP TABLE tx");
}

static void fixed_reductions(duckdb_connection c) {
    /* Two dictionary columns, reused arguments and seven independent
     * sums. Some groups are absent from the last partial vector. */
    setup(c, "CREATE TABLE charges AS SELECT (i%3)::VARCHAR AS tag,(i%2)::VARCHAR AS state,"
             "(i%17-8)::DECIMAL(8,2) AS a,(i%9-4)::DECIMAL(6,3) AS b,"
             "(i%6-2)::DECIMAL(8,2) AS d,i%31-15 AS v, "
             "CASE WHEN i%17=0 THEN DATE '2025-01-01' ELSE DATE '2024-01-01' END AS dt "
             "FROM range(98321) t(i)");
    const char *sql =
        "SELECT tag,state,COUNT(*),SUM(a),SUM(b),SUM(d),SUM(a*(1-b)),"
        "SUM(a*(1-b)*(1+d)),SUM(a+b),SUM(d-a),AVG(a),AVG(b),AVG(d) "
        "FROM charges WHERE dt<=CAST('2024-11-30' AS DATE) GROUP BY tag,state ORDER BY tag,state";
    compare(c, sql, false, 0);
    compare(c, sql, false, 65536);
    compare(c,
            "SELECT tag,COUNT(v),SUM(a*b),AVG(d),SUM(v),SUM(b-a) FROM charges "
            "WHERE v<>0 AND a>=-6 AND v<10 GROUP BY tag ORDER BY tag",
            false, 0);
    compare(c, "SELECT d,COUNT(*),SUM(a),AVG(b) FROM charges WHERE v>8 GROUP BY d ORDER BY d", false, 0);
    compare(c, "SELECT tag,COUNT(*),SUM(a) FROM charges WHERE v>25 GROUP BY tag", false, 0);
    compare(c,
            "SELECT v,SUM(a),SUM(b),COUNT(*) FROM charges WHERE v>=0 AND d<=1 "
            "GROUP BY v ORDER BY v",
            false, 0);
    compare(c, "SELECT v,SUM(a),AVG(b),COUNT(*) FROM charges WHERE v=2 GROUP BY v ORDER BY v", false, 0);
    setup(c, "INSERT INTO charges VALUES (NULL,'2',NULL,1,2,3,DATE '2024-01-01'),"
             "('0','1',1,NULL,3,4,NULL),('0','1',1,1,NULL,5,DATE '2024-01-02')");
    compare(c, sql, false, 0);
    setup(c, "DROP TABLE charges");

    /* Narrow temporary lanes may be unsafe even when the result and
     * every SQL expression fit. Ordinary wide reduction must still work. */
    setup(c, "CREATE TABLE extremes(k BIGINT, x BIGINT, amount DECIMAL(18,0))");
    setup(c, "INSERT INTO extremes VALUES (1,-9223372036854775808,999999999999999999),"
             "(1,9223372036854775807,-999999999999999999),(2,0,1),(2,1,2)");
    /* Bound parameters can change the unsigned interval on every call.
     * Check endpoints without using SQL to generate the expected answers. */
    const int64_t xs[] = {INT64_MIN, INT64_MAX, 0, 1};
    const char *ops[] = {"=", "<>", "<", "<=", ">", ">="};
    for (int op = 0; op < 6; op++) {
        char text[256];
        snprintf(text, sizeof(text),
                 "SELECT k,COUNT(*),CAST(SUM(k) AS BIGINT) FROM extremes "
                 "WHERE x%s$1 GROUP BY k ORDER BY k",
                 ops[op]);
        current = text;
        duckdb_prepared_statement stmt = NULL;
        CHECK(!duckdb_prepare(c, text, &stmt));
        for (int j = 0; j <= 4; j++) {
            int64_t limit = j == 4 ? 0 : xs[j];
            CHECK(!(j == 4 ? duckdb_bind_null(stmt, 1) : duckdb_bind_int64(stmt, 1, limit)));
            duckdb_result r;
            CHECK(!duckdb_execute_prepared(stmt, &r));
            idx_t pos = 0;
            for (int k = 1; k <= 2; k++) {
                int n = 0;
                for (int i = 2 * k - 2; j != 4 && i < 2 * k; i++) {
                    int64_t x = xs[i];
                    n += op == 0   ? x == limit
                         : op == 1 ? x != limit
                         : op == 2 ? x < limit
                         : op == 3 ? x <= limit
                         : op == 4 ? x > limit
                                   : x >= limit;
                }
                if (n) {
                    CHECK(pos < duckdb_row_count(&r));
                    CHECK(duckdb_value_int64(&r, 0, pos) == k);
                    CHECK(duckdb_value_int64(&r, 1, pos) == n);
                    CHECK(duckdb_value_int64(&r, 2, pos) == n * k);
                    pos++;
                }
            }
            CHECK(duckdb_row_count(&r) == pos);
            duckdb_destroy_result(&r);
        }
        duckdb_destroy_prepare(&stmt);
    }
    compare(c, "SELECT k,SUM(x),AVG(x),SUM(amount),COUNT(*) FROM extremes GROUP BY k", false, 0);
    compare(c, "SELECT k,SUM(x+1),SUM(amount*2),COUNT(*) FROM extremes WHERE k=2 GROUP BY k", false, 0);
    expect_error(c, "SELECT k,SUM(amount*2),COUNT(*) FROM extremes GROUP BY k", AUK_OVERFLOW);
    expect_error(c, "SELECT k,SUM(x+1),COUNT(*) FROM extremes GROUP BY k", AUK_OVERFLOW);
    setup(c, "INSERT INTO extremes VALUES (2,2,999999999999999999)");
    expect_error(c, "SELECT k,SUM(amount),COUNT(*) FROM extremes GROUP BY k", AUK_OVERFLOW);
    setup(c, "DROP TABLE extremes");
}

/* The first build column has 128 duplicates per value. The second
 * column has one. Both equalities are mandatory in the same join. */
static void indexed_costs(duckdb_connection c) {
    setup(c, "CREATE TABLE choices AS SELECT i%128 AS bucket,i AS ticket FROM range(16384) t(i)");
    setup(c, "CREATE TABLE lookups AS SELECT i%128 AS b,i AS k FROM range(20000) t(i)");
    const char *sql = "SELECT COUNT(*) FROM lookups,choices WHERE b=bucket AND k=ticket";
    current = sql;
    duckdb_prepared_statement h = NULL;
    CHECK(!duckdb_prepare(c, sql, &h));
    dc_statement *s = dc_stmt(h);
    CHECK(s->program->steps[0].rkey == 1);
    for (int i = 0; i < 2; i++) {
        duckdb_result r;
        CHECK(!duckdb_execute_prepared(h, &r));
        CHECK(duckdb_value_int64(&r, 0, 0) == 16384 + i);
        duckdb_destroy_result(&r);
        if (!i)
            setup(c, "INSERT INTO choices VALUES (0,0),(0,NULL)");
    }
    duckdb_destroy_prepare(&h);
    setup(c, "DROP TABLE choices");
    setup(c, "DROP TABLE lookups");
}

/* Correlations with ordered and scattered keys use the same SQL,
 * including backward seeks, repeated keys and NULL secondary values. */
static void correlated_pairs(duckdb_connection c) {
    setup(c, "CREATE TABLE requests(seq BIGINT,a BIGINT,b BIGINT)");
    setup(c, "INSERT INTO requests VALUES (0,0,1),(1,0,2),(2,0,NULL),(3,0,3),"
             "(4,9,1),(5,7,2),(6,-1,3),(7,1,7),(8,1,8),(9,2,0),(10,NULL,9),(11,1,1)");
    const char *sum = "SELECT seq,(SELECT SUM(v) FROM pairs WHERE k=a AND tag=b AND v>7),"
                      "(SELECT COUNT(*) FROM pairs WHERE a=k AND b<>tag) FROM requests ORDER BY seq";
    const char *exists =
        "SELECT seq FROM requests WHERE EXISTS(SELECT * FROM pairs WHERE k=a AND tag<>b) "
        "AND NOT EXISTS(SELECT * FROM pairs WHERE k=a AND tag=b AND v<20) ORDER BY seq";
    for (int i = 0; i < 4; i++) {
        /* Ordered run across multiple full blocks. An equality can return
         * at either end, so a subsequent probe must start at the first hit. */
        const char *key = i == 0   ? "CASE WHEN i<17000 THEN 0 WHEN i<20000 THEN 1 ELSE 7 END"
                          : i == 1 ? "i%1024"
                          : i == 2 ? "i%512"
                                   : "i%128";
        char sql[512];
        snprintf(sql, sizeof(sql),
                 "CREATE TABLE pairs AS SELECT %s AS k, "
                 "CASE WHEN i%%29=0 THEN NULL ELSE i%%11 END AS tag,i AS v FROM range(32768) t(i)",
                 key);
        setup(c, sql);
        compare(c, sum, false, 0);
        compare(c, exists, false, 0);
        compare(c,
                "SELECT seq,(SELECT COUNT(*) FROM pairs WHERE k=a AND tag<>b AND v<seq+500) "
                "FROM requests ORDER BY seq",
                false, 0);
        if (i == 1) {
            /* The next execution must see new rows after index invalidation. */
            duckdb_prepared_statement p;
            CHECK(!duckdb_prepare(c,
                                  "SELECT (SELECT COUNT(*) FROM pairs WHERE k=a AND tag=b AND v>=$1) "
                                  "FROM requests WHERE seq=0",
                                  &p));
            for (int pass = 0; pass < 2; pass++) {
                CHECK(!duckdb_bind_int64(p, 1, pass ? 32768 : 0));
                duckdb_result r;
                CHECK(!duckdb_execute_prepared(p, &r));
                int expected = 0;
                for (int j = 0; !pass && j < 32768; j += 1024)
                    expected += j % 29 && j % 11 == 1;
                CHECK(duckdb_value_int64(&r, 0, 0) == expected + pass);
                duckdb_destroy_result(&r);
                if (!pass)
                    setup(c, "INSERT INTO pairs VALUES(0,1,32768)");
            }
            duckdb_destroy_prepare(&p);
        }
        setup(c, "DROP TABLE pairs");
    }
    /* Secondary NULL comparisons must preserve UNKNOWN. A later
     * expression may still raise a conversion error. */
    setup(c, "CREATE TABLE pairs AS SELECT i%512 AS k,CASE WHEN i=0 THEN NULL ELSE 1 END AS tag, "
             "CASE WHEN i=0 THEN 'bad' ELSE '5' END AS v FROM range(8192) t(i)");
    expect_error(c,
                 "SELECT (SELECT COUNT(*) FROM pairs WHERE k=a AND tag=b AND v::INTEGER>0) "
                 "FROM requests WHERE seq=0",
                 AUK_CONVERSION);
    setup(c, "DROP TABLE pairs");
    setup(c, "DROP TABLE requests");
}

static void decimal_thresholds(duckdb_connection c) {
    setup(c, "CREATE TABLE measures(k BIGINT, v DECIMAL(18,2))");
    setup(c, "INSERT INTO measures VALUES(1,-2.50),(2,NULL),(3,8.01),(3,-1.00),(4,0.00)");
    const char *ops[] = {"=", "<>", "<", "<=", ">", ">="};
    for (int i = 0; i < 6; i++) {
        char sql[512];
        snprintf(sql, sizeof(sql),
                 "SELECT k,SUM(v) FROM measures GROUP BY k HAVING SUM(v)%s"
                 "(SELECT 7.010::DECIMAL(8,3)) ORDER BY k",
                 ops[i]);
        compare(c, sql, false, 0);
    }
    compare(
        c,
        "SELECT k,SUM(v) FROM measures GROUP BY k HAVING SUM(v)>(SELECT SUM(v) FROM measures WHERE k=2)",
        false, 0);
    compare(c, "SELECT k,SUM(v) FROM measures GROUP BY k HAVING SUM(v) >= -1 ORDER BY k", false, 0);
    compare(c,
            "SELECT k,SUM(v) FROM measures GROUP BY k HAVING SUM(v) > "
            "(SELECT MAX(v) FROM measures m WHERE m.k=measures.k) ORDER BY k",
            false, 0);
    duckdb_prepared_statement p;
    CHECK(
        !duckdb_prepare(c, "SELECT k FROM measures GROUP BY k HAVING SUM(v)>$1::BIGINT ORDER BY k", &p));
    for (int j = 0; j < 3; j++) {
        CHECK(!duckdb_bind_int64(p, 1, j == 0 ? -3 : j == 1 ? 1 : INT64_MAX));
        duckdb_result r;
        CHECK(!duckdb_execute_prepared(p, &r));
        CHECK(duckdb_row_count(&r) == (idx_t)(j == 0 ? 3 : j == 1 ? 1 : 0));
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&p);
    setup(c, "INSERT INTO measures VALUES (6,9999999999999999.99),(6,0.01)");
    expect_error(c, "SELECT k FROM measures GROUP BY k HAVING SUM(v)<(SELECT 0)", AUK_OVERFLOW);
    setup(c, "DROP TABLE measures");
}

static unsigned launches;
static void measured_parallel(unsigned n, void *(*fn)(void *), void *jobs, size_t stride) {
    ++launches;
    dc_parallel(n, fn, jobs, stride);
}

static void grouped_union(duckdb_connection c) {
    source *src = r_find(dc_conn(c)->db->catalog, "readings");
    src->parallel = measured_parallel;
    /* Every complete cycle repeats the same 31 groups and values.
     * At least 65,536 distinct entries occur across three partitions. */
    const char *counts =
        "SELECT k,COUNT(DISTINCT i%31744) FILTER(i>=0) FROM readings GROUP BY k ORDER BY k";
    launches = 0;
    compare(c, counts, false, 0);
    CHECK(launches == 2);
    compare(c,
            "SELECT k,COUNT(DISTINCT i%31744) FILTER(k<>0 AND i<90000) FROM readings "
            "GROUP BY k ORDER BY k",
            false, 0);
    compare(c,
            "SELECT k,COUNT(DISTINCT CASE WHEN k=1 THEN NULL ELSE i%31744 END) FILTER(i>=0) "
            "FROM readings GROUP BY k ORDER BY k",
            false, 0);
    duckdb_result r = query(c, counts);
    CHECK(duckdb_row_count(&r) == 31);
    for (int i = 0; i < 31; i++)
        CHECK(duckdb_value_int64(&r, 1, i) == 1024);
    duckdb_destroy_result(&r);
    /* Each of the 1,024 groups has the same 32 distinct values across
     * three partitions. The final count can use disjoint group ranges. */
    const char *many = "SELECT i%1024 AS g,COUNT(DISTINCT i%32768) FILTER(i>=0) "
                       "FROM readings GROUP BY g ORDER BY g";
    launches = 0;
    compare(c, many, false, 0);
    CHECK(launches == 3);
    r = query(c, many);
    CHECK(duckdb_row_count(&r) == 1024);
    for (int i = 0; i < 1024; i++)
        CHECK(duckdb_value_int64(&r, 1, i) == 32);
    duckdb_destroy_result(&r);
    /* A negative set widens the representation and uses the serial union. */
    launches = 0;
    compare(c, "SELECT k,COUNT(DISTINCT -(i%31744)) FILTER(i>=0) FROM readings GROUP BY k ORDER BY k",
            false, 0);
    CHECK(launches == 1);
    /* Duplicates within each worker precede the first wide or negative
     * value. Widening must discard the earlier duplicates exactly once. */
    const char *mixed = "SELECT i%2 AS g,COUNT(DISTINCT CASE WHEN i=30000 THEN -1 "
                        "WHEN i=90001 THEN 65536 ELSE i%10 END) FILTER(i>=0) "
                        "FROM readings GROUP BY g ORDER BY g";
    compare(c, mixed, false, 0);
    r = query(c, mixed);
    CHECK(duckdb_row_count(&r) == 2);
    CHECK(duckdb_value_int64(&r, 1, 0) == 6);
    CHECK(duckdb_value_int64(&r, 1, 1) == 6);
    duckdb_destroy_result(&r);
    /* With a small workspace a duplicate-heavy partition switches to a
     * local hash set before the final combine. */
    launches = 0;
    compare(c, "SELECT k,COUNT(DISTINCT i%5) FILTER(i>=0) FROM readings GROUP BY k ORDER BY k",
            false, 2 * 1024 * 1024);
    CHECK(launches == 1);
    src->parallel = dc_parallel;
    setup(c, "CREATE TABLE flags2 AS SELECT i AS id, i%13 AS label FROM range(8192) t(i)");
    setup(c, "CREATE TABLE events2 AS SELECT i AS seq, i//8 AS fk FROM range(65536) t(i)");
    /* A filter may reject the first row or intermediate duplicates. */
    compare(c,
            "SELECT label, COUNT(DISTINCT seq) FILTER(seq%5<>0),SUM(seq) FROM events2 JOIN flags2 "
            "ON fk=id WHERE seq%2=1 AND label>0 GROUP BY label ORDER BY label",
            false, 0);
    /* A duplicate build key must preserve multiplicity. */
    setup(c, "INSERT INTO flags2 VALUES(7,6),(7,5)");
    compare(c,
            "SELECT label, COUNT(DISTINCT seq) FILTER(seq%5<>0),SUM(seq) FROM events2 JOIN flags2 "
            "ON fk=id WHERE seq%2=1 AND label>0 GROUP BY label ORDER BY label",
            false, 0);
    setup(c, "DROP TABLE events2");
    setup(c, "DROP TABLE flags2");
}

static void shared_build(duckdb_connection c) {
    setup(c, "CREATE TABLE names2(k BIGINT, label VARCHAR)");
    setup(c, "INSERT INTO names2 VALUES(1,'one'),(1,'again'),(2,'two'),(NULL,'unknown')");
    setup(c, "CREATE TABLE facts2(k BIGINT, v BIGINT)");
    setup(c, "INSERT INTO facts2 VALUES(1,9),(1,7),(NULL,22),(3,12),(5,3)");
    compare(c,
            "WITH g AS (SELECT k,SUM(v) AS val FROM facts2 GROUP BY k) "
            "SELECT label,val,(SELECT COUNT(*) FROM g) FROM names2 LEFT JOIN g ON names2.k=g.k "
            "ORDER BY label",
            false, 0);
    compare(c,
            "WITH g AS (SELECT k,SUM(v) AS val FROM facts2 GROUP BY k ORDER BY k LIMIT 2 OFFSET 1) "
            "SELECT label,val FROM names2 JOIN g ON names2.k=g.k ORDER BY label",
            false, 0);
    compare(c,
            "WITH g AS (SELECT k,MIN(label) AS name FROM names2 GROUP BY k) "
            "SELECT v,name FROM facts2 LEFT JOIN g ON facts2.k=g.k ORDER BY v",
            false, 0);
    compare(c,
            "WITH g AS (SELECT k,SUM(v) AS val FROM facts2 GROUP BY k) "
            "SELECT v,(SELECT MAX(val) FROM g),(SELECT MIN(val) FROM g) FROM facts2 ORDER BY v",
            false, 0);
    compare(c,
            "WITH g AS (SELECT k,SUM(v) AS val FROM facts2 GROUP BY k) "
            "SELECT v,(SELECT MAX(val) FROM g WHERE k<0) FROM facts2 ORDER BY v",
            false, 0);
    setup(c, "DROP TABLE names2");
    setup(c, "DROP TABLE facts2");
    setup(c, "CREATE TABLE sorted2 AS SELECT i-32768 AS id FROM range(98304) t(i)");
    setup(c, "CREATE TABLE wanted2(id2 BIGINT)");
    setup(c, "INSERT INTO wanted2 VALUES(-32768),(-1),(0),(64),(64),(65535)");
    const char *sql = "SELECT id FROM sorted2 WHERE id IN (SELECT id2 FROM wanted2) ORDER BY id";
    compare(c, sql, false, 0);
    CHECK(scan_count(c, sql) < 98304);
    setup(c, "INSERT INTO wanted2 VALUES(NULL)");
    compare(c, "SELECT id FROM sorted2 WHERE id NOT IN (SELECT id2 FROM wanted2)", false, 0);
    setup(c, "DROP TABLE sorted2");
    setup(c, "DROP TABLE wanted2");
}

/* A filtered unique index keeps the original row numbers. Holes, an
 * absent dictionary value and a new binding all need independent checks. */
static void filtered_keys(duckdb_connection c) {
    setup(c, "CREATE TABLE lookup AS SELECT i*2-65536 AS k, (i%4)::VARCHAR AS label, "
             "CASE WHEN i%11=0 THEN NULL ELSE i END AS amount FROM range(65536) t(i)");
    setup(c, "CREATE TABLE probe AS SELECT i-65538 AS k FROM range(131077) t(i)");
    const char *sql = "SELECT COUNT(*) FILTER (WHERE a.k<0) FROM probe a JOIN lookup b "
                      "ON a.k=b.k WHERE b.label=?";
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, sql, &p));
    const char *values[] = {"1", "absent", "0", NULL, "2"};
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        CHECK(!(values[i] ? duckdb_bind_varchar(p, 1, values[i]) : duckdb_bind_null(p, 1)));
        duckdb_result r;
        CHECK(!duckdb_execute_prepared(p, &r));
        CHECK(duckdb_value_int64(&r, 0, 0) == (i == 1 || i == 3 ? 0 : 8192));
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&p);
    compare(c, "SELECT SUM(b.amount) FILTER (WHERE a.k>=0) FROM probe a JOIN lookup b "
               "ON a.k=b.k WHERE b.label<>'3'", false, 0);
    compare(c, "SELECT COUNT(*) FILTER (WHERE a.k>=0) FROM probe a JOIN lookup b "
               "ON a.k=b.k WHERE b.amount>=1 AND b.amount<=65535", false, 0);
    compare(c, "SELECT COUNT(*) FILTER (WHERE a.k>=0) FROM probe a JOIN lookup b "
               "ON a.k=b.k WHERE b.amount>=800 AND b.amount<800", false, 0);
    compare(c, "SELECT SUM(b.k) FROM probe a JOIN lookup b ON a.k=b.k "
               "WHERE b.k>=-32766 AND b.k<32769 AND a.k<>16", false, 0);
    compare(c, "SELECT SUM(b.k) FROM probe a JOIN lookup b ON a.k=b.k "
               "WHERE b.k>=9223372036854775807 AND b.k<0", false, 0);
    /* Narrow ranges must keep input order across batches. Exercise a
     * dictionary disjunction, NULLs and a column-to-column comparison. */
    compare(c, "SELECT k,amount FROM lookup WHERE k>=-65333 AND k<65432 "
               "AND (label='0' OR label='3') AND k<amount", false, 0);
    compare(c, "SELECT k FROM lookup WHERE k>=-513 AND k<2049 "
               "AND (label='2' OR label=CAST(NULL AS VARCHAR))", false, 0);
    setup(c, "DROP TABLE probe");
    setup(c, "DROP TABLE lookup");
}

static void parallel_queries(void) {
    duckdb_config cfg = NULL;
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    CHECK(!duckdb_create_config(&cfg));
    CHECK(duckdb_set_config(cfg, "auk_workers", "0") == DuckDBError);
    CHECK(duckdb_set_config(cfg, "auk_workers", "17") == DuckDBError);
    CHECK(duckdb_set_config(cfg, "auk_workers", "-4") == DuckDBError);
    CHECK(duckdb_set_config(cfg, "auk_workers", "2.5") == DuckDBError);
    CHECK(!duckdb_set_config(cfg, "auk_workers", "3"));
    CHECK(!duckdb_open_ext(NULL, &db, cfg, NULL));
    duckdb_destroy_config(&cfg);
    CHECK(!duckdb_connect(db, &c));
    filtered_keys(c);
    setup(c, "CREATE TABLE readings AS SELECT i, i%31 AS k, "
             "CASE WHEN i%19=0 THEN NULL ELSE i-24000 END AS amount FROM range(98321) t(i)");
    setup(c, "CREATE TABLE labels AS SELECT i AS id, CASE WHEN i=0 THEN NULL ELSE (i%7)::VARCHAR END AS "
             "label "
             "FROM range(31) t(i)");
    setup(c, "CREATE TABLE keys AS SELECT i AS key_id, i%5 AS zone FROM range(31) t(i)");
    fixed_reductions(c);
    correlated_pairs(c);
    decimal_thresholds(c);
    grouped_union(c);
    shared_build(c);
    repeated_lookup(c);
    distinct_widths();
    indexed_costs(c);
    joined_values(c);
    shared_aggregates(c);
    grouped_filters(c);
    membership_and_groups(c);
    ordered_reductions(c);
    indexes(c);
    source *src = r_find(dc_conn(c)->db->catalog, "readings");
    CHECK(src != NULL);
    src->scan_columns = tracked_scan;

    /* Compare against sorted reduction with the optimizer disabled. */
    compare(c,
            "SELECT k,SUM(amount),COUNT(amount),AVG(amount),MIN(amount),MAX(amount) "
            "FROM readings GROUP BY k ORDER BY k",
            false, 0);
    compare(c, "SELECT SUM(i),COUNT(*),MAX(amount) FROM readings", false, 0);
    compare(c, "SELECT SUM(i),AVG(i) FROM readings WHERE i>=1024 AND i<81920", false, 0);
    compare(c,
            "SELECT label,SUM(amount),COUNT(*) FROM readings JOIN labels ON k=id "
            "GROUP BY label ORDER BY label",
            false, 0);
    const char *chain = "SELECT label,zone,COUNT(amount),MIN(i),MAX(i),SUM(amount),AVG(amount) "
                        "FROM readings,labels,keys WHERE k=id AND key_id=k GROUP BY label,zone "
                        "HAVING COUNT(amount)>0 ORDER BY label,zone";
    /* This query is also eligible for vector execution. Exercise it,
     * then force the row path for the existing partition checks. */
    source *labels = r_find(dc_conn(c)->db->catalog, "labels");
    source *keys = r_find(dc_conn(c)->db->catalog, "keys");
    trees = 0;
    src->batch = labels->batch = keys->batch = track_batch;
    compare(c, chain, false, 0);
    CHECK(trees == 1);
    labels->batch = keys->batch = dc_batch;
    src->batch = NULL;
    atomic_store(&partitions, 0);
    compare(c, chain, false, 0);
    CHECK(atomic_load(&partitions) == 3);
    atomic_store(&partitions, 0);
    compare(c, chain, false, 262144);
    CHECK(!atomic_load(&partitions));
    src->batch = dc_batch;
    compare(c,
            "SELECT label,yr,SUM(v),COUNT(*) FROM (SELECT label,i%11 AS yr,amount*2 AS v "
            "FROM readings JOIN labels ON id=k) r GROUP BY label,yr ORDER BY ALL",
            false, 0);
    compare(c,
            "SELECT k,COUNT(*) FILTER(i%3=1),SUM(amount) FILTER(amount>0) FROM readings "
            "GROUP BY k ORDER BY k",
            false, 0);
    compare(c,
            "SELECT SUM(CASE WHEN i%2=0 THEN 9223372036854775807 ELSE -9223372036854775807 END) "
            "FROM readings WHERE i<98320",
            false, 0);
    atomic_store(&partitions, 0);
    compare(c,
            "SELECT label, SUM(amount::DOUBLE/3), COUNT(DISTINCT i%7) FROM readings,labels,keys "
            "WHERE k=id AND key_id=k AND i<1000 GROUP BY label ORDER BY 1",
            false, 0);
    CHECK(!atomic_load(&partitions));
    expect_error(c, "SELECT SUM(1//(i-90000)) FROM readings", AUK_DIVIDE_BY_ZERO);

    /* Repeated left keys, an unmatched key, nullable matches and residuals. */
    setup(c, "CREATE TABLE ids AS SELECT i%33 AS id FROM range(66) t(i) ORDER BY id");
    compare(c,
            "SELECT id,COUNT(amount) FROM ids LEFT JOIN readings ON id=k "
            "AND amount>0 GROUP BY id ORDER BY id",
            false, 0);
    compare(c, "SELECT id,COUNT(amount) FROM ids LEFT JOIN readings ON id=k GROUP BY id", false, 0);
    compare(c, "SELECT id,COUNT(*) FROM ids LEFT JOIN readings ON id=k GROUP BY id", false, 0);
    compare(c, "SELECT id,COUNT(*) FROM ids INNER JOIN readings ON id=k GROUP BY id", false, 0);
    compare(c, "SELECT id,COUNT(amount) FROM ids INNER JOIN readings ON id=k GROUP BY id", false, 0);
    /* Every matched build row has NULL in the counted column, while two
     * probe keys have no matches. Only the latter disappear in an inner join. */
    setup(c, "CREATE TABLE absent AS SELECT i%31 AS fk,CAST(NULL AS BIGINT) AS v FROM readings");
    compare(c, "SELECT id,COUNT(v) FROM ids INNER JOIN absent ON id=fk GROUP BY id ORDER BY id", false, 0);
    compare(c, "SELECT id,COUNT(v) FROM ids LEFT JOIN absent ON id=fk GROUP BY id ORDER BY id", false, 0);
    compare(c,
            "SELECT id,COUNT(amount) FROM ids LEFT JOIN readings ON id=k "
            "AND amount>999999 GROUP BY id",
            false, 0);
    duckdb_disconnect(&c);
    duckdb_close(&db);
}

/* Independently enumerate permutations and price them row by row. */
static unsigned order_work(const uint16_t *masks, unsigned n, const unsigned *cost, const uint8_t *order,
                           unsigned width) {
    unsigned work = 0;
    for (unsigned i = 0; i < n; i++)
        for (unsigned j = 0; j < width; j++) {
            work += cost[order[j]];
            if (!(masks[i] & (1u << order[j])))
                break;
        }
    return work;
}
static void plan_costs(void) {
    const unsigned cost[R_TABLES] = {3, 1, 1, 4, 1, 1, 1, 2, 3, 1, 2, 3, 1, 1, 1, 1};
    uint16_t masks[65];
    uint8_t order[R_TABLES];
    for (unsigned trial = 0; trial < 13; trial++) {
        unsigned hits = 0;
        for (unsigned i = 0; i < 65; i++) {
            /* Two correlated conditions and a third which selects
             * different probe keys even at equal marginal rates. */
            masks[i] = (uint16_t)((i * 13 + trial * i * i) % 16);
            if (i % 3)
                masks[i] = (masks[i] & 1) ? (masks[i] | 2) : (masks[i] & ~2u);
            hits += masks[i] == 15;
        }
        CHECK(dc_cost_order(masks, 65, cost, 4, order) == hits);
        unsigned seen = 0;
        for (unsigned j = 0; j < 4; j++) {
            CHECK(order[j] < 4);
            seen |= 1u << order[j];
        }
        CHECK(seen == 15);
        unsigned work = order_work(masks, 65, cost, order, 4);
        for (unsigned p = 0; p < 256; p++) {
            uint8_t other[4];
            unsigned set = 0;
            for (unsigned j = 0; j < 4; j++) {
                other[j] = (uint8_t)((p >> (j * 2)) & 3);
                set |= 1u << other[j];
            }
            if (set == 15)
                CHECK(work <= order_work(masks, 65, cost, other, 4));
        }
    }
    for (unsigned i = 0; i < 65; i++)
        masks[i] = i < 9 ? UINT16_MAX : UINT16_MAX - 2;
    CHECK(dc_cost_order(masks, 65, cost, R_TABLES, order) == 9);
    CHECK(order[0] == 1);
    unsigned seen = 0;
    for (unsigned j = 0; j < R_TABLES; j++) {
        CHECK(order[j] < R_TABLES);
        seen |= 1u << order[j];
    }
    CHECK(seen == UINT16_MAX);
}

int main(void) {
    plan_costs();
    duckdb_database db;
    duckdb_connection c;
    CHECK(!duckdb_open(NULL, &db));
    CHECK(!duckdb_connect(db, &c));
    seek(c);
    prefix_membership(c);
    count_distributions(c);
    filters(c);
    ordered(c);
    intermediate(c);
    pipelines(c);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    parallel_queries();
    printf("Auk relation and filter tests passed (%u assertions)\n", checks);
    return 0;
}
