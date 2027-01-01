#ifndef AUK_EXECUTION_H
#define AUK_EXECUTION_H
#include "catalog.h"
#include "disk_join.h"

/* Per-call state is owned by query.c. A worker receives its own copy and
 * borrows only the read-only inputs and completed subqueries. */
typedef struct {
    const auk_catalog *catalog;
    const auk_program *p;
    const cell *args;
    workspace *work;
    const row_store *shared[R_STAGES];
    const correlation *sets[R_STAGES];
    row_store results[R_STAGES];
    bool ready[R_STAGES];
    auk_error *error;
    bool prune, allow_indexes, streamed, partition;
    correlation seeks[R_STAGES];
    struct context *exists[R_STAGES];
    struct column_sink *sink;
} execution;
/* A direct-mapped set of scalar results belongs to one execution
 * partition. Only a single integer correlation with a fixed-width
 * result qualifies. Never retain references to input or scratch bytes. */
enum { SCALAR_SLOTS = 2048 };
typedef struct {
    int64_t key;
    cell value;
    bool valid;
} scalar_slot;
typedef struct context {
    scalar_slot *memo;
    struct {
        __int128 bound;
        int64_t factor, limit;
        unsigned slot, op;
        bool tried, missing;
    } having;
    execution *x;
    const stage *s;
    const stage_options *opt;
    const join_clause *on;
    const cell *outer;
    struct context *parent;
    cell held[R_NODES + 1];
    uint16_t terms[R_NODES], nterms;
    uint16_t aggregates[R_NODES], nagg;
    bool needed[2 * AUK_FIELDS];
    uint8_t copies, from[AUK_FIELDS], to[AUK_FIELDS];
    bool folded[R_NODES + 1];
    uint16_t list_head[R_NODES + 1], next_test[R_NODES + 1];
    uint16_t live[R_NODES], nlive;
    row_store *out, groups, right, pending;
    const row_store *borrowed;
    input_filter conditions;
    const scan_filter *pushed;
    visitor forward;
    void *consumer;
    const source *indexed;
    correlation lookup;
    scan_filter match;
    const correlation *membership;
    const row_store *members;
    int member_column, probe_column, other;
    bool matched, group_by_build;
    total *last_group;
    uint8_t *right_seen;
    size_t seen_bytes;
    spool *seen_file;
    uint64_t right_id;
    bool grouped, hashed, computed, compact, has_sets;
    uint16_t alias_id[R_NODES + 1];
    group_map map;
    group_view completed;
    int left, width;
    const auk_schema *branch;
    dtype key;
    size_t *heads, *next, mask, hash_bytes;
    auk_disk_lookup *disk;
    spool *payload;
    int64_t keys[128], offsets[128];
    size_t buffered;
    total totals[R_NODES + 1];
    cell fields[R_WIDTH];
    /* Each computed span lives through evaluation of its containing row. */
    char scratch[R_NODES + 1][R_SCRATCH];
} context;

static inline bool range_integer(dtype type) { return type.id == AUK_BIGINT || type.id == AUK_INTEGER; }

auk_status r_run_once(execution *x, unsigned i, context *parent, row_store *out);
auk_status r_materialize(execution *x, unsigned i, const context *groups);
void r_release_held(context *c);
void r_index_rows(correlation *idx, const row_store *s, int col, bool membership, size_t probes);
void r_reset_totals(context *c);
bool r_indexed_chain(const execution *x, int ref, int col);
auk_status r_probe(void *state, const cell *v);
bool r_simple_scalar(const execution *x, unsigned index);
bool r_parallel_scan(context *first, const scan_filter *f);
bool r_release_execution(execution *x);
#endif
