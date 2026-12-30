#ifndef TEAL_BRIDGE_H
#define TEAL_BRIDGE_H
#include <duckdb.h>

enum { TB_MAX_ARGS = 32, TB_MESSAGE = 512 };
typedef enum { TB_CLOSED, TB_DATABASE, TB_CONNECTION, TB_STATEMENT, TB_RESULT } tb_kind;
typedef struct {
    tb_kind kind;
    union {
        duckdb_database db;
        duckdb_connection conn;
        duckdb_prepared_statement stmt;
        duckdb_result result;
    } as;
} tb_handle;
typedef struct {
    char *name, *value;
    char tag;
} tb_argument;
typedef struct {
    tb_handle *parent;
    char *op, *text;
    size_t count;
    tb_argument args[TB_MAX_ARGS];
    int error;
    char message[TB_MESSAGE];
} tb_request;

/* Request strings are owned, including the copies of application parameters.
 * Workers use only these bytes and retained handles. */
void tb_clear(tb_request *);
tb_handle *tb_run(tb_request *);
void tb_close(tb_handle *);
void tb_free(tb_handle *);
const char *tb_type(duckdb_result *, idx_t, char *);
#endif
