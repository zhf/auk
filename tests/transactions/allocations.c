/* Test-only allocator interposition. The engine and adapter are compiled
 * with the three allocation names mapped to the functions below. */
#include "adapter.h"
#undef malloc
#undef calloc
#undef realloc
extern void *malloc(size_t);
extern void *calloc(size_t, size_t);
extern void *realloc(void *, size_t);

static size_t counter, target;
static bool hit;

static bool inject(void) {
    if (target && ++counter == target) {
        hit = true;
        return true;
    }
    return false;
}
void *test_malloc(size_t n) {
    return inject() ? NULL : malloc(n);
}
void *test_calloc(size_t n, size_t width) {
    return inject() ? NULL : calloc(n, width);
}
void *test_realloc(void *p, size_t n) {
    return inject() ? NULL : realloc(p, n);
}
static void require(bool ok) {
    if (!ok) {
        fprintf(stderr, "unexpected state after allocation %zu\n", counter);
        exit(1);
    }
}
static void run(duckdb_connection c, const char *sql) {
    require(!duckdb_query(c, sql, NULL));
}
static int64_t scalar(duckdb_connection c, const char *sql) {
    duckdb_result result;
    require(!duckdb_query(c, sql, &result));
    require(duckdb_row_count(&result) == 1 && !duckdb_value_is_null(&result, 0, 0));
    int64_t n = duckdb_value_int64(&result, 0, 0);
    duckdb_destroy_result(&result);
    return n;
}
static bool statement(duckdb_connection c, const char *sql) {
    duckdb_result result;
    bool ok = duckdb_query(c, sql, &result) == DuckDBSuccess;
    if (!ok)
        require(!duckdb_row_count(&result));
    duckdb_destroy_result(&result);
    return ok;
}
int main(void) {
    size_t i;
    for (i = 1; i < 2000; ++i) {
        duckdb_database db = NULL;
        duckdb_connection a = NULL, b = NULL;
        require(!duckdb_open(NULL, &db));
        require(!duckdb_connect(db, &a));
        require(!duckdb_connect(db, &b));
        run(a, "CREATE TABLE a(i INTEGER,s VARCHAR)");
        run(a, "INSERT INTO a VALUES(1,'first'),(2,'second')");
        run(a, "CREATE TABLE b(i INTEGER)");
        run(a, "INSERT INTO b VALUES(5)");
        run(a, "BEGIN");
        counter = 0;
        hit = false;
        target = i;
        bool ok = statement(a, "UPDATE a SET i=i+1,s='new' RETURNING i,s") &&
                  statement(a, "INSERT INTO b VALUES(6)") && statement(a, "COMMIT");
        target = 0;
        if (!ok && dc_conn(a)->state != DC_IDLE)
            run(a, "ROLLBACK");
        require(scalar(b, "SELECT SUM(i) FROM a") == (ok ? 5 : 3));
        require(scalar(b, "SELECT COUNT(*) FROM a WHERE s='new'") == (ok ? 2 : 0));
        require(scalar(b, "SELECT SUM(i) FROM b") == (ok ? 11 : 5));
        run(a, "DROP TABLE a");
        run(a, "DROP TABLE b");
        require(!dc_conn(a)->db->memory.used);
        duckdb_disconnect(&a);
        duckdb_disconnect(&b);
        duckdb_close(&db);
        if (!hit) {
            require(ok);
            break;
        }
    }
    require(i < 2000 && i > 20);
    printf("Transaction allocation failures passed (%zu positions)\n", i - 1);
    return 0;
}
