#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "agent.h"
#include "auk_arrow.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define SUFFIX ".aukres"
#define REJECTS "_rejects"
/* The header binds the schema, declarations and counts. The low bit
 * of each checksummed ordinal distinguishes a reject. Both views share
 * a single publication, with independent positional read cursors. */
typedef struct {
    char magic[8], name[AUK_NAME];
    uint64_t rows, rejected;
    auk_schema schema;
    ag_rule rule;
    uint32_t crc;
} header;

typedef struct ag_writer {
    FILE *out;
    uint64_t limit, bytes;
    header h;
    dtype types[AUK_FIELDS];
    int dir;
    char temp[80], dest[256];
    bool exporting, forget, checks;
} writer;

typedef struct ag_reader {
    header h;
    auk_schema schema;
    dtype types[AUK_FIELDS];
    char *trace;
    record_row *row;
    struct read_window *window;
    cell fields[AUK_FIELDS];
    auk_agent_policy policy;
    uint64_t start, position, number, end, selected;
    int fd;
    bool rejects;
} reader;

static const auk_schema rejected = {.count = 5,
                                    .fields = {{"record_number", {AUK_BIGINT, 0, 0}},
                                               {"column_name", {AUK_TEXT, 0, 0}},
                                               {"raw_value", {AUK_TEXT, 0, 0}},
                                               {"reason", {AUK_TEXT, 0, 0}},
                                               {"raw_record", {AUK_TEXT, 0, 0}}}};
static const dtype reject_types[] = {
    {AUK_BIGINT, 0, 0}, {AUK_TEXT, 0, 0}, {AUK_TEXT, 0, 0}, {AUK_TEXT, 0, 0}, {AUK_TEXT, 0, 0}};

bool ag_name(const char *s) {
    if (!s || !sql_letter(*s) || strlen(s) >= AUK_NAME) return false;
    for (; *s; s++)
        if (!sql_part(*s) || (*s >= 'A' && *s <= 'Z')) return false;
    return true;
}
static bool ends(const char *s, const char *tail) {
    size_t n = strlen(s), m = strlen(tail);
    return n >= m && !strcmp(s + n - m, tail);
}
static bool same_directory(int x, int y) {
    struct stat a, b;
    return fstat(x, &a) || fstat(y, &b) || (a.st_dev == b.st_dev && a.st_ino == b.st_ino);
}
static int folder(const char *path) { return open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW); }

auk_status ag_session_open(agent *a) {
    const auk_agent_session *s = a->session;
    const auk_agent_task *t = a->task;
    auk_agent_op op = t->request.op;
    if (!s || !s->directory) {
        if (t->name || op == AUK_EXPORT || op == AUK_TABLE || op == AUK_FORGET || op == AUK_RECEIPT ||
            op == AUK_VERIFY)
            return ag_fail(a, "SESSION_REQUIRED", "The host must grant a private session directory");
        return AUK_OK;
    }
    if ((t->name || op == AUK_TABLE || op == AUK_EXPORT || op == AUK_FORGET || op == AUK_RECEIPT) &&
        !ag_name(t->name))
        return ag_fail(a, "INVALID_NAME", "Use a lowercase identifier of at most 63 bytes");
    if (op == AUK_SQL && t->name && t->request.plan) return ag_fail(a, "INVALID_REQUEST", "Cannot keep a plan");
    a->store = folder(s->directory);
    if (a->store < 0 || same_directory(a->store, a->dir))
        return ag_fail(a, "ACCESS_DENIED", "Grant a separate existing session directory");
    if (op == AUK_EXPORT || op == AUK_RECEIPT || (op == AUK_VERIFY && s->export_root)) {
        a->exports = s->export_root ? folder(s->export_root) : -1;
        if (a->exports < 0 || same_directory(a->exports, a->dir) || same_directory(a->exports, a->store))
            return ag_fail(a, "ACCESS_DENIED", "Grant a separate existing export directory");
    }
    if ((t->name || op == AUK_ASSERT || op == AUK_VERIFY) && op != AUK_EXPORT &&
        flock(a->store, LOCK_EX | LOCK_NB))
        return ag_fail(a, "SESSION_BUSY", "Another process is writing to this session");
    return AUK_OK;
}

void ag_reader_free(struct ag_reader *r) {
    if (!r) return;
    if (r->fd >= 0) close(r->fd);
    free(r->row);
    free(r->window);
    free(r->trace);
    free(r);
}
void ag_session_close(agent *a) {
    writer *w = a->writer;
    if (w) {
        if (w->out) fclose(w->out);
        if (w->temp[0]) unlinkat(w->dir, w->temp, 0);
        free(w);
    }
    for (unsigned k = 0; k < a->count; k++) ag_reader_free(a->tables[k].reader);
    if (a->exports >= 0) close(a->exports);
    if (a->store >= 0) close(a->store);
}

static auk_status quota(agent *a, writer *w) {
    int fd = openat(a->store, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d = fd < 0 ? NULL : fdopendir(fd);
    if (!d) {
        if (fd >= 0) close(fd);
        return AUK_IO;
    }
    w->limit = a->session->max_bytes;
    auk_status rc = AUK_OK;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno) rc = AUK_IO;
            break;
        }
        if (e->d_name[0] == '.' && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))) continue;
        struct stat st;
        if (fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
            rc = AUK_IO;
            break;
        }
        if (S_ISREG(st.st_mode)) {
            uint64_t n = (uint64_t)st.st_size;
            w->limit = n > w->limit ? 0 : w->limit - n;
        }
    }
    closedir(d);
    return rc;
}

static auk_status begin(agent *a, const char *name, bool exporting) {
    writer *w = a->writer = calloc(1, sizeof(*w));
    if (!w) return AUK_NO_MEMORY;
    w->dir = exporting ? a->exports : a->store;
    w->exporting = exporting;
    if (exporting) w->limit = a->session->export_bytes;
    else TRY(quota(a, w));
    strcpy(w->dest, name);
    struct stat st;
    if (!fstatat(w->dir, name, &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT)
        return ag_fail(a, "ALREADY_EXISTS", "Choose an unused name");
    char temp[sizeof(w->temp)];
    for (unsigned i = 0; i < 100; i++) {
        snprintf(temp, sizeof(temp), ".auk-tmp-%ld-%u", (long)getpid(), i);
        int fd = openat(w->dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            return AUK_IO;
        }
        strcpy(w->temp, temp);
        w->out = fdopen(fd, "wb");
        if (!w->out) {
            close(fd);
            return AUK_IO;
        }
        return AUK_OK;
    }
    return AUK_IO;
}

static auk_status reserve(agent *a, uint64_t n) {
    writer *w = a->writer;
    if (n > w->limit - w->bytes)
        return ag_fail(a, w->exporting ? "EXPORT_LIMIT" : "SESSION_LIMIT", "Byte quota exhausted");
    w->bytes += n;
    return AUK_OK;
}
auk_status ag_bytes(agent *a, const void *data, size_t n) {
    TRY(reserve(a, n));
    return !n || fwrite(data, 1, n, a->writer->out) == n ? AUK_OK : AUK_IO;
}
uint64_t ag_position(agent *a) { return a->writer->bytes; }
auk_status ag_begin_export(agent *a, const char *path) {
    if (!path || !*path || *path == '.' || strchr(path, '/') || strlen(path) > 255 ||
        !auk_valid_text(path, strlen(path)))
        return ag_fail(a, "ACCESS_DENIED", "Use a single export filename");
    return begin(a, path, true);
}

auk_status ag_begin_keep(agent *a, const auk_schema *schema, const ag_rule *rule) {
    const char *name = a->task->name;
    if (!r_schema(schema, true))
        return ag_fail(a, "INVALID_SCHEMA", "Alias each result column with a unique name");
    if (ends(name, REJECTS)) return ag_fail(a, "INVALID_NAME", "The _rejects suffix is reserved");
    char path[AUK_NAME + 10];
    snprintf(path, sizeof(path), "%s" SUFFIX, name);
    TRY(begin(a, path, false));
    writer *w = a->writer;
    memcpy(w->h.magic, "AUK_RES2", 8);
    ag_hash_schema(&a->fingerprint, schema);
    strcpy(w->h.name, name);
    w->h.schema = *schema;
    if (rule) w->h.rule = *rule;
    for (unsigned j = 0; j < schema->count; j++) w->types[j] = schema->fields[j].type;
    return ag_bytes(a, &w->h, sizeof(header));
}

auk_status ag_save_row(agent *a, const cell *row, bool reject) {
    writer *w = a->writer;
    header *h = &w->h;
    record_row *r = NULL;
    uint64_t serial = ((h->rows + h->rejected) << 1) | reject;
    TRY(r_encode(row, reject ? reject_types : w->types, reject ? (int)rejected.count : (int)h->schema.count,
                 serial, &r));
    auk_status rc = r->size > a->policy->memory_bytes ? AUK_RESOURCE_LIMIT : reserve(a, r->size);
    if (!rc) rc = r_write(w->out, r);
    if (!rc) ag_hash_row(&a->fingerprint, reject ? &rejected : &h->schema, row, reject);
    free(r);
    if (!rc) {
        if (reject) h->rejected++;
        else h->rows++;
    }
    return rc;
}

static bool fresh(int dir, const ag_rule *rule);
auk_status ag_publish(agent *a) {
    writer *w = a->writer;
    if (!w) return AUK_OK;
    if (w->forget) return unlinkat(w->dir, w->dest, 0) ? AUK_IO : AUK_OK;
    if (!w->exporting && !w->checks) {
        TRY(ag_trace_finish(a));
        uint32_t end[] = {(uint32_t)a->trace.n, auk_crc32((const uint8_t *)a->trace.data, a->trace.n)};
        TRY(ag_bytes(a, a->trace.data, a->trace.n));
        TRY(ag_bytes(a, end, sizeof(end)));
        w->h.crc = auk_crc32((const uint8_t *)&w->h, offsetof(header, crc));
        if (fseek(w->out, 0, SEEK_SET) || fwrite(&w->h, 1, sizeof(header), w->out) != sizeof(header))
            return AUK_IO;
    }
    if (fflush(w->out) || fsync(fileno(w->out))) return AUK_IO;
    int err = fclose(w->out);
    w->out = NULL;
    if (err) return AUK_IO;
    TRY(ag_poll(a));
    if (w->h.rule.path[0] && !fresh(a->dir, &w->h.rule))
        return ag_fail(a, "SOURCE_CHANGED", "Source changed during CSV conversion");
    /* Linking an exclusive temporary file never replaces an existing
     * destination, even if a second exporter raced the initial check. */
    if (linkat(w->dir, w->temp, w->dir, w->dest, 0))
        return errno == EEXIST ? ag_fail(a, "ALREADY_EXISTS", "Destination already exists") : AUK_IO;
    return AUK_OK;
}

static bool fresh(int dir, const ag_rule *rule) {
    struct stat st;
    if (!memchr(rule->path, 0, sizeof(rule->path)) || strchr(rule->path, '/') || rule->path[0] == '.' ||
        fstatat(dir, rule->path, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode))
        return false;
#ifdef __APPLE__
    struct timespec t = st.st_mtimespec;
#else
    struct timespec t = st.st_mtim;
#endif
    return rule->device == (uint64_t)st.st_dev && rule->inode == (uint64_t)st.st_ino &&
           rule->bytes == (uint64_t)st.st_size && rule->modified == t.tv_sec && rule->nanos == t.tv_nsec;
}

static auk_status open_reader(agent *a, const char *name, bool forget, reader **out) {
    reader *r = calloc(1, sizeof(*r));
    if (!r) return AUK_NO_MEMORY;
    *out = r;
    r->fd = -1;
    r->rejects = ends(name, REJECTS);
    size_t len = strlen(name) - (r->rejects ? strlen(REJECTS) : 0);
    char path[AUK_NAME + 10];
    snprintf(path, sizeof(path), "%.*s" SUFFIX, (int)len, name);
    struct stat st;
    if (fstatat(a->store, path, &st, AT_SYMLINK_NOFOLLOW))
        return ag_fail(a, "UNKNOWN_RESULT", "No such kept result");
    if (!S_ISREG(st.st_mode)) return ag_fail(a, "ACCESS_DENIED", "Expected a regular session file");
    r->fd = openat(a->store, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (r->fd < 0 || fstat(r->fd, &st) || !S_ISREG(st.st_mode)) return AUK_IO;
    header *h = &r->h;
    TRY(auk_read_at(r->fd, 0, h, sizeof(*h)));
    bool recorded = !memcmp(h->magic, "AUK_RES2", 8);
    if ((!recorded && memcmp(h->magic, "AUK_RES1", 8)) ||
        h->crc != auk_crc32((const uint8_t *)h, offsetof(header, crc)) || !memchr(h->name, 0, sizeof(h->name)) ||
        strlen(h->name) != len || memcmp(name, h->name, len) || !r_schema(&h->schema, true) ||
        h->rows > INT64_MAX / 2 || h->rejected > INT64_MAX / 2 || (!h->rule.path[0] && h->rejected))
        return AUK_CORRUPT;
    if (r->rejects && !h->rule.path[0]) return ag_fail(a, "UNKNOWN_RESULT", "Result has no reject table");
    if (!forget && h->rule.path[0] && !fresh(a->dir, &h->rule))
        return ag_fail(a, "SOURCE_CHANGED",
                       "CSV changed since declaration. Forget the declaration and apply it again");
    r->schema = r->rejects ? rejected : h->schema;
    for (unsigned i = 0; i < r->schema.count; i++) r->types[i] = r->schema.fields[i].type;
    r->position = sizeof(header);
    r->end = (uint64_t)st.st_size;
    /* A recipe is outside the row stream. Its checksum covers every
     * dependency even when a later query only consumes the first row. */
    if (recorded && !forget) {
        uint32_t footer[2];
        if (r->end < sizeof(header) + sizeof(footer)) return AUK_CORRUPT;
        r->end -= sizeof(footer);
        TRY(auk_read_at(r->fd, r->end, footer, sizeof(footer)));
        size_t bytes = footer[0];
        if (!bytes || bytes > AG_TRACE_BYTES || bytes > r->end - sizeof(header)) return AUK_CORRUPT;
        if (bytes > a->policy->memory_bytes) return AUK_RESOURCE_LIMIT;
        r->end -= bytes;
        r->trace = malloc(bytes + 1);
        if (!r->trace) return AUK_NO_MEMORY;
        TRY(auk_read_at(r->fd, r->end, r->trace, bytes));
        r->trace[bytes] = 0;
        if (r->trace[bytes - 1] != '\n' || !auk_valid_text(r->trace, bytes) ||
            auk_crc32((const uint8_t *)r->trace, bytes) != footer[1])
            return AUK_CORRUPT;
    }
    r->policy = *a->policy;
    r->start = a->start;
    return AUK_OK;
}

auk_status ag_reader_next(struct ag_reader *r, const cell **out) {
    *out = NULL;
    free(r->row);
    r->row = NULL;
    while (r->number < r->h.rows + r->h.rejected) {
        if (ag_active()) TRY(ag_event(AG_WORK, NULL));
        else if (r->number >= r->policy.work_units ||
                 (r->number % 256 == 0 && ((r->policy.cancelled && r->policy.cancelled(r->policy.context)) ||
                                           ag_now_ms() - r->start >= r->policy.time_ms)))
            return AUK_RESOURCE_LIMIT;
        TRY(ag_read_record(r->fd, &r->position, &r->row, r->policy.memory_bytes, &r->window, r->end));
        if ((r->row->serial >> 1) != r->number++) return AUK_CORRUPT;
        if ((r->row->serial & 1) != r->rejects) {
            free(r->row);
            r->row = NULL;
            continue;
        }
        TRY(r_decode(r->row, r->types, (int)r->schema.count, r->fields));
        r->selected++;
        *out = r->fields;
        return AUK_OK;
    }
    if (r->position != r->end || r->selected != (r->rejects ? r->h.rejected : r->h.rows)) return AUK_CORRUPT;
    return AUK_OK;
}

auk_status ag_kept_scan(const source *s, visitor emit, void *ctx) {
    agent *a = ag_current();
    unsigned index = 0;
    while (index < a->count && a->tables[index].src != s) index++;
    if (index == a->count || !a->tables[index].reader) return AUK_INCOMPATIBLE;
    /* Keep a private position for each side of a self-join. */
    reader cursor = *a->tables[index].reader;
    auk_status rc;
    for (;;) {
        const cell *v;
        rc = ag_reader_next(&cursor, &v);
        if (rc || !v) break;
        rc = emit(ctx, v);
        if (rc) break;
    }
    free(cursor.row);
    free(cursor.window);
    return rc;
}
bool ag_overrides(const table_info *t) { return t->reader && t->reader->h.rule.path[0] && !t->reader->rejects; }

void ag_describe_kept(json *out, const table_info *t) {
    const reader *r = t->reader;
    if (!r) return;
    ag_write(out, ",\"kind\":");
    ag_quote(out, r->rejects ? "rejects" : r->h.rule.path[0] ? "declared" : "kept");
    if (r->h.rule.path[0]) {
        ag_write(out, ",\"input\":");
        ag_quote(out, r->h.rule.path);
        ag_write(out, ",\"rejected\":%llu", (unsigned long long)r->h.rejected);
    }
}

static auk_status add_view(agent *a, const char *name, reader *r) {
    if (a->count >= R_TABLES) {
        ag_reader_free(r);
        return AUK_RESOURCE_LIMIT;
    }
    table_info *t = a->tables + a->count++;
    t->reader = r;
    source s = {.kind = R_KEPT, .rows = r->rejects ? r->h.rejected : r->h.rows};
    s.spec.schema = r->schema;
    s.path = strdup(name);
    if (!s.path) return AUK_NO_MEMORY;
    auk_status rc = r_register(a->cat, name, &s);
    if (rc) {
        free(s.path);
        return rc;
    }
    t->src = r_find(a->cat, name);
    if (a->request->op == AUK_INSPECT) return ag_profile(a, t);
    return AUK_OK;
}

static auk_status discover_one(agent *a, const char *file) {
    size_t n = strlen(file) - strlen(SUFFIX);
    if (!n || n >= AUK_NAME) return AUK_CORRUPT;
    char name[AUK_NAME];
    memcpy(name, file, n);
    name[n] = 0;
    if (!ag_name(name)) return AUK_CORRUPT;
    char bad[AUK_NAME + 10];
    snprintf(bad, sizeof(bad), "%s" REJECTS, name);
    const char *only = a->request->file;
    bool main = only ? !strcmp(only, name) : ag_wanted(a->request, name);
    bool rejects = only ? !strcmp(only, bad) : ag_wanted(a->request, bad);
    if (!main && !rejects && !(only && ends(only, ".csv") && strlen(only) == n + 4 && !strncmp(name, only, n)))
        return AUK_OK;
    reader *r = NULL;
    auk_status rc = open_reader(a, name, false, &r);
    if (rc) {
        ag_reader_free(r);
        return rc;
    }
    bool rule = r->h.rule.path[0] != 0;
    if (only && rule && !strcmp(only, r->h.rule.path)) main = true;
    if (main) TRY(add_view(a, name, r));
    else ag_reader_free(r);
    if (rule && rejects) {
        r = NULL;
        rc = open_reader(a, bad, false, &r);
        if (rc) {
            ag_reader_free(r);
            return rc;
        }
        TRY(add_view(a, bad, r));
    }
    return AUK_OK;
}
auk_status ag_discover_kept(agent *a) {
    if (a->store < 0 || a->request->op == AUK_TABLE) return AUK_OK;
    int fd = openat(a->store, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d = fd < 0 ? NULL : fdopendir(fd);
    if (!d) {
        if (fd >= 0) close(fd);
        return AUK_IO;
    }
    auk_status rc = AUK_OK;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno) rc = AUK_IO;
            break;
        }
        if (ends(e->d_name, SUFFIX) && (rc = discover_one(a, e->d_name))) break;
    }
    closedir(d);
    return rc;
}

auk_status ag_read_result(agent *a, const char *name, auk_output **out) {
    reader *r = NULL;
    auk_status rc = open_reader(a, name, false, &r);
    if (!rc) rc = ag_reader_output(r, &r->schema, out);
    if (rc) ag_reader_free(r);
    return rc;
}
auk_status auk_agent_stream(const auk_agent_policy *policy, const auk_agent_session *session, const char *name,
                            size_t batch, struct ArrowArrayStream *stream) {
    if (!policy || !policy->root || !policy->work_units || !policy->time_ms || !policy->memory_bytes || !session ||
        !session->directory || !ag_name(name) || !stream || !batch || batch > 65536)
        return AUK_INVALID;
    agent *a = calloc(1, sizeof(*a));
    if (!a) return AUK_NO_MEMORY;
    a->policy = policy;
    a->session = session;
    a->start = ag_now_ms();
    a->store = folder(session->directory);
    a->dir = folder(policy->root);
    auk_output *out = NULL;
    auk_status rc = a->store < 0 || a->dir < 0 || same_directory(a->store, a->dir) ? AUK_INVALID
                                                                                   : ag_read_result(a, name, &out);
    if (!rc) rc = auk_output_stream(out, batch, stream);
    if (rc) auk_output_destroy(out);
    if (a->store >= 0) close(a->store);
    if (a->dir >= 0) close(a->dir);
    free(a);
    return rc;
}
auk_status ag_forget(agent *a) {
    const char *name = a->task->name;
    if (ends(name, REJECTS)) return ag_fail(a, "INVALID_NAME", "Forget the parent declaration");
    reader *r = NULL;
    auk_status rc = open_reader(a, name, true, &r);
    ag_reader_free(r);
    if (rc) return rc;
    writer *w = a->writer = calloc(1, sizeof(*w));
    if (!w) return AUK_NO_MEMORY;
    w->dir = a->store;
    w->forget = true;
    snprintf(w->dest, sizeof(w->dest), "%s" SUFFIX, name);
    ag_write(&a->out, "{\"version\":1,\"forgotten\":\"%s\"}", name);
    return AUK_OK;
}
const char *ag_inherited(const table_info *t) { return t->reader ? t->reader->trace : NULL; }

/* Recheck the complete stored result when issuing a receipt. This also
 * validates the rejected records of a declaration, even if not selected. */
auk_status ag_get_recipe(agent *a, const char *name) {
    reader *r = NULL;
    auk_status rc = open_reader(a, name, false, &r);
    if (!rc && (!r->trace || r->rejects))
        rc = ag_fail(a, "NO_PROVENANCE", "Choose a named result created with receipt support");
    if (!rc) rc = ag_trace_merge(a, r->trace, strlen(r->trace));
    if (!rc) {
        ag_hash_schema(&a->fingerprint, &r->schema);
        for (uint64_t i = 0; !rc && i < r->h.rows + r->h.rejected; i++) {
            rc = ag_event(AG_WORK, NULL);
            if (!rc) rc = ag_read_record(r->fd, &r->position, &r->row, r->policy.memory_bytes, &r->window, r->end);
            if (!rc && (r->row->serial >> 1) != i) rc = AUK_CORRUPT;
            if (!rc) {
                bool bad = r->row->serial & 1;
                const auk_schema *schema = bad ? &rejected : &r->schema;
                rc = r_decode(r->row, bad ? reject_types : r->types, (int)schema->count, r->fields);
                if (!rc) ag_hash_row(&a->fingerprint, schema, r->fields, bad);
            }
            free(r->row);
            r->row = NULL;
        }
        if (!rc && r->position != r->end) rc = AUK_CORRUPT;
        if (!rc) ag_sha_end(&a->fingerprint, a->result_hash);
    }
    ag_reader_free(r);
    return rc;
}

auk_status ag_store_assertions(agent *a) {
    char key[65], name[92];
    ag_sha(a->trace.data, a->trace.n, key);
    snprintf(name, sizeof(name), "%s.aukcheck", key);
    struct stat st;
    if (!fstatat(a->store, name, &st, AT_SYMLINK_NOFOLLOW)) {
        if (!S_ISREG(st.st_mode)) return AUK_CORRUPT;
        return AUK_OK;
    }
    TRY(begin(a, name, false));
    a->writer->checks = true;
    return ag_bytes(a, a->trace.data, a->trace.n);
}

/* Replay uses a fresh, private directory. Only names created during the
 * replay are removed. Keep the parent session writer lock until cleanup. */
auk_status ag_isolated(agent *a, auk_status (*run)(agent *, int, void *), void *arg) {
    writer usage = {0};
    TRY(quota(a, &usage));
    char name[80];
    int dir = -1;
    for (unsigned i = 0; i < 100; i++) {
        snprintf(name, sizeof(name), ".auk-check-%ld-%u", (long)getpid(), i);
        if (!mkdirat(a->store, name, 0700)) {
            dir = openat(a->store, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (dir < 0) {
                unlinkat(a->store, name, AT_REMOVEDIR);
                return AUK_IO;
            }
            break;
        }
        if (errno != EEXIST) return AUK_IO;
    }
    if (dir < 0) return AUK_IO;
    const auk_agent_session *old = a->session;
    auk_agent_session s = *old;
    s.max_bytes = usage.limit;
    a->session = &s;
    auk_status rc = run(a, dir, arg);
    a->session = old;
    DIR *d = fdopendir(dir);
    if (d) {
        struct dirent *f;
        while ((f = readdir(d)))
            if (ends(f->d_name, SUFFIX) && unlinkat(dir, f->d_name, 0) && !rc) rc = AUK_IO;
        closedir(d);
    } else close(dir);
    if (unlinkat(a->store, name, AT_REMOVEDIR) && !rc) rc = AUK_IO;
    return rc;
}
