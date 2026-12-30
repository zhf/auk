#include "agent.h"

typedef struct {
    agent *a;
    ag_rule rule;
    auk_schema schema;
    uint64_t good, bad;
} conversion;

static auk_status declare(conversion *c, const char *spec, uint32_t *seen) {
    const char *eq = spec ? strchr(spec, '=') : NULL;
    if (!eq || spec == eq || !eq[1]) return AUK_INVALID;
    for (unsigned i = 0; i < c->schema.count; i++) {
        auk_field *f = c->schema.fields + i;
        if (strlen(f->name) != (size_t)(eq - spec) || strncasecmp(spec, f->name, eq - spec)) continue;
        uint32_t bit = UINT32_C(1) << i;
        if (*seen & bit) return AUK_INVALID;
        *seen |= bit;
        const char *type = eq + 1;
        if (!strncasecmp(type, "date(", 5)) {
            type += 5;
            for (;;) {
                unsigned flag = !strncasecmp(type, "DD/MM/YYYY", 10)   ? AG_DMY
                                : !strncasecmp(type, "YYYY-MM-DD", 10) ? AG_ISO
                                                                       : 0;
                if (!flag || (c->rule.dates[i] & flag)) return AUK_INVALID;
                c->rule.dates[i] |= flag;
                type += 10;
                if (!strcmp(type, ")")) break;
                if (*type++ != '|') return AUK_INVALID;
            }
            f->type = KIND(AUK_DATE);
            return AUK_OK;
        }
        return auk_dtype_parse(type, &f->type);
    }
    return AUK_INVALID;
}

/* A separator is legal only in complete groups of three before the
 * decimal point. Never silently strip punctuation from an identifier. */
static bool ungroup(char *s, char sep) {
    char *start = s + (*s == '-'), *out = start, *in = start;
    unsigned digits = 0, groups = 0;
    while (*in && *in != '.') {
        if (*in == sep) {
            if (!digits || digits > 3 || (groups && digits != 3)) return false;
            groups++;
            digits = 0;
        } else {
            if (!sql_digit(*in)) return false;
            *out++ = *in;
            digits++;
        }
        in++;
    }
    if (groups && digits != 3) return false;
    memmove(out, in, strlen(in) + 1);
    return true;
}

static bool convert(const ag_rule *rule, unsigned i, dtype t, cell v, cell *out, char *buf) {
    const char *token = rule->null_token;
    if (v.is_null || (*token && strlen(token) == v.length && !memcmp(token, v.as.text, v.length))) {
        *out = (cell){.is_null = 1};
        return true;
    }
    if (t.id == AUK_TEXT) {
        *out = v;
        return true;
    }
    if (v.length >= R_SCRATCH || memchr(v.as.text, 0, v.length)) return false;
    memcpy(buf, v.as.text, v.length);
    buf[v.length] = 0;
    if (rule->dates[i]) {
        if (v.length != 10) return false;
        if ((rule->dates[i] & AG_DMY) && buf[2] == '/' && buf[5] == '/') {
            const char *s = v.as.text;
            memcpy(buf, s + 6, 4);
            buf[4] = '-';
            memcpy(buf + 5, s + 3, 2);
            buf[7] = '-';
            memcpy(buf + 8, s, 2);
        } else if (!(rule->dates[i] & AG_ISO)) return false;
    }
    if (rule->thousands && (t.id == AUK_DECIMAL || r_integer(t)) && strchr(buf, rule->thousands) &&
        !ungroup(buf, rule->thousands))
        return false;
    if (r_wide_decimal(t)) {
        const char *dot = strchr(buf, '.');
        if (dot && strlen(dot + 1) > t.scale) return false;
        cell text = {.as.text = buf, .length = (uint32_t)strlen(buf)};
        char tmp[R_SCRATCH];
        if (r_cast(text, KIND(AUK_TEXT), t, out, tmp, true)) return false;
        memcpy(buf, out->as.text, out->length);
        out->as.text = buf;
        return true;
    }
    return !auk_datum_parse(t, buf, out);
}

static cell label(const char *s) { return (cell){.as.text = s, .length = (uint32_t)strlen(s)}; }
static auk_status convert_one(void *ctx, const cell *row) {
    conversion *c = ctx;
    TRY(ag_event(AG_WORK, NULL));
    c->a->discovery++;
    cell fields[AUK_FIELDS];
    char buf[AUK_FIELDS][R_SCRATCH];
    for (unsigned i = 0; i < c->schema.count; i++) {
        const auk_field *f = c->schema.fields + i;
        if (convert(&c->rule, i, f->type, row[i], fields + i, buf[i])) continue;
        size_t cap = 2;
        for (unsigned j = 0; j < c->schema.count; j++) cap += 6u * row[j].length + 6;
        if (cap > AUK_MAX_TEXT) cap = AUK_MAX_TEXT;
        if (cap > c->a->policy->memory_bytes) cap = c->a->policy->memory_bytes;
        json raw = {.data = malloc(cap + 1), .cap = cap};
        if (!raw.data) return AUK_NO_MEMORY;
        ag_write(&raw, "[");
        for (unsigned j = 0; j < c->schema.count; j++) {
            if (j) ag_write(&raw, ",");
            if (row[j].is_null) ag_write(&raw, "null");
            else ag_string(&raw, row[j].as.text, row[j].length);
        }
        ag_write(&raw, "]");
        cell reject[] = {{.as.i = (int64_t)(c->good + c->bad + 2)},
                         label(f->name),
                         row[i],
                         label(f->type.id == AUK_DATE ? "Invalid date" : "Invalid or out-of-range value"),
                         {.as.text = raw.data, .length = (uint32_t)raw.n}};
        c->bad++;
        auk_status rc = raw.full ? AUK_RESOURCE_LIMIT : ag_save_row(c->a, reject, true);
        free(raw.data);
        return rc;
    }
    c->good++;
    return ag_save_row(c->a, fields, false);
}

auk_status ag_table(agent *a) {
    const auk_agent_task *t = a->task;
    if (!t->types || !t->type_count || t->type_count > AUK_FIELDS || t->request.schema_count ||
        strlen(t->name) + strlen("_rejects") >= AUK_NAME)
        return ag_fail(a, "INVALID_SCHEMA", "Supply --type column=type and allow space for _rejects");
    TRY(ag_discover(a));
    table_info *table = a->tables;
    source raw = *table->src;
    conversion c = {.a = a, .schema = raw.spec.schema};
    ag_rule *rule = &c.rule;
    strcpy(rule->path, raw.path);
    rule->device = table->device;
    rule->inode = table->inode;
    rule->bytes = table->bytes;
    rule->modified = table->modified;
    rule->nanos = table->nanos;
    if (t->thousands) {
        if (strcmp(t->thousands, ",") && strcmp(t->thousands, " "))
            return ag_fail(a, "INVALID_SCHEMA", "Use a comma or space for the thousands separator");
        rule->thousands = *t->thousands;
    }
    if (t->null_token) {
        if (!*t->null_token || strlen(t->null_token) >= sizeof(rule->null_token))
            return ag_fail(a, "INVALID_SCHEMA", "Supply a nonempty NULL token shorter than 128 bytes");
        strcpy(rule->null_token, t->null_token);
    }
    uint32_t seen = 0;
    for (size_t i = 0; i < t->type_count; i++)
        if (declare(&c, t->types[i], &seen))
            return ag_fail(a, "INVALID_SCHEMA", "Unknown column, duplicate declaration or unsupported type");
    for (unsigned i = 0; i < c.schema.count; i++) raw.spec.schema.fields[i].type = KIND(AUK_TEXT);
    TRY(ag_trace_start(a, NULL));
    TRY(ag_begin_keep(a, &c.schema, rule));
    TRY(r_scan(&raw, convert_one, &c, &a->error, NULL));
    ag_write(&a->out,
             "{\"version\":1,\"table\":\"%s\",\"accepted\":%llu,\"rejected\":%llu,\"rejects\":\"%s_rejects\"}",
             t->name, (unsigned long long)c.good, (unsigned long long)c.bad, t->name);
    return AUK_OK;
}
