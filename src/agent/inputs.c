#define _POSIX_C_SOURCE 200809L
#include "agent.h"
#include "integer.h"
#include <dirent.h>
#include <errno.h>
#include <unistd.h>

enum { WHOLE = 1, FIXED = 2, DAY = 4, STAMP = 8, BOOL = 16, STRING = 32 };

/* Preserve the original string when inference would normalize a code,
 * exceed the CSV coefficient range or mix incompatible representations. */
static unsigned classify(profile *p, cell x) {
    const char *s = x.as.text;
    size_t n = x.length;
    int64_t v;
    if (!n) return STRING;
    if (n == 10 && s[4] == '-' && !auk_parse_temporal(AUK_DATE, s, n, &v)) return DAY;
    if (n >= 19 && s[4] == '-' && !auk_parse_temporal(AUK_TIMESTAMP, s, n, &v)) return STAMP;
    if ((n == 4 && !strncasecmp(s, "true", 4)) || (n == 5 && !strncasecmp(s, "false", 5))) return BOOL;
    size_t begin = s[0] == '-', i = begin;
    while (i < n && sql_digit(s[i])) i++;
    if (i == begin) return STRING;
    if (i - begin > 1 && s[begin] == '0') {
        p->uncertain = true;
        return STRING;
    }
    if (i - begin > p->whole) p->whole = (unsigned)(i - begin);
    if (i == n) {
        if (auk_parse_i64(s, n, &v)) return WHOLE;
        p->uncertain = true;
    } else if (s[i] == '.' && ++i < n) {
        size_t decimal = i;
        while (i < n && sql_digit(s[i])) i++;
        if (i == n) {
            if (i - decimal > p->scale) p->scale = (unsigned)(i - decimal);
            return FIXED;
        }
    }
    if (n >= 3 && (memchr(s, '/', n) || memchr(s, '-', n) || memchr(s, ',', n))) p->uncertain = true;
    return STRING;
}

static auk_status infer_row(void *ctx, const cell *row) {
    table_info *t = ctx;
    TRY(ag_event(AG_WORK, NULL));
    ag_current()->discovery++;
    t->rows++;
    for (unsigned i = 0; i < t->src->spec.schema.count; i++)
        if (!row[i].is_null) t->cols[i].kinds |= classify(t->cols + i, row[i]);
    return AUK_OK;
}

static dtype inferred(profile *p) {
    switch (p->kinds) {
    case WHOLE: return KIND(AUK_BIGINT);
    case DAY: return KIND(AUK_DATE);
    case STAMP: return KIND(AUK_TIMESTAMP);
    case BOOL: return KIND(AUK_BOOLEAN);
    case FIXED:
    case WHOLE | FIXED:
        if (p->whole + p->scale <= 18) return (dtype){AUK_DECIMAL, p->whole + p->scale, p->scale};
        break;
    case STRING: return KIND(AUK_TEXT);
    }
    p->uncertain = true;
    return KIND(AUK_TEXT);
}

static void sample(profile *p, cell value) {
    if (p->more || value.is_null) return;
    if (value.length > AG_SAMPLE_BYTES) {
        p->more = true;
        return;
    }
    unsigned j = 0;
    while (j < p->distinct && (p->sizes[j] != value.length || memcmp(p->samples[j], value.as.text, value.length)))
        j++;
    if (j == p->distinct) {
        if (j == AG_SAMPLES) {
            p->more = true;
            return;
        }
        memcpy(p->samples[j], value.as.text, value.length);
        p->sizes[j] = value.length;
        p->distinct++;
    }
}

void ag_samples(const void *stage, const cell *row) {
    agent *a = ag_current();
    if (a->last == stage && a->filter_index >= 0 && !a->matched) sample(&a->literals, row[a->filter_index]);
}

static auk_status profile_row(void *ctx, const cell *row) {
    table_info *t = ctx;
    TRY(ag_event(AG_WORK, NULL));
    ag_current()->discovery++;
    t->rows++;
    for (unsigned i = 0; i < t->src->spec.schema.count; i++) {
        profile *p = t->cols + i;
        dtype type = t->src->spec.schema.fields[i].type;
        cell x = row[i];
        if (x.is_null) {
            p->nulls++;
            continue;
        }
        if (!r_span(type)) {
            if (!p->range || r_compare(x, p->low, type) < 0) p->low = x;
            if (!p->range || r_compare(x, p->high, type) > 0) p->high = x;
            p->range = true;
        }
        if (p->more) continue;
        char text[R_SCRATCH];
        cell value = x;
        if (type.id != AUK_TEXT) TRY(r_cast(x, type, KIND(AUK_TEXT), &value, text, true));
        sample(p, value);
    }
    return AUK_OK;
}

bool ag_wanted(const auk_agent_request *r, const char *table) {
    if (r->op == AUK_INSPECT) return true;
    const char *p = r->sql, *end = p + strlen(p);
    while (p < end) {
        tok t;
        p = sql_token(&t, p, end, AUK_DUCKDB_2, true, false);
        if (word(t, "information_schema")) return true;
        if ((t.kind == ID || t.kind == QID) && t.n == strlen(table) && !strncasecmp(t.p, table, t.n)) return true;
        if (t.kind == QID && memchr(t.p, '"', t.n)) return true;
    }
    return false;
}

static bool supported(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot && dot != name && (!strcmp(dot, ".csv") || !strcmp(dot, ".parquet"));
}

static auk_status register_file(agent *a, const char *path, unsigned *used) {
    char name[AUK_NAME];
    size_t len = (size_t)(strrchr(path, '.') - path);
    memcpy(name, path, len);
    name[len] = 0;
    const char *schema = NULL;
    bool csv = !strcmp(path + len, ".csv");
    for (size_t k = 0; k < a->request->schema_count; k++) {
        const char *s = a->request->schemas[k];
        if (s && !strncasecmp(name, s, len) && s[len] == '=') {
            if (!csv || schema) return ag_fail(a, "INVALID_SCHEMA", "Use one type list per CSV table");
            schema = s + len + 1;
            *used |= 1u << k;
        }
    }
    strcpy(a->file, path);
    source *other = r_find(a->cat, name);
    if (other) {
        if (csv && !schema && ag_overrides(a->tables + (other - a->cat->entries))) return AUK_OK;
        return ag_fail(a, "DUPLICATE_TABLE", "Two inputs share a table name");
    }
    TRY(auk_catalog_file(a->cat, name, path, schema, &a->error));
    table_info *t = a->tables + a->count++;
    t->src = r_find(a->cat, name);
    auk_schema *s = &t->src->spec.schema;
    if (csv && !schema) {
        t->inferred = true;
        for (unsigned i = 0; i < s->count; i++) s->fields[i].type = KIND(AUK_TEXT);
        TRY(r_scan(t->src, infer_row, t, &a->error, NULL));
        for (unsigned i = 0; i < s->count; i++) s->fields[i].type = inferred(t->cols + i);
    }
    if (a->request->op == AUK_INSPECT) TRY(ag_profile(a, t));
    a->file[0] = 0;
    return AUK_OK;
}
auk_status ag_profile(agent *a, table_info *t) {
    t->rows = 0;
    TRY(r_scan(t->src, profile_row, t, &a->error, NULL));
    return AUK_OK;
}

auk_status ag_discover(agent *a) {
    const char *only = a->request->file;
    unsigned used = 0;
    TRY(ag_discover_kept(a));
    if (only && a->count) return AUK_OK;
    if (only && (*only == '.' || strchr(only, '/') || !supported(only)))
        return ag_fail(a, "ACCESS_DENIED", "Choose a CSV or Parquet basename in the host root");
    int fd = dup(a->dir);
    DIR *dir = fd < 0 ? NULL : fdopendir(fd);
    if (!dir) {
        if (fd >= 0) close(fd);
        return AUK_IO;
    }
    char files[R_TABLES][AUK_NAME + 10];
    unsigned n = 0;
    size_t visited = 0;
    auk_status rc = AUK_OK;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            if (errno) rc = AUK_IO;
            break;
        }
        if (++visited % 128 == 0 && (rc = ag_poll(a))) break;
        const char *name = e->d_name;
        if (name[0] == '.' || (only && strcmp(name, only)) || !supported(name)) continue;
        size_t len = (size_t)(strrchr(name, '.') - name);
        if (len >= AUK_NAME || !auk_valid_text(name, len)) {
            rc = ag_fail(a, "INVALID_NAME", "Use a UTF-8 table name shorter than 64 bytes");
            break;
        }
        char table[AUK_NAME];
        memcpy(table, name, len);
        table[len] = 0;
        if (a->available < R_TABLES) strcpy(a->names[a->available++], table);
        if (a->task->name) {
            const char *target = a->task->name;
            size_t k = strlen(target);
            bool is_table = a->request->op == AUK_TABLE;
            if ((!strcasecmp(target, table) && (!is_table || strcmp(name + len, ".csv"))) ||
                (is_table && !strncasecmp(target, table, k) && !strcasecmp(table + k, "_rejects"))) {
                rc = ag_fail(a, "ALREADY_EXISTS", "Session table would hide an input file");
                break;
            }
        }
        if (a->request->op == AUK_TABLE) {
            if (strcmp(table, a->task->name) || strcmp(name + len, ".csv")) continue;
        } else if (!ag_wanted(a->request, table)) continue;
        if (n == R_TABLES) {
            rc = ag_fail(a, "TABLE_LIMIT", "Select a file or grant a directory with at most 16 tables");
            break;
        }
        unsigned i = n++;
        while (i && strcmp(files[i - 1], name) > 0) {
            strcpy(files[i], files[i - 1]);
            i--;
        }
        strcpy(files[i], name);
    }
    closedir(dir);
    if (rc) return rc;
    if ((only || a->request->op == AUK_TABLE) && !n)
        return ag_fail(a, "UNKNOWN_TABLE", "No such file in the host root");
    for (unsigned i = 0; i < n; i++) TRY(register_file(a, files[i], &used));
    if (used != (1u << a->request->schema_count) - 1)
        return ag_fail(a, "INVALID_SCHEMA", "No matching CSV table for a schema override");
    return AUK_OK;
}

static void field_json(json *j, table_info *t, unsigned i, size_t cap) {
    const auk_field *field = t->src->spec.schema.fields + i;
    profile *p = t->cols + i;
    char type[32];
    ag_write(j, "{\"name\":");
    ag_quote(j, field->name);
    ag_write(j, ",\"type\":");
    ag_quote(j, r_type_name(field->type, type));
    ag_write(j, ",\"nulls\":%llu,\"distinct\":", (unsigned long long)p->nulls);
    if (p->more) ag_write(j, "null");
    else ag_write(j, "%u", p->distinct);
    if (p->uncertain) ag_write(j, ",\"uncertain\":true");
    if (p->range) {
        ag_write(j, ",\"min\":");
        ag_value(j, field->type, p->low, cap);
        ag_write(j, ",\"max\":");
        ag_value(j, field->type, p->high, cap);
    }
    if (field->type.id == AUK_TEXT) {
        ag_write(j, ",\"samples\":[");
        for (unsigned k = 0; k < p->distinct; k++) {
            if (k) ag_write(j, ",");
            ag_value(j, field->type, (cell){.as.text = p->samples[k], .length = (uint32_t)p->sizes[k]}, cap);
        }
        ag_write(j, "]");
    }
    ag_write(j, "}");
}

auk_status ag_inspect(agent *a) {
    json *j = &a->out;
    size_t offset = a->request->offset, position = 0, shown = 0;
    ag_write(j, "{\"version\":1,\"tables\":[");
    /* Stable page offsets regardless of directory enumeration order. */
    table_info *ordered[R_TABLES];
    for (unsigned i = 0; i < a->count; i++) {
        unsigned k = i;
        table_info *t = a->tables + i;
        while (k && strcmp(ordered[k - 1]->src->spec.name, t->src->spec.name) > 0) {
            ordered[k] = ordered[k - 1];
            k--;
        }
        ordered[k] = t;
    }
    bool more = false;
    for (unsigned k = 0; k < a->count && !more; k++) {
        table_info *t = ordered[k];
        bool open = false;
        for (unsigned i = 0; i < t->src->spec.schema.count; i++, position++) {
            if (position < offset) continue;
            size_t start = j->n;
            if (!open) {
                ag_write(j, "%s{\"name\":", shown ? "," : "");
                ag_quote(j, t->src->spec.name);
                ag_write(j, ",\"source\":");
                ag_quote(j, t->src->path);
                ag_describe_kept(j, t);
                ag_write(j, ",\"rows\":%llu,\"inferred\":%s,\"columns\":[", (unsigned long long)t->rows,
                         t->inferred ? "true" : "false");
            } else ag_write(j, ",");
            field_json(j, t, i, a->policy->cell_bytes);
            if (j->full || j->n + 96 > j->cap) {
                ag_reset(j, start);
                more = true;
                break;
            }
            open = true;
            shown++;
        }
        if (open) ag_write(j, "]}");
    }
    if (more && !shown) return ag_fail(a, "OUTPUT_LIMIT", "A profile column exceeds the output limit");
    ag_write(j, "],\"truncated\":%s,\"discovery_rows\":%llu", more ? "true" : "false",
             (unsigned long long)a->discovery);
    if (more) ag_write(j, ",\"next_offset\":%zu", position);
    ag_write(j, "}");
    return AUK_OK;
}
