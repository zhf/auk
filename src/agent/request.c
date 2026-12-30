#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "agent.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static _Thread_local agent *current_call;
agent *ag_current(void) { return current_call; }
bool ag_active(void) { return current_call != NULL; }
size_t ag_limit(size_t n) {
    return current_call && current_call->policy->memory_bytes < n ? current_call->policy->memory_bytes : n;
}

auk_agent_policy auk_agent_defaults(void) {
    return (auk_agent_policy){.root = ".",
                              .memory_bytes = AUK_DEFAULT_QUERY_BYTES,
                              .output_bytes = 4096,
                              .cell_bytes = 256,
                              .preview_rows = 20,
                              .work_units = 50000000,
                              .time_ms = 10000};
}

uint64_t ag_now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return UINT64_MAX;
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

auk_status ag_fail(agent *a, const char *code, const char *message) {
    if (!a->code) {
        a->code = code;
        a->message = message;
    }
    return AUK_INVALID;
}

/* A request owns its counters. Polling is cooperative, including while
 * reading input, producing intermediate rows and merging spill files. */
auk_status ag_poll(agent *a) {
    const auk_agent_policy *p = a->policy;
    if (a->code) return AUK_RESOURCE_LIMIT;
    if (p->cancelled && p->cancelled(p->context)) ag_fail(a, "CANCELLED", "Host cancelled the request");
    else if (a->start == UINT64_MAX || ag_now_ms() - a->start >= p->time_ms)
        ag_fail(a, "TIME_LIMIT", "Deadline reached");
    return a->code ? AUK_RESOURCE_LIMIT : AUK_OK;
}

auk_status ag_event(int kind, const void *stage) {
    agent *a = current_call;
    if (kind == AG_SCAN) a->scans++;
    if (stage == a->last) {
        if (kind == AG_PROBE) a->probes++;
        if (kind == AG_PAIR) a->pairs++;
        if (kind == AG_MATCH) a->matched++;
    }
    if (kind == AG_MATCH || kind == AG_PAIR || kind == AG_PROBE) return AUK_OK;
    if (a->units >= a->policy->work_units) {
        ag_fail(a, "ROW_BUDGET", "Work limit reached. Reduce the input or join cardinality");
        return AUK_RESOURCE_LIMIT;
    }
    return (++a->units % 256) == 0 ? ag_poll(a) : AUK_OK;
}

auk_status ag_scratch(uint64_t bytes) {
    agent *a = current_call;
    if (bytes > a->policy->scratch_bytes - a->scratch) {
        ag_fail(a, "SCRATCH_LIMIT", "Spill write budget exhausted");
        return AUK_RESOURCE_LIMIT;
    }
    a->scratch += bytes;
    return ag_poll(a);
}

/* Registration and every subsequent scan open a direct child of the same
 * directory descriptor. Never follow a symlink or wait on a FIFO. */
FILE *ag_file(const char *name) {
    agent *a = current_call;
    if (!a) return fopen(name, "rb");
    if (ag_poll(a)) return NULL;
    struct stat before;
    if (!strchr(name, '/') && name[0] != '.' && !fstatat(a->dir, name, &before, AT_SYMLINK_NOFOLLOW) &&
        S_ISREG(before.st_mode)) {
        int fd = openat(a->dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd >= 0) {
            struct stat st;
            if (!fstat(fd, &st) && S_ISREG(st.st_mode) && before.st_dev == st.st_dev &&
                before.st_ino == st.st_ino) {
                unsigned k = 0;
                while (k < a->count && strcmp(a->tables[k].src->path, name)) k++;
                if (k == R_TABLES) {
                    close(fd);
                    return NULL;
                }
                table_info *t = a->tables + k;
#ifdef __APPLE__
                struct timespec time = st.st_mtimespec;
#else
                struct timespec time = st.st_mtim;
#endif
                if (k < a->count &&
                    (t->device != (uint64_t)st.st_dev || t->inode != (uint64_t)st.st_ino ||
                     t->bytes != (uint64_t)st.st_size || t->modified != time.tv_sec || t->nanos != time.tv_nsec)) {
                    close(fd);
                    ag_fail(a, "SOURCE_CHANGED", "Source changed after registration. Inspect it again");
                    return NULL;
                }
                t->device = (uint64_t)st.st_dev;
                t->inode = (uint64_t)st.st_ino;
                t->bytes = (uint64_t)st.st_size;
                t->modified = time.tv_sec;
                t->nanos = time.tv_nsec;
                FILE *f = fdopen(fd, "rb");
                if (f) return f;
            }
            close(fd);
        }
    }
    ag_fail(a, "ACCESS_DENIED", "Only regular files directly under the granted root are readable");
    return NULL;
}

static auk_status dispatch(agent *a) {
    const auk_agent_policy *p = a->policy;
    json *j = &a->out;
    TRY(ag_poll(a));
    if (a->request->op == AUK_POLICY) {
        ag_write(j, "{\"version\":1,\"read_only\":true,\"root\":");
        ag_quote(j, p->root);
        if (a->session && a->session->directory) {
            ag_write(j, ",\"session_bytes\":%llu,\"export_bytes\":%llu", (unsigned long long)a->session->max_bytes,
                     (unsigned long long)(a->session->export_root ? a->session->export_bytes : 0));
        }
        ag_write(j,
                 ",\"memory_bytes\":%zu,\"time_ms\":%llu,\"work_units\":%llu,\"scratch_bytes\":%llu,"
                 "\"output_bytes\":%zu,\"preview_rows\":%zu,\"cell_bytes\":%zu}",
                 p->memory_bytes, (unsigned long long)p->time_ms, (unsigned long long)p->work_units,
                 (unsigned long long)p->scratch_bytes, p->output_bytes, p->preview_rows, p->cell_bytes);
        return AUK_OK;
    }
    if (a->request->op == AUK_AGENT_HELP) {
        ag_write(
            j,
            "{\"version\":1,\"commands\":[\"inspect [file] [--offset N]\",\"sql [--plan | --keep-as NAME] "
            "SQL\",\"policy\","
            "\"table NAME --type column=type\",\"export NAME --to FILE\",\"forget NAME\","
            "\"assert SQL [SQL ...]\",\"receipt NAME --to FILE.receipt\",\"verify FILE.receipt\"],"
            "\"inputs\":\"CSV and flat Parquet in the host root. Use --schema table=type,type to override CSV "
            "types.\","
            "\"sql\":\"One read-only DuckDB-subset query. DESCRIBE table or query information_schema.columns and "
            ".tables.\","
            "\"output\":\"Rows are data. Values are strings or null. A shortened cell carries text and "
            "omitted_bytes. "
            "Check truncated, row_count, warnings and errors. Use next_offset for remaining profile columns.\","
            "\"limits\":\"Run auk policy for host limits. A cutoff fails the query. Kept results, declarations and "
            "successful checks can persist in a granted session.\"}");
        return AUK_OK;
    }
    if (a->request->op != AUK_INSPECT && a->request->op != AUK_SQL && a->request->op != AUK_EXPORT &&
        a->request->op != AUK_TABLE && a->request->op != AUK_FORGET && a->request->op != AUK_RECEIPT &&
        a->request->op != AUK_VERIFY && a->request->op != AUK_ASSERT)
        return ag_fail(a, "INVALID_REQUEST", "Unknown command or option");
    a->dir = open(p->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (a->dir < 0) return ag_fail(a, "ACCESS_DENIED", "Cannot open the granted root");
    TRY(ag_session_open(a));
    if (a->request->op == AUK_ASSERT) return ag_assertions(a);
    if (a->request->op == AUK_RECEIPT) return ag_receipt(a);
    if (a->request->op == AUK_VERIFY) return ag_verify(a);
    TRY(auk_catalog_create(&a->cat));
    if (a->request->op == AUK_TABLE) return ag_table(a);
    if (a->request->op == AUK_EXPORT) return ag_export(a);
    if (a->request->op == AUK_FORGET) return ag_forget(a);
    if (a->request->op == AUK_INSPECT) {
        TRY(ag_discover(a));
        return ag_inspect(a);
    }
    return ag_query(a);
}

auk_status auk_agent_run(const auk_agent_policy *p, const auk_agent_request *r, char **output) {
    if (!r) {
        if (output) *output = NULL;
        return AUK_INVALID;
    }
    return auk_agent_run_ex(p, NULL, &(auk_agent_task){.request = *r}, output);
}

auk_agent_session auk_agent_session_defaults(void) {
    return (auk_agent_session){.max_bytes = 256u * 1024u * 1024u, .export_bytes = 256u * 1024u * 1024u};
}
auk_status auk_agent_run_ex(const auk_agent_policy *p, const auk_agent_session *session,
                            const auk_agent_task *task, char **output) {
    const auk_agent_request *r = task ? &task->request : NULL;
    if (!output) return AUK_INVALID;
    *output = NULL;
    if (current_call || !p || !r || !p->root || !auk_valid_text(p->root, strlen(p->root)) ||
        p->output_bytes < 128 || p->output_bytes > 16 * 1024 * 1024 || !p->memory_bytes || !p->time_ms ||
        !p->work_units || !p->cell_bytes || (r->schema_count && !r->schemas) || r->schema_count > R_TABLES)
        return AUK_INVALID;
    agent *a = calloc(1, sizeof(*a));
    if (!a) return AUK_NO_MEMORY;
    a->session = session;
    a->store = a->exports = -1;
    a->task = task;
    a->filter_index = -1;
    a->policy = p;
    a->request = r;
    a->dir = -1;
    a->start = ag_now_ms();
    a->out.data = malloc(p->output_bytes);
    if (!a->out.data) {
        free(a);
        return AUK_NO_MEMORY;
    }
    a->out.cap = p->output_bytes - 1; /* CLI newline */
    current_call = a;
    auk_status rc = dispatch(a);
    if (!rc) rc = ag_poll(a);
    if (!rc && a->out.full) rc = ag_fail(a, "OUTPUT_LIMIT", "Response metadata exceeds the output limit");
    if (!rc) rc = ag_publish(a);
    if (rc) ag_error(a, rc);
    free(a->trace.data);
    ag_session_close(a);
    *output = a->out.data;
    (*output)[a->out.n] = 0;
    auk_catalog_destroy(a->cat);
    if (a->dir >= 0) close(a->dir);
    current_call = NULL;
    free(a);
    return rc;
}

/* Each replay step binds in its own catalog. It inherits the host's
 * descriptors, deadline, cancellation callback and remaining work. */
auk_status ag_child(agent *a, const auk_agent_task *task, int store, bool assertion, const char *expected) {
    agent *c = calloc(1, sizeof(*c));
    if (!c) return AUK_NO_MEMORY;
    c->start = a->start;
    c->policy = a->policy;
    c->session = a->session;
    c->task = task;
    c->request = &task->request;
    c->assertion = assertion;
    c->expected_hash = expected;
    c->dir = openat(a->dir, ".", O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    c->store = store < 0 ? -1 : dup(store);
    c->exports = -1;
    c->filter_index = -1;
    c->units = a->units;
    c->scratch = a->scratch;
    c->out = (json){.data = malloc(c->policy->output_bytes), .cap = c->policy->output_bytes - 1};
    current_call = c;
    auk_status rc = c->dir < 0 || (store >= 0 && c->store < 0) ? AUK_IO
                    : !c->out.data                             ? AUK_NO_MEMORY
                                                               : ag_poll(c);
    if (!rc) rc = auk_catalog_create(&c->cat);
    if (!rc) rc = task->request.op == AUK_TABLE ? ag_table(c) : ag_query(c);
    if (!rc) rc = ag_poll(c);
    if (!rc) rc = ag_publish(c);
    if (!rc && c->trace.data) rc = ag_trace_merge(a, c->trace.data, c->trace.n);
    if (rc && !a->code) {
        if (c->code) ag_fail(a, c->code, c->message);
        else if (c->errors) ag_fail(a, c->problems[0].code, "A statement failed to bind");
        else a->error = c->error;
    }
    a->units = c->units;
    a->scratch = c->scratch;
    a->scans += c->scans;
    a->discovery += c->discovery;
    free(c->trace.data);
    free(c->out.data);
    ag_session_close(c);
    auk_catalog_destroy(c->cat);
    if (c->dir >= 0) close(c->dir);
    current_call = a;
    free(c);
    return rc;
}
