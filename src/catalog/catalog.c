#define _POSIX_C_SOURCE 200809L
#include "catalog.h"
#include <stdarg.h>

#include "integer.h"
#include "storage.h"
#include <errno.h>
#include <float.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

/* Borrowed until the next formatted diagnostic on the calling thread. */
const char *r_detail(const char *format, ...) {
    static _Thread_local char message[384];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    return message;
}

_Static_assert(sizeof(float) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128,
               "FLOAT requires binary32 storage");

const char *teal_catalog_error_class(teal_status status) {
    switch (status) {
    case TEAL_SYNTAX: return "Parser Error";
    case TEAL_BINDING: return "Binder Error";
    case TEAL_CATALOG_ERROR: return "Catalog Error";
    case TEAL_CONVERSION: return "Conversion Error";
    case TEAL_OVERFLOW:
    case TEAL_NUMERIC_RANGE: return "Out of Range Error";
    case TEAL_SQL_ARGUMENT:
    case TEAL_DIVIDE_BY_ZERO:
    case TEAL_INPUT: return "Invalid Input Error";
    default: return teal_status_string(status);
    }
}

int64_t r_power(int s) {
    /* Fast path for narrow coefficients. Wider types use r_pow128. */
    static const int64_t powers[] = {1,
                                     10,
                                     100,
                                     1000,
                                     10000,
                                     100000,
                                     1000000,
                                     10000000,
                                     100000000,
                                     1000000000,
                                     10000000000,
                                     100000000000,
                                     1000000000000,
                                     10000000000000,
                                     100000000000000,
                                     1000000000000000,
                                     10000000000000000,
                                     100000000000000000,
                                     1000000000000000000};
    return powers[s > 0 && s <= 18 ? s : 0];
}
/* Keep the SQL display names independent of the native input grammar. */
const char *r_type_name(dtype t, char *decimal) {
    static const char *const names[] = {"BIGINT",
                                        "DOUBLE",
                                        "BOOLEAN",
                                        "VARCHAR",
                                        "DATE",
                                        "TIMESTAMP",
                                        "DECIMAL",
                                        "INTEGER",
                                        "HUGEINT",
                                        "FLOAT",
                                        "TIMESTAMP WITH TIME ZONE",
                                        "TIME",
                                        "TIMESTAMP_NS",
                                        "\"NULL\"",
                                        "SMALLINT"};
    if (t.id == TEAL_DECIMAL) {
        if (!decimal) return NULL;
        snprintf(decimal, 32, "DECIMAL(%u,%u)", t.precision, t.scale);
        return decimal;
    }
    return t.id < sizeof(names) / sizeof(names[0]) ? names[t.id] : NULL;
}

bool r_type(dtype t) {
    return t.id == TEAL_DECIMAL ? t.precision && t.precision <= 38 && t.scale <= t.precision
                                : (t.id <= TEAL_TIMESTAMP || r_integer(t) || t.id == TEAL_FLOAT ||
                                   (t.id >= TEAL_TIMESTAMP_TZ && t.id <= TEAL_SMALLINT)) &&
                                      !t.precision && !t.scale;
}
bool r_same(dtype a, dtype b) { return a.id == b.id && a.precision == b.precision && a.scale == b.scale; }
static bool name_ok(const char *s) {
    size_t n = strnlen(s, TEAL_NAME);
    return n && n < TEAL_NAME && teal_valid_text(s, n);
}
bool r_schema(const teal_schema *s, bool unique) {
    if (!s || !s->count || s->count > TEAL_FIELDS) return false;
    for (unsigned i = 0; i < s->count; ++i) {
        if (!r_type(s->fields[i].type) || !name_ok(s->fields[i].name)) return false;
        if (unique)
            for (unsigned j = 0; j < i; ++j)
                if (!strcasecmp(s->fields[i].name, s->fields[j].name)) return false;
    }
    return true;
}
bool r_equal_schema(const teal_schema *s, const teal_schema *t) {
    if (s->count != t->count) return false;
    for (unsigned i = 0; i < s->count; ++i)
        if (strcmp(s->fields[i].name, t->fields[i].name) || !r_same(s->fields[i].type, t->fields[i].type))
            return false;
    return true;
}
teal_status r_float(double value, cell *out) {
    if (!isfinite(value) || value > FLT_MAX || value < -FLT_MAX) return TEAL_NUMERIC_RANGE;
    *out = (cell){.as.real = (float)value};
    return TEAL_OK;
}
teal_status r_valid(dtype t, cell x) {
    if (!r_type(t) || x.is_null > 1) return TEAL_INVALID;
    if (x.is_null) return TEAL_OK;
    switch (t.id) {
    case TEAL_SQLNULL: return TEAL_INPUT;
    case TEAL_SMALLINT: return x.as.i >= INT16_MIN && x.as.i <= INT16_MAX ? TEAL_OK : TEAL_OVERFLOW;
    case TEAL_TIME: return x.as.i >= 0 && x.as.i < INT64_C(86400000000) ? TEAL_OK : TEAL_INPUT;
    case TEAL_INTEGER: return x.as.i >= INT32_MIN && x.as.i <= INT32_MAX ? TEAL_OK : TEAL_OVERFLOW;
    case TEAL_HUGEINT: {
        __int128 v;
        return r_parse_wide(x.as.text, x.length, &v) ? TEAL_OK : TEAL_INPUT;
    }
    case TEAL_FLOAT: {
        cell narrowed;
        return !r_float(x.as.real, &narrowed) && narrowed.as.real == x.as.real ? TEAL_OK : TEAL_NUMERIC_RANGE;
    }
    case TEAL_TIMESTAMP_TZ: return teal_valid_time(TEAL_TIMESTAMP, x.as.i) ? TEAL_OK : TEAL_INPUT;
    case TEAL_DOUBLE: return isfinite(x.as.real) ? TEAL_OK : TEAL_NUMERIC_RANGE;
    case TEAL_TEXT: return teal_valid_text(x.as.text, x.length) ? TEAL_OK : TEAL_INPUT;
    case TEAL_BOOLEAN: return x.as.i == 0 || x.as.i == 1 ? TEAL_OK : TEAL_INPUT;
    case TEAL_DATE:
    case TEAL_TIMESTAMP: return teal_valid_time((teal_type)t.id, x.as.i) ? TEAL_OK : TEAL_INPUT;
    case TEAL_DECIMAL: {
        if (r_wide_decimal(t)) {
            __int128 v;
            if (!r_parse_wide(x.as.text, x.length, &v)) return TEAL_INPUT;
            __int128 limit = r_pow128(t.precision);
            return v > -limit && v < limit ? TEAL_OK : TEAL_OVERFLOW;
        }
        int64_t lim = r_power(t.precision);
        return x.as.i > -lim && x.as.i < lim ? TEAL_OK : TEAL_OVERFLOW;
    }
    default: return TEAL_OK;
    }
}
int r_compare(cell a, cell b, dtype t) {
    if (a.is_null || b.is_null) return (int)a.is_null - (int)b.is_null;
    if (t.id == TEAL_HUGEINT || r_wide_decimal(t)) {
        __int128 x = r_wide(a, t), y = r_wide(b, t);
        return (x > y) - (x < y);
    }
    if (t.id == TEAL_TEXT) {
        int cmp = memcmp(a.as.text, b.as.text, a.length < b.length ? a.length : b.length);
        return cmp ? (cmp > 0 ? 1 : -1) : (a.length > b.length) - (a.length < b.length);
    }
    if (r_real(t)) return (a.as.real > b.as.real) - (a.as.real < b.as.real);
    return (a.as.i > b.as.i) - (a.as.i < b.as.i);
}
teal_status teal_dtype_parse(const char *spec, dtype *out) {
    if (!spec || !out) return TEAL_INVALID;
    for (int i = 0; i <= TEAL_TIMESTAMP; ++i)
        if (!strcasecmp(spec, teal_type_name((teal_type)i))) {
            *out = KIND(i);
            return TEAL_OK;
        }
    if (!strcasecmp(spec, "integer") || !strcasecmp(spec, "int") || !strcasecmp(spec, "int32")) {
        *out = KIND(TEAL_INTEGER);
        return TEAL_OK;
    }
    if (!strcasecmp(spec, "hugeint") || !strcasecmp(spec, "int128")) {
        *out = KIND(TEAL_HUGEINT);
        return TEAL_OK;
    }
    if (!strcasecmp(spec, "float") || !strcasecmp(spec, "real") || !strcasecmp(spec, "float4")) {
        *out = KIND(TEAL_FLOAT);
        return TEAL_OK;
    }
    if (!strcasecmp(spec, "timestamptz")) {
        *out = KIND(TEAL_TIMESTAMP_TZ);
        return TEAL_OK;
    }
    if (!strcasecmp(spec, "varchar")) {
        *out = KIND(TEAL_TEXT);
        return TEAL_OK;
    }
    if (!strncasecmp(spec, "decimal(", 8)) {
        const char *p = spec + 8;
        int a = 0, b = 0;
        if (*p < '0' || *p > '9') return TEAL_INPUT;
        while (*p >= '0' && *p <= '9') {
            a = 10 * a + *p++ - '0';
            if (a > 18) return TEAL_INPUT;
        }
        if (*p++ != ',' || *p < '0' || *p > '9') return TEAL_INPUT;
        while (*p >= '0' && *p <= '9') {
            b = 10 * b + *p++ - '0';
            if (b > a) return TEAL_INPUT;
        }
        if (a && !strcmp(p, ")")) {
            *out = (dtype){TEAL_DECIMAL, (uint8_t)a, (uint8_t)b};
            return TEAL_OK;
        }
    }
    return TEAL_INPUT;
}
/* CSV slices need not be NUL terminated. Callers validate the type and
 * the CSV lexer rejects embedded zero bytes before conversion. */
static teal_status parse_span(dtype t, const char *p, size_t n, cell *out) {
    *out = (cell){.is_null = p == NULL};
    if (!p) return TEAL_OK;
    switch (t.id) {
    case TEAL_HUGEINT:
        if (n > 40) return TEAL_OVERFLOW;
        out->as.text = p;
        out->length = (uint32_t)n;
        break;
    case TEAL_TEXT:
        if (n > TEAL_MAX_TEXT) return TEAL_RESOURCE_LIMIT;
        out->as.text = p;
        out->length = (uint32_t)n;
        return teal_valid_text(p, n) ? TEAL_OK : TEAL_INPUT;
    case TEAL_SMALLINT:
    case TEAL_INTEGER:
    case TEAL_BIGINT:
        if (!teal_parse_i64(p, n, &out->as.i)) return TEAL_INPUT;
        if (t.id == TEAL_SMALLINT) return r_valid(t, *out);
        if (t.id == TEAL_INTEGER && (out->as.i < INT32_MIN || out->as.i > INT32_MAX)) return TEAL_OVERFLOW;
        return TEAL_OK;
    case TEAL_TIMESTAMP_TZ: return teal_parse_temporal(TEAL_TIMESTAMP, p, n, &out->as.i);
    case TEAL_FLOAT:
    case TEAL_DOUBLE:
        if (!parse_real(p, n, &out->as.real)) return TEAL_INPUT;
        if (t.id == TEAL_FLOAT) {
            /* The input grammar was checked above. Convert directly to
             * binary32 to avoid double rounding and accept FLT_MAX text. */
            char text[96];
            if (n >= sizeof(text)) return TEAL_INPUT;
            memcpy(text, p, n);
            text[n] = 0;
            out->as.real = strtof(text, NULL);
        }
        break;
    case TEAL_BOOLEAN:
        if (n == 4 && !strncasecmp(p, "true", 4)) out->as.i = 1;
        else if (n != 5 || strncasecmp(p, "false", 5)) return TEAL_INPUT;
        break;
    case TEAL_DECIMAL: {
        /* This borrowing API cannot allocate a coefficient span. Wide SQL
         * literals and casts use r_cast with caller-owned scratch space. */
        if (r_wide_decimal(t)) return TEAL_INCOMPATIBLE;
        const char *end = p + n;
        bool neg = n && *p == '-';
        p += neg;
        if (p == end || *p < '0' || *p > '9') return TEAL_INPUT;
        int scale = -1;
        int64_t v = 0;
        for (; p < end; p++) {
            if (*p == '.' && scale < 0) {
                scale = 0;
                continue;
            }
            if (*p < '0' || *p > '9') return TEAL_INPUT;
            if (v >= INT64_C(100000000000000000)) return TEAL_OVERFLOW;
            v = 10 * v + *p - '0';
            if (scale >= 0 && ++scale > t.scale) return TEAL_INPUT;
        }
        if (!scale) return TEAL_INPUT;
        if (scale < 0) scale = 0;
        while (scale++ < t.scale) {
            if (v >= INT64_C(100000000000000000)) return TEAL_OVERFLOW;
            v *= 10;
        }
        out->as.i = neg ? -v : v;
        return v < r_power(t.precision) ? TEAL_OK : TEAL_OVERFLOW;
    }
    default: return teal_parse_temporal((teal_type)t.id, p, n, &out->as.i);
    }
    return r_valid(t, *out);
}
teal_status teal_datum_parse(dtype t, const char *p, cell *out) {
    if (!r_type(t) || !out) return TEAL_INVALID;
    return parse_span(t, p, p ? strlen(p) : 0, out);
}
source *r_find(const teal_catalog *c, const char *name) {
    if (c && name)
        for (int i = 0; i < c->n; i++)
            if (!strcasecmp(c->entries[i].spec.name, name)) return (source *)&c->entries[i];
    return NULL;
}
teal_status r_register(teal_catalog *c, const char *name, source *s) {
    if (!c || !name || !name_ok(name) || r_find(c, name) || !r_schema(&s->spec.schema, true)) return TEAL_BINDING;
    if (c->n == R_TABLES) return TEAL_RESOURCE_LIMIT;
    strcpy(s->spec.name, name);
    c->entries[c->n++] = *s;
    return TEAL_OK;
}
teal_status teal_catalog_create(teal_catalog **out) {
    if (!out) return TEAL_INVALID;
    *out = calloc(1, sizeof(teal_catalog));
    return *out ? TEAL_OK : TEAL_NO_MEMORY;
}
static void release_source(source *s) {
    free(s->path);
    if (s->file) r_drop(s->file);
    teal_db_close(s->reader);
}
/* Internal mutators hold the catalog write lock. Stored row buffers belong
 * to their registrant. File handles and paths belong to the catalog. */
void r_remove_source(teal_catalog *c, size_t slot) {
    if (!c || slot >= (size_t)c->n) return;
    size_t last = (size_t)--c->n;
    release_source(c->entries + slot);
    if (slot != last) c->entries[slot] = c->entries[last];
    c->entries[last] = (source){0};
}

void teal_catalog_destroy(teal_catalog *c) {
    if (c)
        for (int i = 0; i < c->n; ++i) release_source(c->entries + i);
    free(c);
}
const teal_schema *teal_catalog_schema(const teal_catalog *c, const char *name) {
    source *s = r_find(c, name);
    return s ? &s->spec.schema : NULL;
}
teal_status teal_catalog_info(const teal_catalog *c, const char *name, teal_storage_info *info) {
    source *s = r_find(c, name);
    if (!s || !info || !s->reader) return TEAL_INVALID;
    *info = s->info;
    return TEAL_OK;
}
static void pair_schema(source *s) {
    teal_schema *t = &s->spec.schema;
    t->count = 2;
    strcpy(t->fields[0].name, "event_id");
    strcpy(t->fields[1].name, "amount");
    t->fields[1].type = KIND(s->reader ? s->info.amount_type : s->table->amount_type);
}
teal_status teal_catalog_table(teal_catalog *c, const char *name, const teal_table *table) {
    if (!table || table->disk) return TEAL_INVALID;
    source s = {.kind = R_MEMORY, .table = table};
    pair_schema(&s);
    return r_register(c, name, &s);
}

typedef struct {
    char *buf;
    unsigned char *input;
    size_t pos, end;
    uint64_t remaining;
    size_t cap, n, offset[TEAL_FIELDS], length[TEAL_FIELDS];
    bool missing[TEAL_FIELDS];
    unsigned fields;
    bool bounded;
} csv;
enum { CSV_BLOCK = 65536 };
_Static_assert(CSV_BLOCK <= TEAL_MAX_TEXT, "borrowed fields must fit the text limit");
static inline int csv_byte(FILE *f, csv *r) {
    if (r->pos == r->end) {
        r->pos = 0;
        size_t take = r->bounded && r->remaining < CSV_BLOCK ? (size_t)r->remaining : CSV_BLOCK;
        r->end = take ? fread(r->input, 1, take, f) : 0;
        if (r->bounded) r->remaining -= r->end;
        if (!r->end) return EOF;
    }
    return r->input[r->pos++];
}

static teal_status csv_record(FILE *f, csv *r) {
    r->n = 0;
    r->fields = 0;
    int ch = csv_byte(f, r);
    if (ch == EOF) return ferror(f) ? TEAL_IO : TEAL_OK;
    for (;;) {
        if (r->fields >= TEAL_FIELDS) return TEAL_RESOURCE_LIMIT;
        size_t start = r->offset[r->fields] = r->n;
        bool quoted = ch == '"';
        if (quoted) ch = csv_byte(f, r);
        for (;;) {
            if (quoted && ch == '"') {
                ch = csv_byte(f, r);
                if (ch != '"') break;
            } else if (!quoted && (ch == ',' || ch == '\r' || ch == '\n' || ch == EOF)) break;
            else if (ch == EOF || ch == 0 || ch == '"') return TEAL_INPUT;
            if (r->n - start >= TEAL_MAX_TEXT) return TEAL_RESOURCE_LIMIT;
            if (r->n + 1 >= r->cap) {
                size_t cap = r->cap ? 2 * r->cap : 256;
                char *p = realloc(r->buf, cap);
                if (!p) return TEAL_NO_MEMORY;
                r->buf = p;
                r->cap = cap;
            }
            r->buf[r->n++] = (char)ch;
            ch = csv_byte(f, r);
        }
        r->length[r->fields] = r->n - start;
        r->missing[r->fields++] = !quoted && start == r->n;
        if (r->n == r->cap) {
            char *p = realloc(r->buf, r->cap + 256);
            if (!p) return TEAL_NO_MEMORY;
            r->buf = p;
            r->cap += 256;
        }
        r->buf[r->n++] = 0;
        if (ch == ',') {
            ch = csv_byte(f, r);
            continue;
        }
        if (ch == '\r') {
            ch = csv_byte(f, r);
            if (ch != '\n') return TEAL_INPUT;
        }
        if (ch != '\n' && ch != EOF) return TEAL_INPUT;
        return ferror(f) ? TEAL_IO : TEAL_OK;
    }
}
static teal_status csv_header(FILE *f, teal_schema *s, const char *spec, csv *r) {
    r->input = malloc(CSV_BLOCK);
    if (!r->input) return TEAL_NO_MEMORY;
    TRY(csv_record(f, r));
    if (!r->fields) return TEAL_INPUT;
    s->count = r->fields;
    for (unsigned i = 0; i < r->fields; i++) {
        const char *name = r->buf + r->offset[i];
        if (!name_ok(name)) return TEAL_INPUT;
        strcpy(s->fields[i].name, name);
        if (spec) {
            const char *end = spec;
            int depth = 0;
            while (*end && (*end != ',' || depth)) {
                if (*end == '(') depth++;
                else if (*end == ')') depth--;
                end++;
            }
            if (end - spec >= 64 || (*end != 0) != (i + 1 < r->fields)) return TEAL_INPUT;
            char buf[64];
            memcpy(buf, spec, (size_t)(end - spec));
            buf[end - spec] = 0;
            TRY(teal_dtype_parse(buf, &s->fields[i].type));
            spec = end + (*end != 0);
        }
    }
    return r_schema(s, true) ? TEAL_OK : TEAL_BINDING;
}
/* Stop at any delimiter, control byte or non-ASCII byte. A false positive
 * merely hands the next bytes to the scalar loop. No unaligned loads. */
static inline const unsigned char *csv_text_end(const unsigned char *p, const unsigned char *end) {
    const uint64_t ones = UINT64_C(0x0101010101010101);
    while (end - p >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        uint64_t special = w | (w - 32 * ones) | ((w ^ (',' * ones)) - ones) | ((w ^ ('"' * ones)) - ones);
        if (special & (128 * ones)) break;
        p += 8;
    }
    return p;
}

/* The caller guarantees 21 readable bytes: sign, 18 digits, decimal
 * point and terminator. Longer numbers take the checked parser. */
static inline const unsigned char *csv_number(const unsigned char *p, dtype type, cell *v) {
    bool neg = *p == '-';
    p += neg;
    const unsigned char *start = p;
    unsigned digit = *p - '0';
    if (digit >= 10) return NULL;
    int64_t n = 0;
    do {
        n = n * 10 + digit;
        digit = *++p - '0';
    } while (digit < 10 && p - start < 18);
    if (type.id == TEAL_DECIMAL) {
        unsigned whole = (unsigned)(p - start);
        unsigned places = 0;
        if (*p == '.') {
            const unsigned char *fraction = ++p;
            while ((unsigned)(*p - '0') < 10 && p - start <= 18) n = n * 10 + (*p++ - '0');
            if (p == fraction) return NULL;
            places = (unsigned)(p - fraction);
        }
        /* Additional leading zeros may still be legal. */
        if (places > type.scale || whole + type.scale > type.precision) return NULL;
        if (places < type.scale) n *= r_power(type.scale - places);
    } else if (type.id == TEAL_INTEGER && n > (int64_t)INT32_MAX + neg) return NULL;
    *v = (cell){.as.i = neg ? -n : n};
    return p;
}

/* Borrow a complete row and consume simple fields once. Commit the
 * cursor only after validating every field and the record terminator.
 * Otherwise the general reader handles quoting, split records, large
 * numbers and diagnostics from the original record position. */
static bool csv_slices(csv *r, const teal_schema *s, cell *values) {
    const unsigned char *p = r->input + r->pos, *end = r->input + r->end;
    for (unsigned i = 0; i < s->count; i++) {
        if (p == end) return false;
        dtype type = s->fields[i].type;
        cell *v = values + i;
        if (*p == ',' || *p == '\n' || *p == '\r') {
            *v = (cell){.is_null = true};
        } else if (end - p >= 21 && (type.id == TEAL_BIGINT || type.id == TEAL_INTEGER ||
                                     (type.id == TEAL_DECIMAL && type.precision <= 18))) {
            p = csv_number(p, type, v);
            if (!p) return false;
        } else if (type.id == TEAL_DATE && end - p >= 11) {
            *v = (cell){0};
            if (!teal_iso_day((const char *)p, &v->as.i)) return false;
            p += 10;
        } else {
            bool quoted = *p == '"';
            p += quoted;
            const unsigned char *start = p;
            p = csv_text_end(p, end);
            static const unsigned char stop[256] = {[0] = 1, [','] = 1, ['\n'] = 1, ['\r'] = 1, ['"'] = 1};
            unsigned high = 0;
            if (quoted) {
                while (p < end && *p && *p != '"') high |= *p++;
            } else {
                while (p < end && !stop[*p]) high |= *p++;
            }
            const char *text = (const char *)start;
            if (type.id == TEAL_TEXT && high < 128) *v = (cell){.as.text = text, .length = (uint32_t)(p - start)};
            else if (parse_span(type, text, (size_t)(p - start), v)) return false;
            if (quoted) {
                if (p == end || *p != '"') return false;
                ++p;
            }
        }
        if (p == end) return false;
        if (i + 1 < s->count) {
            if (*p++ != ',') return false;
        } else {
            if (*p == '\r') p++;
            if (p == end || *p++ != '\n') return false;
        }
    }
    r->pos = (size_t)(p - r->input);
    return true;
}

static teal_status csv_rows(FILE *f, const teal_schema *s, visitor emit, void *ctx, csv *r, teal_error *e,
                            size_t limit) {
    for (size_t n = 2;; ++n) {
        cell values[TEAL_FIELDS];
        if (!csv_slices(r, s, values)) {
            teal_status rc = csv_record(f, r);
            if (rc != TEAL_OK || (r->fields && r->fields != s->count)) {
                if (e) e->row = n;
                return rc == TEAL_OK ? TEAL_INPUT : rc;
            }
            if (!r->fields) return TEAL_OK;
            for (unsigned i = 0; i < r->fields; i++) {
                rc = parse_span(s->fields[i].type, r->missing[i] ? NULL : r->buf + r->offset[i], r->length[i],
                                values + i);
                if (rc != TEAL_OK) {
                    if (e) {
                        e->row = n;
                        e->field = i + 1;
                    }
                    return rc;
                }
            }
        }
        TRY(emit(ctx, values));
        if (limit && n - 1 == limit) return TEAL_OK;
    }
}
static teal_status csv_scan(FILE *f, const teal_schema *s, visitor emit, void *ctx, csv *r, teal_error *e) {
    teal_schema actual = *s;
    TRY(csv_header(f, &actual, NULL, r));
    if (!r_equal_schema(s, &actual)) return TEAL_INCOMPATIBLE;
    return csv_rows(f, s, emit, ctx, r, e, 0);
}

/* Only regular files can be partitioned. Cuts are speculative: the first
 * cut inside a quoted field leaves its preceding reader inside an open
 * quote at EOF. The caller must discard every partition and retry the
 * serial reader (also for its exact record and field diagnostics). */
unsigned r_csv_split(const source *src, unsigned workers, uint64_t *cuts, visitor sample, void *ctx,
                     size_t limit) {
    struct stat st;
    if (!workers || src->kind != R_CSV || stat(src->path, &st) || !S_ISREG(st.st_mode) || st.st_size < 524288)
        return 0;
    FILE *f = fopen(src->path, "rb");
    if (!f) return 0;
    csv r = {0};
    unsigned n = 0;
    teal_schema actual = src->spec.schema;
    if (csv_header(f, &actual, NULL, &r) || !r_equal_schema(&actual, &src->spec.schema)) goto done;
    off_t pos = ftello(f);
    if (pos < 0 || pos < (off_t)(r.end - r.pos)) goto done;
    cuts[0] = (uint64_t)pos - (r.end - r.pos);
    uint64_t end = (uint64_t)st.st_size;
    if (end <= cuts[0] || csv_rows(f, &actual, sample, ctx, &r, NULL, limit)) goto done;
    while (workers > 1 && (end - cuts[0]) / workers < 262144) workers--;
    uint64_t step = (end - cuts[0]) / workers;
    for (unsigned i = 1; i < workers; i++) {
        uint64_t split = cuts[0] + step * i;
        if (split < cuts[n]) continue;
        if (fseeko(f, (off_t)split, SEEK_SET)) goto fail;
        int ch;
        do {
            ch = fgetc(f);
            split++;
        } while (ch != EOF && ch != '\n');
        if (ferror(f)) goto fail;
        if (split < end) cuts[++n] = split;
    }
    cuts[++n] = end;
    goto done;
fail:
    n = 0;
done:
    free(r.input);
    free(r.buf);
    fclose(f);
    return n;
}

teal_status r_csv_range(const source *src, uint64_t begin, uint64_t end, visitor emit, void *ctx) {
    FILE *f = fopen(src->path, "rb");
    if (!f) return TEAL_IO;
    csv r = {.bounded = true, .remaining = end - begin, .input = malloc(CSV_BLOCK)};
    teal_status rc = !r.input                            ? TEAL_NO_MEMORY
                     : fseeko(f, (off_t)begin, SEEK_SET) ? TEAL_IO
                                                         : csv_rows(f, &src->spec.schema, emit, ctx, &r, NULL, 0);
    free(r.input);
    free(r.buf);
    if ((fclose(f) || r.remaining) && !rc) rc = TEAL_IO;
    return rc;
}
/* A completed file is synced before its name becomes visible. */
teal_status r_publish(const char *path, teal_status (*fill)(FILE *, void *), void *arg) {
    if (!path || !*path) return TEAL_INVALID;
    size_t n = strlen(path);
    if (n > SIZE_MAX - 16) return TEAL_INVALID;
    char *p = malloc(n + 16);
    if (!p) return TEAL_NO_MEMORY;
    memcpy(p, path, n);
    strcpy(p + n, ".tmp.XXXXXX");
    int fd = mkstemp(p);
    if (fd < 0) {
        free(p);
        return TEAL_IO;
    }
    FILE *f = fdopen(fd, "w+b");
    teal_status rc = f ? fill(f, arg) : TEAL_IO;
    if (f) {
        if (rc == TEAL_OK && (fflush(f) || fsync(fd))) rc = TEAL_IO;
        if (fclose(f) && rc == TEAL_OK) rc = TEAL_IO;
    } else close(fd);
    if (rc == TEAL_OK && link(p, path)) rc = errno == EEXIST ? TEAL_EXISTS : TEAL_IO;
    unlink(p);
    free(p);
    return rc;
}
typedef struct {
    char magic[8];
    uint64_t rows;
    teal_schema schema;
    uint32_t crc;
} pack_header;
static teal_status header(FILE *f, pack_header *h) {
    if (fread(h, 1, sizeof(*h), f) != sizeof(*h) || memcmp(h->magic, "TEALPK01", 8) ||
        teal_crc32((uint8_t *)h, offsetof(pack_header, crc)) != h->crc || !r_schema(&h->schema, true))
        return TEAL_CORRUPT;
    return TEAL_OK;
}
static bool suffix(const char *p, const char *ext) {
    size_t n = strlen(p), m = strlen(ext);
    return n >= m && !strcmp(p + n - m, ext);
}
teal_status teal_catalog_file(teal_catalog *c, const char *name, const char *path, const char *types,
                              teal_error *e) {
    if (e) *e = (teal_error){0};
    if (!path || !name || !c) return TEAL_INVALID;
    source s = {0};
    teal_status rc = TEAL_OK;
    if (!types && suffix(path, ".teal")) {
        TRY(teal_open_reader(path, &s.reader, &s.info, e));
        s.kind = R_DB;
        pair_schema(&s);
    } else if (!types && suffix(path, ".parquet")) {
        s.kind = R_PARQUET;
        rc = r_parquet(path, &s.spec.schema, NULL, NULL);
    } else {
        FILE *f = fopen(path, "rb");
        if (!f) return TEAL_IO;
        if (!types && suffix(path, ".tpack")) {
            pack_header h;
            rc = header(f, &h);
            if (!rc) {
                s.kind = R_PACK;
                s.rows = h.rows;
                s.spec.schema = h.schema;
            }
        } else {
            csv r = {0};
            rc = csv_header(f, &s.spec.schema, types, &r);
            free(r.input);
            free(r.buf);
        }
        fclose(f);
    }
    if (!rc) {
        s.path = strdup(path);
        if (!s.path) rc = TEAL_NO_MEMORY;
    }
    if (!rc) rc = r_register(c, name, &s);
    if (rc) release_source(&s);
    return rc;
}
static teal_status scan_pair(const teal_table *t, visitor emit, void *ctx, const scan_filter *filter) {
    for (size_t b = 0; b < t->blocks; b++) {
        if (filter && filter->key == 0 && outside_range(t->index + b, filter->low, filter->high)) {
            filter->stats->skipped++;
            continue;
        }
        teal_view v = view_block(t, b);
        for (size_t i = v.start; i < v.end; i++) {
            cell a[2] = {0};
            if (valid_at(v.keys, i)) a[0].as.i = v.keys.values[i];
            else a[0].is_null = 1;
            if (!valid_at(v.amounts, i)) a[1].is_null = 1;
            else {
                int64_t x = v.amounts.values[i];
                if (t->amount_type == TEAL_DOUBLE) a[1].as.real = decode_double(x);
                else if (t->amount_type == TEAL_TEXT) {
                    a[1].as.text = slot_text(x);
                    a[1].length = (uint32_t)strlen(a[1].as.text);
                } else a[1].as.i = x;
            }
            TRY(emit(ctx, a));
        }
    }
    return TEAL_OK;
}
static teal_status scan_records(FILE *f, const source *s, visitor emit, void *ctx) {
    uint64_t offset = 0, rows = s->rows;
    if (s->kind == R_PACK) {
        pack_header h;
        TRY(header(f, &h));
        if (!r_equal_schema(&h.schema, &s->spec.schema)) return TEAL_INCOMPATIBLE;
        rows = h.rows;
    }
    dtype types[TEAL_FIELDS];
    cell values[TEAL_FIELDS];
    for (unsigned i = 0; i < s->spec.schema.count; i++) types[i] = s->spec.schema.fields[i].type;
    for (uint64_t i = 0; i < rows; i++) {
        record_row *row = NULL;
        teal_status rc = s->kind == R_PACK ? r_sequential(f, &row) : r_read(s->file->fd, &offset, &row);
        if (!rc && row->serial != i) rc = TEAL_CORRUPT;
        if (!rc) rc = r_decode(row, types, (int)s->spec.schema.count, values);
        /* Native packed text retains its existing NUL-free contract. */
        for (unsigned j = 0; !rc && j < s->spec.schema.count; ++j)
            if (types[j].id == TEAL_TEXT && !values[j].is_null && memchr(values[j].as.text, 0, values[j].length))
                rc = TEAL_CORRUPT;
        if (!rc) rc = emit(ctx, values);
        free(row);
        if (rc) return rc;
    }
    if (s->kind == R_PACK) return fgetc(f) == EOF && !ferror(f) ? TEAL_OK : TEAL_CORRUPT;
    char extra;
    return pread(s->file->fd, &extra, 1, (off_t)offset) == 0 ? TEAL_OK : TEAL_CORRUPT;
}
typedef struct {
    visitor emit;
    void *context;
    const scan_filter *filter;
} pair_scan;
static teal_status segment(void *state, const teal_table *t) {
    pair_scan *scan = state;
    return scan_pair(t, scan->emit, scan->context, scan->filter);
}
teal_status r_scan(const source *s, visitor emit, void *ctx, teal_error *e, const scan_filter *filter) {
    if (s->kind == R_DB) {
        pair_scan scan = {emit, ctx, filter};
        return teal_visit_reader(s->reader, segment, &scan);
    }
    if (s->kind == R_MEMORY) return scan_pair(s->table, emit, ctx, filter);
    if (s->kind == R_STORED) return s->scan_columns(s->store, emit, ctx, filter);
    if (s->kind == R_ARROW) return r_scan_arrow(s, emit, ctx);
    if (s->kind == R_STREAM) return scan_records(NULL, s, emit, ctx);
    if (s->kind == R_PARQUET) {
        teal_schema expected = s->spec.schema;
        return r_parquet(s->path, &expected, emit, ctx);
    }
    FILE *f = fopen(s->path, "rb");
    if (!f) return TEAL_IO;
    csv r = {0};
    teal_status rc =
        s->kind == R_PACK ? scan_records(f, s, emit, ctx) : csv_scan(f, &s->spec.schema, emit, ctx, &r, e);
    free(r.input);
    free(r.buf);
    if (fclose(f) && !rc) rc = TEAL_IO;
    return rc;
}
typedef struct {
    const source *s;
    FILE *f;
    dtype types[TEAL_FIELDS];
    uint64_t n;
    teal_error *e;
} writer;
static teal_status pack_one(void *state, const cell *v) {
    writer *w = state;
    record_row *row = NULL;
    TRY(r_encode(v, w->types, (int)w->s->spec.schema.count, w->n++, &row));
    teal_status rc = r_write(w->f, row);
    free(row);
    return rc;
}
static teal_status write_pack(FILE *f, void *arg) {
    writer *w = arg;
    w->f = f;
    pack_header h = {0};
    memcpy(h.magic, "TEALPK01", 8);
    h.schema = w->s->spec.schema;
    if (fwrite(&h, 1, sizeof(h), f) != sizeof(h)) return TEAL_IO;
    for (unsigned i = 0; i < h.schema.count; i++) w->types[i] = h.schema.fields[i].type;
    TRY(r_scan(w->s, pack_one, w, w->e, NULL));
    h.rows = w->n;
    h.crc = teal_crc32((uint8_t *)&h, offsetof(pack_header, crc));
    if (fseek(f, 0, SEEK_SET) || fwrite(&h, 1, sizeof(h), f) != sizeof(h)) return TEAL_IO;
    return TEAL_OK;
}
teal_status teal_catalog_pack(const teal_catalog *c, const char *name, const char *path, teal_error *error) {
    if (error) *error = (teal_error){0};
    source *s = r_find(c, name);
    if (!s) return TEAL_BINDING;
    writer w = {.s = s, .e = error};
    return r_publish(path, write_pack, &w);
}
