#include "agent.h"
#include <stdarg.h>
#include <inttypes.h>

void ag_reset(json *j, size_t n) {
    j->n = n;
    j->full = false;
}
void ag_write(json *j, const char *format, ...) {
    if (j->full) return;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(j->data + j->n, j->cap - j->n + 1, format, args);
    va_end(args);
    if (n < 0 || (size_t)n > j->cap - j->n) j->full = true;
    else j->n += (size_t)n;
}
static void put(json *j, char c) {
    if (j->n == j->cap) j->full = true;
    else j->data[j->n++] = c;
}
void ag_string(json *j, const char *s, size_t n) {
    put(j, '"');
    for (size_t i = 0; i < n && !j->full; i++) {
        unsigned char c = s[i];
        if (c < 32) ag_write(j, "\\u%04x", (unsigned)c);
        else {
            if (c == '\\' || c == '"') put(j, '\\');
            put(j, (char)c);
        }
    }
    put(j, '"');
}
void ag_quote(json *j, const char *s) { ag_string(j, s, strlen(s)); }

/* Only shorten text. A partial numeric representation can change the
 * answer, so exact values either fit or the entire row stays offscreen. */
bool ag_value(json *j, dtype t, cell x, size_t cap) {
    if (x.is_null) {
        ag_write(j, "null");
        return false;
    }
    char buf[R_SCRATCH];
    cell text = x;
    if (t.id != AUK_TEXT && r_cast(x, t, KIND(AUK_TEXT), &text, buf, true)) {
        ag_fail(ag_current(), "CONVERSION", "Cannot represent a result value");
        return false;
    }
    /* Suppress binary conversion tails in previews only if the
     * shorter representation converts back to exactly the same double. */
    char shorter[R_SCRATCH];
    if (t.id == AUK_DOUBLE && text.length > 15) {
        for (int digits = 15; digits <= 16; digits++) {
            int n = snprintf(shorter, sizeof(shorter), "%.*g", digits, x.as.real);
            if (n > 0 && (unsigned)n < text.length && strtod(shorter, NULL) == x.as.real) {
                text.as.text = shorter;
                text.length = (unsigned)n;
                break;
            }
        }
    }
    const char *s = text.as.text;
    size_t n = text.length;
    if (t.id != AUK_TEXT || n <= cap) {
        ag_string(j, s, n);
        return false;
    }
    while (cap && ((unsigned char)s[cap] & 0xc0) == 0x80) cap--;
    ag_write(j, "{\"text\":");
    ag_string(j, s, cap);
    ag_write(j, ",\"omitted_bytes\":%zu}", n - cap);
    return true;
}

static const char *status_code(auk_status rc) {
    switch (rc) {
    case AUK_RESOURCE_LIMIT:
    case AUK_NO_MEMORY: return "RESOURCE_LIMIT";
    case AUK_SYNTAX: return "SYNTAX_ERROR";
    case AUK_CATALOG_ERROR: return "UNKNOWN_TABLE";
    case AUK_BINDING: return "BINDING_ERROR";
    case AUK_OVERFLOW:
    case AUK_NUMERIC_RANGE: return "OVERFLOW";
    case AUK_DIVIDE_BY_ZERO: return "DIVIDE_BY_ZERO";
    case AUK_INPUT: return "INVALID_INPUT";
    case AUK_CONVERSION: return "CONVERSION";
    case AUK_ARGUMENT_COUNT: return "ARGUMENT_COUNT";
    case AUK_IO:
    case AUK_SPILL_IO: return "IO_ERROR";
    case AUK_CORRUPT: return "CORRUPT";
    case AUK_INCOMPATIBLE: return "SCHEMA_CHANGED";
    default: return "QUERY_ERROR";
    }
}

static void issue_json(json *j, const agent *a, const problem *d) {
    ag_write(j, "{\"code\":");
    ag_quote(j, d->code);
    ag_write(j, ",\"offset\":%zu,\"length\":%zu,\"token\":", (size_t)(d->token.p - a->request->sql), d->token.n);
    ag_string(j, d->token.p, d->token.n);
    if (*d->table) {
        ag_write(j, ",\"table\":");
        ag_quote(j, d->table);
    }
    if (d->hint) {
        ag_write(j, ",\"hint\":");
        ag_quote(j, d->hint);
    }
    if (d->count) {
        ag_write(j, ",\"candidates\":[");
        for (unsigned i = 0; i < d->count; i++) {
            if (i) put(j, ',');
            ag_quote(j, d->names[i]);
        }
        put(j, ']');
    }
    put(j, '}');
}

void ag_error(agent *a, auk_status rc) {
    json *j = &a->out;
    const char *code = a->code ? a->code : a->errors ? a->problems[0].code : status_code(rc);
    ag_reset(j, 0);
    ag_write(j, "{\"version\":1,\"errors\":[");
    if (a->errors && !a->code) {
        for (unsigned k = 0; k < a->errors; k++) {
            if (k) put(j, ',');
            issue_json(j, a, a->problems + k);
        }
    } else {
        ag_write(j, "{\"code\":");
        ag_quote(j, code);
        ag_write(j, ",\"message\":");
        ag_quote(j, a->message ? a->message : a->error.message ? a->error.message : auk_status_string(rc));
        if (a->file[0]) {
            ag_write(j, ",\"file\":");
            ag_quote(j, a->file);
        }
        if (a->error.row) ag_write(j, ",\"row\":%zu,\"field\":%zu", a->error.row, a->error.field);
        else if (rc == AUK_SYNTAX || rc == AUK_BINDING || rc == AUK_CATALOG_ERROR)
            ag_write(j, ",\"offset\":%zu", a->error.offset);
        put(j, '}');
    }
    put(j, ']');
    if (a->step) ag_write(j, ",\"step\":%u", a->step);
    ag_write(j, ",\"scanned_rows\":%" PRIu64 ",\"discovery_rows\":%" PRIu64 "}", a->scans, a->discovery);
    if (j->full) {
        ag_reset(j, 0);
        ag_write(j, "{\"version\":1,\"errors\":[{\"code\":\"%s\"}],\"truncated\":true}", code);
    }
}

static void trailer(agent *a, auk_run_stats stats, uint64_t count, size_t shown, size_t short_cells,
                    bool explain) {
    json *j = &a->out;
    ag_write(j, "],\"row_count\":%" PRIu64 ",\"rows_returned\":%zu,\"truncated\":%s,\"shortened_cells\":%zu",
             count, shown, shown < count || short_cells ? "true" : "false", short_cells);
    ag_write(j,
             ",\"scanned_rows\":%" PRIu64 ",\"discovery_rows\":%" PRIu64
             ",\"peak_bytes\":%zu,\"spill_bytes\":%" PRIu64,
             stats.scanned, a->discovery, stats.peak_bytes, a->scratch);
    const stage *s = a->last;
    if (!explain && !s->concat) ag_write(j, ",\"matched_rows\":%" PRIu64, a->matched);
    if (a->task->name) {
        ag_write(j, ",\"result\":");
        ag_quote(j, a->task->name);
    }
    ag_write(j, ",\"warnings\":[");
    bool first = true;
    if (!explain && s->filter && !a->matched && a->scans && !s->concat) {
        ag_write(
            j,
            "{\"code\":\"NO_MATCH\",\"message\":\"No rows passed the filter. Check literals against inspect.\"");
        if (a->filter_field && a->literals.distinct && !a->literals.more) {
            size_t before = j->n;
            ag_write(j, ",\"column\":");
            ag_quote(j, a->filter_field);
            ag_write(j, ",\"observed\":[");
            for (unsigned i = 0; i < a->literals.distinct; i++) {
                if (i) put(j, ',');
                ag_value(j, KIND(AUK_TEXT),
                         (cell){.as.text = a->literals.samples[i], .length = (uint32_t)a->literals.sizes[i]},
                         a->policy->cell_bytes);
            }
            put(j, ']');
            if (j->full || j->cap - j->n < 110) ag_reset(j, before);
        }
        put(j, '}');
        first = false;
    }
    if (!explain && s->right && !s->concat && a->pairs > a->probes) {
        ag_write(j, "%s{\"code\":\"JOIN_FANOUT\",\"probe_rows\":%" PRIu64 ",\"joined_rows\":%" PRIu64 "}",
                 first ? "" : ",", a->probes, a->pairs);
        first = false;
    }
    if (!explain && s->limit && !s->norder)
        ag_write(j, "%s{\"code\":\"UNORDERED_LIMIT\",\"message\":\"Add ORDER BY for a stable selection\"}",
                 first ? "" : ",");
    ag_write(j, "]}");
}

auk_status ag_result(agent *a, const auk_program *p, auk_output *o) {
    json *j = &a->out;
    const auk_schema *s = auk_output_schema(o);
    ag_write(j, "{\"version\":1,\"columns\":[");
    for (unsigned i = 0; i < s->count; i++) {
        char type[32];
        ag_write(j, "%s{\"name\":", i ? "," : "");
        ag_quote(j, s->fields[i].name);
        ag_write(j, ",\"type\":");
        ag_quote(j, r_type_name(s->fields[i].type, type));
        put(j, '}');
    }
    ag_write(j, "],\"rows\":[");
    if (j->full) return ag_fail(a, "OUTPUT_LIMIT", "Column metadata exceeds the response limit");
    if (a->task->name) TRY(ag_begin_keep(a, s, NULL));
    size_t start = j->n, shown = 0, short_cells = 0;
    uint64_t count = 0;
    bool room = true;
    for (;;) {
        const cell *row = NULL;
        TRY(auk_output_next(o, &row));
        if (!row) break;
        count++;
        if (a->task->name) TRY(ag_save_row(a, row, false));
        if (!room || shown >= a->policy->preview_rows) continue;
        size_t mark = j->n, shortened = 0;
        ag_write(j, "%s[", shown ? "," : "");
        for (unsigned i = 0; i < s->count; i++) {
            if (i) put(j, ',');
            shortened += ag_value(j, s->fields[i].type, row[i], a->policy->cell_bytes);
        }
        put(j, ']');
        if (j->full || j->cap - j->n < 220) {
            ag_reset(j, mark);
            room = false;
        } else {
            shown++;
            short_cells += shortened;
        }
    }
    auk_run_stats stats = auk_output_stats(o);
    trailer(a, stats, count, shown, short_cells, p->explain);
    if (j->full && shown) {
        ag_reset(j, start);
        trailer(a, stats, count, 0, 0, p->explain);
    }
    return AUK_OK;
}
