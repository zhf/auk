#define _POSIX_C_SOURCE 200809L
#include "adapter.h"
#include <signal.h>
#include <unistd.h>

static const char *fault;
static int kill_at, occurrence;
static bool seen;
#define REQUIRE(x)                                                                                     \
    do {                                                                                               \
        if (!(x)) {                                                                                    \
            fprintf(stderr, "failed at %d: %s\n", __LINE__, #x);                                       \
            exit(1);                                                                                   \
        }                                                                                              \
    } while (0)

int teal_storage_fault(const char *point) {
    if (fault && !strcmp(fault, point) && !--occurrence) {
        seen = true;
        if (kill_at)
            kill(getpid(), SIGKILL);
        return 1;
    }
    return 0;
}

static void run(duckdb_connection c, const char *sql) {
    duckdb_result r;
    if (duckdb_query(c, sql, &r)) {
        fprintf(stderr, "failed: %s\n%s\n", sql, duckdb_result_error(&r));
        exit(1);
    }
    duckdb_destroy_result(&r);
}
static int64_t scalar(duckdb_connection c, const char *sql) {
    duckdb_result r;
    REQUIRE(!duckdb_query(c, sql, &r));
    REQUIRE(duckdb_row_count(&r) == 1 && !duckdb_value_is_null(&r, 0, 0));
    int64_t value = duckdb_value_int64(&r, 0, 0);
    duckdb_destroy_result(&r);
    return value;
}

static void init(duckdb_connection c) {
    run(c, "BEGIN");
    run(c, "CREATE TABLE a AS SELECT i, 100::BIGINT AS balance, "
           "CASE WHEN i%3=0 THEN NULL ELSE '台北' END AS label FROM range(8193) r(i)");
    run(c, "CREATE TABLE b AS SELECT 50::BIGINT AS balance");
    run(c, "CREATE MACRO twice(x) AS x+x");
    run(c, "COMMIT");
    run(c, "CHECKPOINT");
}

static void transfer(duckdb_connection c) {
    run(c, "BEGIN");
    run(c, "UPDATE a SET balance=balance-7 WHERE i=8192");
    run(c, "UPDATE b SET balance=balance+7");
}
static int verify(duckdb_connection c) {
    REQUIRE(scalar(c, "SELECT COUNT(*) FROM a") == 8193);
    REQUIRE(scalar(c, "SELECT COUNT(*) FROM a WHERE label='台北'") == 5462);
    REQUIRE(scalar(c, "SELECT COUNT(*) FROM a WHERE balance=100 AND i<8192") == 8192);
    int64_t a = scalar(c, "SELECT balance FROM a WHERE i=8192");
    int64_t b = scalar(c, "SELECT twice(balance) FROM b");
    REQUIRE((a == 100 && b == 100) || (a == 93 && b == 114));
    return a == 93;
}

int main(int argc, char **argv) {
    REQUIRE(argc >= 3);
    const char *op = argv[1], *path = argv[2];
    duckdb_database db = NULL;
    duckdb_config cfg = NULL;
    REQUIRE(!duckdb_create_config(&cfg));
    bool read_only = !strcmp(op, "inspect");
    if (read_only)
        REQUIRE(!duckdb_set_config(cfg, "access_mode", "read_only"));
    duckdb_state status = duckdb_open_ext(path, &db, cfg, NULL);
    duckdb_destroy_config(&cfg);
    if (!strcmp(op, "bad")) {
        REQUIRE(status == DuckDBError && !db);
        return 0;
    }
    REQUIRE(status == DuckDBSuccess);
    duckdb_connection c, reader;
    REQUIRE(!duckdb_connect(db, &c));
    if (!strcmp(op, "init"))
        init(c);
    else if (!strcmp(op, "verify") || read_only) {
        printf("%d\n", verify(c));
        if (read_only)
            REQUIRE(duckdb_query(c, "DELETE FROM a", NULL) == DuckDBError);
    } else if (!strcmp(op, "acknowledged")) {
        transfer(c);
        run(c, "COMMIT");
        kill(getpid(), SIGKILL);
    } else if (!strcmp(op, "transfer")) {
        REQUIRE(!duckdb_connect(db, &reader));
        run(reader, "BEGIN");
        REQUIRE(!verify(reader));
        transfer(c);
        run(c, "COMMIT");
        run(c, "CHECKPOINT");
        REQUIRE(verify(c) && !verify(reader));
        run(reader, "ROLLBACK");
        REQUIRE(verify(reader));
        duckdb_disconnect(&reader);
    } else if (!strcmp(op, "hold")) {
        puts("ready");
        fflush(stdout);
        REQUIRE(getchar() == 'x');
    } else if (!strcmp(op, "append")) {
        run(c, "CREATE TABLE messages(s VARCHAR)");
        duckdb_appender h = NULL;
        REQUIRE(!duckdb_appender_create(c, NULL, "messages", &h));
        for (int i = 0; i < 3; ++i) {
            REQUIRE(!duckdb_append_varchar_length(h, "x\0y", 3));
            REQUIRE(!duckdb_appender_end_row(h));
            REQUIRE(!duckdb_appender_flush(h));
        }
        REQUIRE(!duckdb_appender_destroy(&h));
    } else if (!strcmp(op, "messages")) {
        duckdb_result r;
        REQUIRE(!duckdb_query(c, "SELECT s FROM messages", &r));
        REQUIRE(duckdb_row_count(&r) == 3);
        duckdb_string text = duckdb_value_string_internal(&r, 0, 1);
        REQUIRE(text.size == 3 && !memcmp(text.data, "x\0y", 3));
        duckdb_destroy_result(&r);
    } else {
        REQUIRE(argc == 5);
        transfer(c);
        kill_at = !strcmp(op, "kill");
        occurrence = atoi(argv[4]);
        fault = argv[3];
        duckdb_result r;
        status = duckdb_query(c, "COMMIT", &r);
        REQUIRE(!kill_at && seen && status == DuckDBError);
        REQUIRE(duckdb_result_error_type(&r) == DUCKDB_ERROR_IO);
        duckdb_destroy_result(&r);
        REQUIRE(!verify(c));
        if (!strcmp(fault, "publication_sync"))
            REQUIRE(duckdb_query(c, "UPDATE b SET balance=0", NULL) == DuckDBError);
    }
    duckdb_disconnect(&c);
    duckdb_close(&db);
    return 0;
}
