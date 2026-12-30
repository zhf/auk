#ifndef AUK_BRIDGE_H
#define AUK_BRIDGE_H
#include <duckdb.h>
#include "auk_arrow.h"

enum { AUK_BRIDGE_MAX_ARGS = 32, AUK_BRIDGE_OPTIONS = 64, AUK_BRIDGE_MESSAGE = 512 };
typedef enum {
    AUK_BRIDGE_CLOSED,
    AUK_BRIDGE_DATABASE,
    AUK_BRIDGE_CONNECTION,
    AUK_BRIDGE_STATEMENT,
    AUK_BRIDGE_RESULT,
    AUK_BRIDGE_JSON,
    AUK_BRIDGE_STREAM,
    AUK_BRIDGE_BATCH
} auk_bridge_kind;
typedef struct {
    auk_bridge_kind kind;
    union {
        duckdb_database db;
        duckdb_connection conn;
        duckdb_prepared_statement stmt;
        duckdb_result result;
        char *json;
        struct ArrowArrayStream stream;
        struct {
            struct ArrowSchema schema;
            struct ArrowArray array;
        } batch;
    } as;
} auk_bridge_handle;
typedef struct {
    char *name, *value;
    char tag;
} auk_bridge_argument;
typedef struct {
    auk_bridge_handle *parent;
    char *op, *text;
    size_t count;
    auk_bridge_argument args[AUK_BRIDGE_OPTIONS];
    int error;
    char message[AUK_BRIDGE_MESSAGE];
} auk_bridge_request;

/* Request strings are owned, including the copies of application parameters.
 * Workers use only these bytes and retained handles. */
void auk_bridge_clear(auk_bridge_request *);
auk_bridge_handle *auk_bridge_run(auk_bridge_request *);
void auk_bridge_close(auk_bridge_handle *);
void auk_bridge_free(auk_bridge_handle *);
const char *auk_bridge_type(duckdb_result *, idx_t, char *);
#endif
