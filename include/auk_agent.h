#ifndef AUK_AGENT_H
#define AUK_AGENT_H
#include "auk.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Optional, synchronous, read-only interface. Only the host sets limits.
 * All input strings and the callback state are borrowed for one call.
 * Callbacks must not reenter Auk. */
typedef struct {
    const char *root;
    size_t memory_bytes, output_bytes, cell_bytes, preview_rows;
    uint64_t work_units, time_ms, scratch_bytes;
    bool (*cancelled)(void *);
    void *context;
} auk_agent_policy;

typedef enum {
    AUK_INSPECT,
    AUK_SQL,
    AUK_POLICY,
    AUK_AGENT_HELP,
    AUK_TABLE,
    AUK_EXPORT,
    AUK_FORGET,
    AUK_ASSERT,
    AUK_RECEIPT,
    AUK_VERIFY
} auk_agent_op;
typedef struct {
    const char *sql;
    const char *file;            /* Optional single basename for inspection. */
    const char *const *schemas;  /* table=type,type,... */
    size_t schema_count, offset; /* Offset in profile columns. */
    auk_agent_op op;
    bool no_prune, plan;
} auk_agent_request;

/* The host grants a private session and optional export directory.
 * A NULL directory disables that capability. Existing directories only. */
typedef struct {
    const char *directory, *export_root;
    uint64_t max_bytes, export_bytes;
} auk_agent_session;
typedef struct {
    auk_agent_request request;
    const char *name;        /* SQL keep-as target or table, export or forget name */
    const char *destination; /* Export basename */
    union {
        const char *const *types;      /* column=type for CSV declarations */
        const char *const *assertions; /* AUK_ASSERT SQL strings */
    };
    union {
        size_t type_count;
        size_t assertion_count;
    };
    const char *thousands, *null_token;
} auk_agent_task;

auk_agent_policy auk_agent_defaults(void);
auk_agent_session auk_agent_session_defaults(void);
auk_status auk_agent_run_ex(const auk_agent_policy *, const auk_agent_session *, const auk_agent_task *,
                            char **json);
struct ArrowArrayStream;
/* The stream owns its reader. Release using the Arrow C Stream interface.
 * Keep any host cancellation context alive until the stream is released. */
auk_status auk_agent_stream(const auk_agent_policy *, const auk_agent_session *, const char *name,
                            size_t batch_rows, struct ArrowArrayStream *);
/* On success and ordinary errors, *json is owned by the caller (free).
 * NULL is possible on allocation failure or invalid host configuration. */
auk_status auk_agent_run(const auk_agent_policy *, const auk_agent_request *, char **json);

#ifdef __cplusplus
}
#endif
#endif
