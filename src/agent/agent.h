#ifndef AUK_AGENT_INTERNAL_H
#define AUK_AGENT_INTERNAL_H
#include "auk_agent.h"
#include "catalog.h"
#include "lex.h"
#include "digest.h"

enum { AG_SAMPLES = 8, AG_SAMPLE_BYTES = 64, AG_ERRORS = 6, AG_NAMES = 4 };
typedef struct {
    char *data;
    size_t n, cap;
    bool full;
} json;
typedef struct {
    uint64_t nulls;
    unsigned distinct, scale, whole, kinds;
    cell low, high;
    char samples[AG_SAMPLES][AG_SAMPLE_BYTES + 1];
    size_t sizes[AG_SAMPLES];
    bool more, uncertain, range;
} profile;
typedef struct {
    source *src;
    struct ag_reader *reader;
    uint64_t rows, device, inode, bytes;
    int64_t modified, nanos;
    profile cols[AUK_FIELDS];
    bool inferred;
} table_info;
typedef struct {
    const char *code, *hint;
    char table[AUK_NAME];
    tok token;
    char names[AG_NAMES][AUK_NAME];
    unsigned count;
} problem;
typedef struct {
    const auk_agent_policy *policy;
    const auk_agent_session *session;
    const auk_agent_task *task;
    struct ag_writer *writer;
    int store, exports;
    const auk_agent_request *request;
    uint64_t start, units, scratch, discovery, scans, probes, pairs, matched;
    const stage *last;
    profile literals;
    const char *filter_field;
    int filter_index;
    const char *code, *message;
    char file[AUK_NAME + 10];
    auk_catalog *cat;
    table_info tables[R_TABLES];
    int dir;
    unsigned count, errors, available;
    char names[R_TABLES][AUK_NAME];
    problem problems[AG_ERRORS];
    auk_error error;
    json out, trace;
    ag_digest fingerprint;
    char result_hash[65];
    unsigned step, trace_count;
    bool assertion;
    const char *expected_hash;
} agent;
#include "session.h"
enum { AG_TRACE_BYTES = 2 * 1024 * 1024, AG_TRACE_STEPS = 128 };
auk_status ag_trace_start(agent *, const auk_program *);
auk_status ag_trace_finish(agent *);
auk_status ag_trace_merge(agent *, const char *, size_t);
auk_status ag_check_assertion(agent *, auk_output *);
auk_status ag_assertions(agent *);
auk_status ag_receipt(agent *);
auk_status ag_verify(agent *);
auk_status ag_child(agent *, const auk_agent_task *, int, bool, const char *);
auk_status ag_store_assertions(agent *);
const char *ag_inherited(const table_info *);
auk_status ag_get_recipe(agent *, const char *);
void ag_hash_schema(ag_digest *, const auk_schema *);
void ag_hash_row(ag_digest *, const auk_schema *, const cell *, bool);

agent *ag_current(void);
auk_status ag_poll(agent *);
auk_status ag_fail(agent *, const char *, const char *);
auk_status ag_discover(agent *);
auk_status ag_inspect(agent *);
auk_status ag_query(agent *);
void ag_write(json *, const char *, ...);
void ag_string(json *, const char *, size_t);
void ag_quote(json *, const char *);
bool ag_value(json *, dtype, cell, size_t);
void ag_reset(json *, size_t);
void ag_error(agent *, auk_status);
void ag_issue(const char *, tok, const auk_schema *, const auk_schema *, const char *);
auk_status ag_result(agent *, const auk_program *, auk_output *);
#endif
