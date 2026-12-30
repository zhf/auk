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

typedef enum { AUK_INSPECT, AUK_SQL, AUK_POLICY, AUK_AGENT_HELP } auk_agent_op;
typedef struct {
    const char *sql;
    const char *file;            /* Optional single basename for inspection. */
    const char *const *schemas;  /* table=type,type,... */
    size_t schema_count, offset; /* Offset in profile columns. */
    auk_agent_op op;
    bool no_prune, plan;
} auk_agent_request;

auk_agent_policy auk_agent_defaults(void);
/* On success and ordinary errors, *json is owned by the caller (free).
 * NULL is possible on allocation failure or invalid host configuration. */
auk_status auk_agent_run(const auk_agent_policy *, const auk_agent_request *, char **json);

#ifdef __cplusplus
}
#endif
#endif
