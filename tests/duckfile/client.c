/* Exercise public catalog registration and the optional C adapter without
 * linking DuckDB. The parent tests the file lock from another process. */
#include "auk_catalog.h"
#include "duckdb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(cond) do { if (!(cond)) { fprintf(stderr, "duckfile client line %d: %s\n", __LINE__, #cond); exit(1); } } while (0)

static int64_t scalar(duckdb_connection c, const char *sql) {
    duckdb_result rows;
    if (duckdb_query(c, sql, &rows)) {
        fprintf(stderr, "%s: %s\n", sql, duckdb_result_error(&rows));
        exit(1);
    }
    REQUIRE(duckdb_row_count(&rows) == 1 && !duckdb_value_is_null(&rows, 0, 0));
    int64_t value = duckdb_value_int64(&rows, 0, 0);
    duckdb_destroy_result(&rows);
    return value;
}

int main(int argc, char **argv) {
    REQUIRE(argc == 2);
    const char *path = argv[1];
    auk_catalog *first, *second;
    REQUIRE(!auk_catalog_create(&first));
    REQUIRE(!auk_catalog_create(&second));
    REQUIRE(!auk_catalog_attach_duckdb(first, path, "d", NULL));
    REQUIRE(!auk_catalog_attach_duckdb(second, path, NULL, NULL));
    REQUIRE(auk_catalog_schema(first, "d.events")->count == 5);
    REQUIRE(auk_catalog_schema(second, "stores")->count == 2);
    auk_catalog_destroy(second);
    puts("locked");
    fflush(stdout);
    REQUIRE(getchar() == 'x');
    auk_catalog_destroy(first);

    duckdb_config config = NULL;
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    REQUIRE(!duckdb_create_config(&config));
    REQUIRE(!duckdb_set_config(config, "access_mode", "READ_WRITE"));
    REQUIRE(duckdb_open_ext(path, &db, config, NULL) == DuckDBError && !db);
    REQUIRE(!duckdb_set_config(config, "access_mode", "READ_ONLY"));
    REQUIRE(!duckdb_open_ext(path, &db, config, NULL));
    duckdb_destroy_config(&config);
    REQUIRE(!duckdb_connect(db, &c));
    REQUIRE(scalar(c, "SELECT SUM(amount) FROM events WHERE event_id>=3 AND event_id<7") == 117);
    REQUIRE(duckdb_query(c, "CREATE TABLE bad(i INTEGER)", NULL) == DuckDBError);
    REQUIRE(duckdb_query(c, "UPDATE events SET amount=0", NULL) == DuckDBError);
    REQUIRE(duckdb_query(c, "DROP TABLE events", NULL) == DuckDBError);
    duckdb_disconnect(&c);
    duckdb_close(&db);

    REQUIRE(!duckdb_open(NULL, &db));
    REQUIRE(!duckdb_connect(db, &c));
    char sql[4096];
    REQUIRE(snprintf(sql, sizeof(sql), "ATTACH '%s' AS sales (READ_ONLY)", path) < (int)sizeof(sql));
    REQUIRE(!duckdb_query(c, sql, NULL));
    REQUIRE(duckdb_query(c, sql, NULL) == DuckDBError);
    REQUIRE(scalar(c, "SELECT SUM(amount) FROM sales.events e JOIN sales.stores s ON e.city=s.city") == 124);
    REQUIRE(duckdb_query(c, "DELETE FROM sales.events", NULL) == DuckDBError);
    REQUIRE(duckdb_query(c, "DROP TABLE \"sales.events\"", NULL) == DuckDBError);
    REQUIRE(duckdb_query(c, "ATTACH 'missing.duckdb' AS bad (READ_WRITE)", NULL) == DuckDBError);
    REQUIRE(!duckdb_query(c, "CREATE TABLE local AS SELECT * FROM sales.events", NULL));
    REQUIRE(scalar(c, "SELECT COUNT(*) FROM local") == 8);
    REQUIRE(scalar(c, "SELECT COUNT(*) FROM sales.events") == 8);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    puts("ok");
    return 0;
}
