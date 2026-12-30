#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "agent.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/* The canonical JSON Lines encoding is also the internal dependency
 * list. Keep only the inputs actually referenced by the bound program. */
static auk_status trace_init(agent *a) {
    if (a->trace.data) return AUK_OK;
    a->trace.cap = a->policy->memory_bytes < AG_TRACE_BYTES ? a->policy->memory_bytes : AG_TRACE_BYTES;
    a->trace.data = malloc(a->trace.cap + 1);
    if (!a->trace.data) return AUK_NO_MEMORY;
    a->trace.data[0] = 0;
    return AUK_OK;
}
static auk_status finish_line(agent *a) {
    if (a->trace.full || a->trace_count == AG_TRACE_STEPS)
        return ag_fail(a, "RECEIPT_LIMIT", "Analysis exceeds the receipt size or step limit");
    a->trace_count++;
    a->trace.data[a->trace.n] = 0;
    return AUK_OK;
}

static const char *find_line(const json *log, const char *text, size_t n) {
    for (const char *p = log->data; p && *p;) {
        const char *end = strchr(p, '\n');
        if (!end) return NULL;
        size_t len = (size_t)(end + 1 - p);
        if (len == n && !memcmp(p, text, n)) return p;
        p = end + 1;
    }
    return NULL;
}

auk_status ag_trace_merge(agent *a, const char *text, size_t n) {
    TRY(trace_init(a));
    json *log = &a->trace;
    while (n) {
        const char *e = memchr(text, '\n', n);
        if (!e || e == text) return AUK_CORRUPT;
        size_t len = (size_t)(e + 1 - text);
        if (!find_line(log, text, len)) {
            if (len > log->cap - log->n) return AUK_RESOURCE_LIMIT;
            memcpy(log->data + log->n, text, len);
            log->n += len;
            TRY(finish_line(a));
        }
        n -= len;
        text += len;
    }
    return AUK_OK;
}

static bool allowed(const char *name, const char *suffix) {
    size_t n = strlen(name), m = strlen(suffix);
    return n > m && n <= 255 && *name != '.' && !strchr(name, '/') && !strcmp(name + n - m, suffix);
}
static auk_status input_hash(agent *a, const char *path, char hex[65]) {
    if (!allowed(path, ".csv") && !allowed(path, ".parquet"))
        return ag_fail(a, "ACCESS_DENIED", "A receipt may only reference direct CSV or Parquet inputs");
    FILE *f = ag_file(path);
    if (!f) return AUK_IO;
    ag_digest hash;
    ag_sha_init(&hash);
    auk_status rc = AUK_OK;
    for (;;) {
        uint8_t data[65536];
        size_t n = fread(data, 1, sizeof(data), f);
        if (n) ag_sha_add(&hash, data, n);
        if (n < sizeof(data)) {
            if (ferror(f)) rc = AUK_IO;
            break;
        }
        if ((rc = ag_poll(a))) break;
    }
    if (fclose(f) && !rc) rc = AUK_IO;
    if (!rc) ag_sha_end(&hash, hex);
    return rc;
}

/* Canonical ordered rows, independent of native pointer layouts, CRCs
 * and padding. Names are NUL-terminated and all spans have byte lengths.
 * The row tag separates conversion rejects from the accepted records. */
void ag_hash_schema(ag_digest *h, const auk_schema *s) {
    ag_sha_init(h);
    ag_sha_add(h, "AUK_ROWS1", 9);
    uint8_t count = (uint8_t)s->count;
    ag_sha_add(h, &count, 1);
    for (unsigned j = 0; j < s->count; j++) {
        const auk_field *f = s->fields + j;
        uint8_t meta[] = {f->type.id, f->type.precision, f->type.scale};
        ag_sha_add(h, f->name, strlen(f->name) + 1);
        ag_sha_add(h, meta, sizeof(meta));
    }
}

static size_t varint(uint8_t *dst, uint64_t x) {
    size_t n = 0;
    while (x >= 128) {
        dst[n++] = (uint8_t)(x | 128);
        x >>= 7;
    }
    dst[n++] = (uint8_t)x;
    return n;
}
void ag_hash_row(ag_digest *h, const auk_schema *s, const cell *row, bool reject) {
    uint8_t buf[1 + (AUK_FIELDS + 7) / 8 + 10 * AUK_FIELDS];
    size_t used = 1 + (s->count + 7) / 8;
    memset(buf, 0, used);
    buf[0] = reject;
    for (unsigned i = 0; i < s->count; i++)
        if (row[i].is_null) buf[1 + i / 8] |= (uint8_t)(1u << (i % 8));
    for (unsigned i = 0; i < s->count; i++) {
        if (row[i].is_null) continue;
        dtype type = s->fields[i].type;
        if (r_span(type)) {
            used += varint(buf + used, row[i].length);
            ag_sha_add(h, buf, used);
            used = 0;
            ag_sha_add(h, row[i].as.text, row[i].length);
        } else if (r_real(type)) {
            uint64_t bits;
            memcpy(&bits, &row[i].as.real, 8);
            for (unsigned k = 0; k < 8; k++) buf[used++] = (uint8_t)(bits >> (8 * k));
        } else {
            uint64_t x = (uint64_t)row[i].as.i;
            used += varint(buf + used, (x << 1) ^ (0 - (x >> 63)));
        }
    }
    ag_sha_add(h, buf, used);
}

static auk_status add_source(agent *a, const source *src) {
    if (src->kind == R_KEPT) {
        const char *trace = ag_inherited(a->tables + (src - a->cat->entries));
        if (!trace) return ag_fail(a, "NO_PROVENANCE", "Recreate the dependency with receipt support");
        TRY(ag_trace_merge(a, trace, strlen(trace)));
    } else if (src->kind == R_CSV || src->kind == R_PARQUET) {
        char hex[65];
        TRY(input_hash(a, src->path, hex));
        char storage[640];
        json line = {storage, 0, sizeof(storage) - 1, false};
        ag_write(&line, "[\"input\",");
        ag_quote(&line, src->path);
        ag_write(&line, ",\"%s\"]\n", hex);
        if (line.full) return AUK_RESOURCE_LIMIT;
        TRY(ag_trace_merge(a, line.data, line.n));
    } else return ag_fail(a, "NO_PROVENANCE", "Use a file or kept table for reproducible analysis");
    return AUK_OK;
}
auk_status ag_trace_start(agent *a, const auk_program *p) {
    TRY(trace_init(a));
    unsigned n = p ? p->tables : 1;
    for (unsigned i = 0; i < n; i++) {
        source *src = p ? r_find(a->cat, p->refs[i].name) : a->tables[0].src;
        if (!src) return AUK_INCOMPATIBLE;
        if (src->kind == R_META) {
            for (unsigned k = 0; k < a->count; k++) TRY(add_source(a, a->tables[k].src));
        } else TRY(add_source(a, src));
    }
    return AUK_OK;
}

static void arg(json *j, const char *s) {
    ag_write(j, ",");
    ag_quote(j, s ? s : "");
}
auk_status ag_trace_finish(agent *a) {
    const auk_agent_task *t = a->task;
    bool table = t->request.op == AUK_TABLE;
    json *j = &a->trace;
    if (!a->assertion) {
        ag_sha_end(&a->fingerprint, a->result_hash);
        if (a->expected_hash && strcmp(a->result_hash, a->expected_hash))
            return ag_fail(a, "RESULT_CHANGED", "Ordered values or result schema differ from the receipt");
    }
    ag_write(j, "[\"%s\"", a->assertion ? "assert" : table ? "table" : "sql");
    arg(j, t->name);
    arg(j, a->result_hash);
    arg(j, t->request.no_prune ? "1" : "0");
    if (table) {
        arg(j, t->thousands);
        arg(j, t->null_token);
        for (size_t k = 0; k < t->type_count; k++) arg(j, t->types[k]);
    } else {
        arg(j, t->request.sql);
        for (size_t k = 0; k < t->request.schema_count; k++) arg(j, t->request.schemas[k]);
    }
    ag_write(j, "]\n");
    return finish_line(a);
}

auk_status ag_check_assertion(agent *a, auk_output *out) {
    const auk_schema *s = auk_output_schema(out);
    const cell *row = NULL;
    if (s->count != 1 || s->fields[0].type.id != AUK_BOOLEAN)
        return ag_fail(a, "ASSERT_SHAPE", "Expected one BOOLEAN column");
    TRY(auk_output_next(out, &row));
    if (!row) return ag_fail(a, "ASSERT_SHAPE", "Assertion returned no rows");
    cell result = *row;
    TRY(auk_output_next(out, &row));
    if (row) return ag_fail(a, "ASSERT_SHAPE", "Assertion returned more than one row");
    if (result.is_null) return ag_fail(a, "ASSERT_NULL", "Assertion returned NULL");
    if (!result.as.i) return ag_fail(a, "ASSERT_FALSE", "Assertion returned false");
    return a->store >= 0 ? ag_trace_finish(a) : AUK_OK;
}

auk_status ag_assertions(agent *a) {
    const auk_agent_task *t = a->task;
    if (!t->assertion_count || t->assertion_count > 32 || !t->assertions)
        return ag_fail(a, "INVALID_REQUEST", "Supply one to 32 assertion queries");
    for (unsigned i = 0; i < t->assertion_count; i++) {
        auk_agent_task q = {.request = t->request};
        q.request.op = AUK_SQL;
        q.request.sql = t->assertions[i];
        a->step = i + 1;
        TRY(ag_child(a, &q, a->store, true, NULL));
    }
    a->step = 0;
    if (a->store >= 0 && (strstr(a->trace.data, "[\"input\",") || strstr(a->trace.data, "[\"sql\",") ||
                          strstr(a->trace.data, "[\"table\",")))
        TRY(ag_store_assertions(a));
    ag_write(&a->out, "{\"version\":1,\"assertions\":%zu,\"passed\":true,\"scanned_rows\":%llu}",
             t->assertion_count, (unsigned long long)a->scans);
    return AUK_OK;
}

/* A receipt is a bounded sequence of JSON string arrays. Decode only the
 * canonical escapes emitted by ag_string. No SQL is inferred from a file
 * name and the only executable records are sql, table and assert. */
enum { LINE_FIELDS = AUK_FIELDS + 6 };
typedef struct {
    char *v[LINE_FIELDS];
    unsigned n;
} line;
static int digit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static bool unpack(char *s, line *l) {
    l->n = 0;
    if (*s++ != '[') return false;
    for (;;) {
        if (l->n == LINE_FIELDS || *s++ != '"') return false;
        char *to = s;
        l->v[l->n++] = to;
        while (*s != '"') {
            if ((unsigned char)*s < 32) return false;
            if (*s == '\\') {
                s++;
                if (*s == 'u') {
                    if (s[1] != '0' || s[2] != '0' || digit(s[3]) < 0 || digit(s[4]) < 0) return false;
                    int ch = digit(s[3]) * 16 + digit(s[4]);
                    if (!ch || ch >= 32) return false;
                    *to++ = (char)ch;
                    s += 5;
                    continue;
                }
                if (*s != '"' && *s != '\\') return false;
            }
            *to++ = *s++;
        }
        s++;
        *to = 0;
        if (*s == ']') return !s[1];
        if (*s++ != ',') return false;
    }
}
static bool hex_digest(const char *s) {
    if (strlen(s) != 64) return false;
    for (unsigned i = 0; i < 64; i++)
        if (digit(s[i]) < 0) return false;
    return true;
}
static auk_status read_text(agent *a, int dir, const char *name, char **text) {
    struct stat st;
    if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode))
        return ag_fail(a, "ACCESS_DENIED", "Expected a regular receipt file in the granted directory");
    int fd = openat(dir, name, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return AUK_IO;
    auk_status rc = AUK_OK;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) rc = AUK_IO;
    else if (st.st_size <= 0 || st.st_size > AG_TRACE_BYTES + 512 ||
             (uint64_t)st.st_size > a->policy->memory_bytes)
        rc = AUK_RESOURCE_LIMIT;
    else {
        size_t n = (size_t)st.st_size;
        *text = malloc(n + 1);
        if (!*text) rc = AUK_NO_MEMORY;
        else {
            rc = auk_read_at(fd, 0, *text, n);
            (*text)[n] = 0;
            if (!rc && (!auk_valid_text(*text, n) || (*text)[n - 1] != '\n')) rc = AUK_CORRUPT;
        }
    }
    close(fd);
    return rc;
}

/* A batch of successful assertions belongs to this result only if its
 * complete dependency set is a subset of the recorded analysis. Insert
 * the checks immediately after those dependencies. */
static auk_status attach(agent *a, const char *name, char *text) {
    char hex[65];
    ag_sha(text, strlen(text), hex);
    if (strncmp(name, hex, 64)) return AUK_CORRUPT;
    json *log = &a->trace;
    size_t after = 0;
    for (char *p = text; *p;) {
        char *end = strchr(p, '\n');
        size_t n = (size_t)(end - p) + 1;
        if (strncmp(p, "[\"assert\",", 10)) {
            const char *found = find_line(log, p, n);
            if (!found) return AUK_OK;
            size_t pos = (size_t)(found - log->data) + n;
            if (pos > after) after = pos;
        }
        p = end + 1;
    }
    if (!after) return AUK_OK;
    for (char *p = text; *p;) {
        char *end = strchr(p, '\n');
        size_t n = (size_t)(end - p) + 1;
        if (!strncmp(p, "[\"assert\",", 10) && !find_line(log, p, n)) {
            if (n > log->cap - log->n) return AUK_RESOURCE_LIMIT;
            memmove(log->data + after + n, log->data + after, log->n - after + 1);
            memcpy(log->data + after, p, n);
            after += n;
            log->n += n;
            TRY(finish_line(a));
        }
        p = end + 1;
    }
    return AUK_OK;
}
static auk_status include_checks(agent *a) {
    int fd = openat(a->store, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d = fd < 0 ? NULL : fdopendir(fd);
    if (!d) {
        if (fd >= 0) close(fd);
        return AUK_IO;
    }
    auk_status rc = AUK_OK;
    while (!rc) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno) rc = AUK_IO;
            break;
        }
        const char *name = e->d_name;
        if (strlen(name) != 64 + strlen(".aukcheck") || strcmp(name + 64, ".aukcheck")) continue;
        char *text = NULL;
        rc = ag_poll(a);
        if (!rc) rc = read_text(a, a->store, name, &text);
        if (!rc) rc = attach(a, name, text);
        free(text);
    }
    closedir(d);
    return rc;
}

typedef struct {
    char names[AG_TRACE_STEPS][AUK_NAME + 10];
    unsigned statements, assertions, inputs, used;
    const char *last, *hash;
} summary;
static bool unique(summary *s, const char *name) {
    if (s->used >= AG_TRACE_STEPS || strlen(name) >= sizeof(s->names[0])) return false;
    for (unsigned i = 0; i < s->used; i++)
        if (!strcasecmp(s->names[i], name)) return false;
    strcpy(s->names[s->used++], name);
    return true;
}
static auk_status step(agent *a, line *l, summary *s, int store) {
    if (l->n < 3) return AUK_CORRUPT;
    char **v = l->v;
    if (!strcmp(v[0], "input")) {
        if (l->n != 3 || !hex_digest(v[2]) || !unique(s, v[1])) return AUK_CORRUPT;
        s->inputs++;
        if (store >= 0) {
            char hash[65];
            TRY(input_hash(a, v[1], hash));
            if (strcmp(hash, v[2]))
                return ag_fail(a, "INPUT_CHANGED", "Source file contents differ from the receipt");
        }
        return AUK_OK;
    }
    bool table = !strcmp(v[0], "table"), check = !strcmp(v[0], "assert");
    if ((!table && !check && strcmp(v[0], "sql")) || l->n < 5 || (strcmp(v[3], "0") && strcmp(v[3], "1")))
        return AUK_CORRUPT;
    auk_agent_task task = {.request = {.op = table ? AUK_TABLE : AUK_SQL, .no_prune = *v[3] == '1'}};
    if (check) {
        if (*v[1] || *v[2]) return AUK_CORRUPT;
        ++s->assertions;
    } else {
        if (!ag_name(v[1]) || !hex_digest(v[2])) return AUK_CORRUPT;
        if (!unique(s, v[1]))
            return ag_fail(a, "RECEIPT_CONFLICT", "Two versions of a named dependency were used");
        task.name = s->last = v[1];
        s->hash = v[2];
        s->statements++;
    }
    if (table) {
        if (l->n < 7) return AUK_CORRUPT;
        task.thousands = *v[4] ? v[4] : NULL;
        task.null_token = *v[5] ? v[5] : NULL;
        task.types = (const char *const *)(v + 6);
        task.type_count = l->n - 6;
    } else {
        if (l->n > 5 + R_TABLES || !*v[4]) return AUK_CORRUPT;
        task.request.sql = v[4];
        task.request.schemas = (const char *const *)(v + 5);
        task.request.schema_count = l->n - 5;
    }
    return store < 0 ? AUK_OK : ag_child(a, &task, store, check, check ? NULL : v[2]);
}
static auk_status walk(agent *a, char *text, const char *target, summary *s, int store) {
    unsigned steps = 0;
    while (*text) {
        if (++steps > AG_TRACE_STEPS) return AUK_RESOURCE_LIMIT;
        char *end = strchr(text, '\n');
        if (!end) return AUK_CORRUPT;
        *end = 0;
        line l;
        if (!unpack(text, &l)) return AUK_CORRUPT;
        a->step = steps;
        TRY(step(a, &l, s, store));
        text = end + 1;
    }
    a->step = 0;
    if (!s->last || strcmp(s->last, target)) return AUK_CORRUPT;
    return AUK_OK;
}
static void report(agent *a, const summary *s, bool verified) {
    ag_write(&a->out,
             "{\"version\":1,\"result\":\"%s\",\"statements\":%u,\"assertions\":%u,\"inputs\":%u,"
             "\"result_sha256\":\"%s\",",
             s->last, s->statements, s->assertions, s->inputs, s->hash);
    if (verified) ag_write(&a->out, "\"verified\":true}");
    else {
        ag_write(&a->out, "\"receipt\":");
        ag_quote(&a->out, a->task->destination);
        ag_write(&a->out, "}");
    }
}

auk_status ag_receipt(agent *a) {
    const char *dest = a->task->destination;
    if (!dest || !allowed(dest, ".receipt")) return ag_fail(a, "INVALID_REQUEST", "Choose a .receipt basename");
    TRY(ag_get_recipe(a, a->task->name));
    TRY(include_checks(a));
    summary s = {0};
    char *copy = strdup(a->trace.data);
    if (!copy) return AUK_NO_MEMORY;
    auk_status rc = walk(a, copy, a->task->name, &s, -1);
    if (!rc && strcmp(a->result_hash, s.hash)) rc = AUK_CORRUPT;
    if (!rc) {
        char hex[65], head[256];
        ag_sha(a->trace.data, a->trace.n, hex);
        int n =
            snprintf(head, sizeof(head), "[\"auk-receipt-1\",\"%s\",\"%s\",\"%s\"]\n", AUK_VERSION, s.last, hex);
        rc = n < 0 || (size_t)n >= sizeof(head) ? AUK_RESOURCE_LIMIT : ag_begin_export(a, dest);
        if (!rc) rc = ag_bytes(a, head, (size_t)n);
        if (!rc) rc = ag_bytes(a, a->trace.data, a->trace.n);
        if (!rc) report(a, &s, false);
    }
    free(copy);
    return rc;
}

typedef struct {
    char *body;
    const char *target, *digest;
} replay;
static auk_status replay_file(agent *a, int dir, void *arg) {
    replay *r = arg;
    summary s = {0};
    TRY(walk(a, r->body, r->target, &s, dir));
    if (!a->trace.data) return AUK_CORRUPT;
    char hex[65];
    ag_sha(a->trace.data, a->trace.n, hex);
    if (strcmp(hex, r->digest))
        return ag_fail(a, "REPLAY_MISMATCH", "Executed dependencies differ from the receipt");
    report(a, &s, true);
    return AUK_OK;
}

static auk_status verify_file(agent *a, char *file) {
    char *body = strchr(file, '\n');
    if (!body) return AUK_CORRUPT;
    *body++ = 0;
    line l;
    if (!unpack(file, &l) || l.n != 4 || strcmp(l.v[0], "auk-receipt-1") || !ag_name(l.v[2]) ||
        !hex_digest(l.v[3]))
        return AUK_CORRUPT;
    if (strcmp(l.v[1], AUK_VERSION))
        return ag_fail(a, "VERSION_MISMATCH", "Receipt needs a different Auk version");
    char hex[65];
    ag_sha(body, strlen(body), hex);
    if (strcmp(hex, l.v[3])) return ag_fail(a, "RECEIPT_CHANGED", "Receipt data does not match its SHA-256");
    replay r = {body, l.v[2], l.v[3]};
    return ag_isolated(a, replay_file, &r);
}
auk_status ag_verify(agent *a) {
    const char *name = a->task->destination;
    if (!name || !allowed(name, ".receipt")) return ag_fail(a, "ACCESS_DENIED", "Choose a .receipt basename");
    char *text = NULL;
    auk_status rc = read_text(a, a->exports >= 0 ? a->exports : a->dir, name, &text);
    if (!rc) rc = verify_file(a, text);
    free(text);
    return rc;
}
