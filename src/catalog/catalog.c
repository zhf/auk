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

const char *auk_catalog_error_class(auk_status status) {
    switch (status) {
    case AUK_SYNTAX: return "Parser Error";
    case AUK_BINDING: return "Binder Error";
    case AUK_CATALOG_ERROR: return "Catalog Error";
    case AUK_CONVERSION: return "Conversion Error";
    case AUK_OVERFLOW:
    case AUK_NUMERIC_RANGE: return "Out of Range Error";
    case AUK_SQL_ARGUMENT:
    case AUK_DIVIDE_BY_ZERO:
    case AUK_INPUT: return "Invalid Input Error";
    default: return auk_status_string(status);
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
    if (t.id == AUK_DECIMAL) {
        if (!decimal) return NULL;
        snprintf(decimal, 32, "DECIMAL(%u,%u)", t.precision, t.scale);
        return decimal;
    }
    return t.id < sizeof(names) / sizeof(names[0]) ? names[t.id] : NULL;
}

bool r_type(dtype t) {
    return t.id == AUK_DECIMAL ? t.precision && t.precision <= 38 && t.scale <= t.precision
                               : (t.id <= AUK_TIMESTAMP || r_integer(t) || t.id == AUK_FLOAT ||
                                  (t.id >= AUK_TIMESTAMP_TZ && t.id <= AUK_SMALLINT)) &&
                                     !t.precision && !t.scale;
}
bool r_same(dtype a, dtype b) { return a.id == b.id && a.precision == b.precision && a.scale == b.scale; }
static bool name_ok(const char *s) {
    size_t n = strnlen(s, AUK_NAME);
    return n && n < AUK_NAME && auk_valid_text(s, n);
}
bool r_schema(const auk_schema *s, bool unique) {
    if (!s || !s->count || s->count > AUK_FIELDS) return false;
    for (unsigned i = 0; i < s->count; ++i) {
        if (!r_type(s->fields[i].type) || !name_ok(s->fields[i].name)) return false;
        if (unique)
            for (unsigned j = 0; j < i; ++j)
                if (!strcasecmp(s->fields[i].name, s->fields[j].name)) return false;
    }
    return true;
}
bool r_equal_schema(const auk_schema *s, const auk_schema *t) {
    if (s->count != t->count) return false;
    for (unsigned i = 0; i < s->count; ++i)
        if (strcmp(s->fields[i].name, t->fields[i].name) || !r_same(s->fields[i].type, t->fields[i].type))
            return false;
    return true;
}
auk_status r_float(double value, cell *out) {
    if (!isfinite(value) || value > FLT_MAX || value < -FLT_MAX) return AUK_NUMERIC_RANGE;
    *out = (cell){.as.real = (float)value};
    return AUK_OK;
}
auk_status r_valid(dtype t, cell x) {
    if (!r_type(t) || x.is_null > 1) return AUK_INVALID;
    if (x.is_null) return AUK_OK;
    switch (t.id) {
    case AUK_SQLNULL: return AUK_INPUT;
    case AUK_SMALLINT: return x.as.i >= INT16_MIN && x.as.i <= INT16_MAX ? AUK_OK : AUK_OVERFLOW;
    case AUK_TIME: return x.as.i >= 0 && x.as.i < INT64_C(86400000000) ? AUK_OK : AUK_INPUT;
    case AUK_INTEGER: return x.as.i >= INT32_MIN && x.as.i <= INT32_MAX ? AUK_OK : AUK_OVERFLOW;
    case AUK_HUGEINT: {
        __int128 v;
        return r_parse_wide(x.as.text, x.length, &v) ? AUK_OK : AUK_INPUT;
    }
    case AUK_FLOAT: {
        cell narrowed;
        return !r_float(x.as.real, &narrowed) && narrowed.as.real == x.as.real ? AUK_OK : AUK_NUMERIC_RANGE;
    }
    case AUK_TIMESTAMP_TZ: return auk_valid_time(AUK_TIMESTAMP, x.as.i) ? AUK_OK : AUK_INPUT;
    case AUK_DOUBLE: return isfinite(x.as.real) ? AUK_OK : AUK_NUMERIC_RANGE;
    case AUK_TEXT: return auk_valid_text(x.as.text, x.length) ? AUK_OK : AUK_INPUT;
    case AUK_BOOLEAN: return x.as.i == 0 || x.as.i == 1 ? AUK_OK : AUK_INPUT;
    case AUK_DATE:
    case AUK_TIMESTAMP: return auk_valid_time((auk_type)t.id, x.as.i) ? AUK_OK : AUK_INPUT;
    case AUK_DECIMAL: {
        if (r_wide_decimal(t)) {
            __int128 v;
            if (!r_parse_wide(x.as.text, x.length, &v)) return AUK_INPUT;
            __int128 limit = r_pow128(t.precision);
            return v > -limit && v < limit ? AUK_OK : AUK_OVERFLOW;
        }
        int64_t lim = r_power(t.precision);
        return x.as.i > -lim && x.as.i < lim ? AUK_OK : AUK_OVERFLOW;
    }
    default: return AUK_OK;
    }
}
int r_compare(cell a, cell b, dtype t) {
    if (a.is_null || b.is_null) return (int)a.is_null - (int)b.is_null;
    if (t.id == AUK_HUGEINT || r_wide_decimal(t)) {
        __int128 x = r_wide(a, t), y = r_wide(b, t);
        return (x > y) - (x < y);
    }
    if (t.id == AUK_TEXT) {
        int cmp = memcmp(a.as.text, b.as.text, a.length < b.length ? a.length : b.length);
        return cmp ? (cmp > 0 ? 1 : -1) : (a.length > b.length) - (a.length < b.length);
    }
    if (r_real(t)) return (a.as.real > b.as.real) - (a.as.real < b.as.real);
    return (a.as.i > b.as.i) - (a.as.i < b.as.i);
}
auk_status auk_dtype_parse(const char *spec, dtype *out) {
    if (!spec || !out) return AUK_INVALID;
    for (int i = 0; i <= AUK_TIMESTAMP; ++i)
        if (!strcasecmp(spec, auk_type_name((auk_type)i))) {
            *out = KIND(i);
            return AUK_OK;
        }
    if (!strcasecmp(spec, "integer") || !strcasecmp(spec, "int") || !strcasecmp(spec, "int32")) {
        *out = KIND(AUK_INTEGER);
        return AUK_OK;
    }
    if (!strcasecmp(spec, "hugeint") || !strcasecmp(spec, "int128")) {
        *out = KIND(AUK_HUGEINT);
        return AUK_OK;
    }
    if (!strcasecmp(spec, "float") || !strcasecmp(spec, "real") || !strcasecmp(spec, "float4")) {
        *out = KIND(AUK_FLOAT);
        return AUK_OK;
    }
    if (!strcasecmp(spec, "timestamptz")) {
        *out = KIND(AUK_TIMESTAMP_TZ);
        return AUK_OK;
    }
    if (!strcasecmp(spec, "varchar")) {
        *out = KIND(AUK_TEXT);
        return AUK_OK;
    }
    if (!strncasecmp(spec, "decimal(", 8)) {
        const char *p = spec + 8;
        int a = 0, b = 0;
        if (*p < '0' || *p > '9') return AUK_INPUT;
        while (*p >= '0' && *p <= '9') {
            a = 10 * a + *p++ - '0';
            if (a > 18) return AUK_INPUT;
        }
        if (*p++ != ',' || *p < '0' || *p > '9') return AUK_INPUT;
        while (*p >= '0' && *p <= '9') {
            b = 10 * b + *p++ - '0';
            if (b > a) return AUK_INPUT;
        }
        if (a && !strcmp(p, ")")) {
            *out = (dtype){AUK_DECIMAL, (uint8_t)a, (uint8_t)b};
            return AUK_OK;
        }
    }
    return AUK_INPUT;
}
/* CSV slices need not be NUL terminated. Callers validate the type and
 * the CSV lexer rejects embedded zero bytes before conversion. */
static auk_status parse_span(dtype t, const char *p, size_t n, cell *out) {
    *out = (cell){.is_null = p == NULL};
    if (!p) return AUK_OK;
    switch (t.id) {
    case AUK_HUGEINT:
        if (n > 40) return AUK_OVERFLOW;
        out->as.text = p;
        out->length = (uint32_t)n;
        break;
    case AUK_TEXT:
        if (n > AUK_MAX_TEXT) return AUK_RESOURCE_LIMIT;
        out->as.text = p;
        out->length = (uint32_t)n;
#ifdef AUK_AGENT
        if (ag_active()) return auk_valid_utf8(p, n) ? AUK_OK : AUK_INPUT;
#endif
        return auk_valid_text(p, n) ? AUK_OK : AUK_INPUT;
    case AUK_SMALLINT:
    case AUK_INTEGER:
    case AUK_BIGINT:
        if (!auk_parse_i64(p, n, &out->as.i)) return AUK_INPUT;
        if (t.id == AUK_SMALLINT) return r_valid(t, *out);
        if (t.id == AUK_INTEGER && (out->as.i < INT32_MIN || out->as.i > INT32_MAX)) return AUK_OVERFLOW;
        return AUK_OK;
    case AUK_TIMESTAMP_TZ: return auk_parse_temporal(AUK_TIMESTAMP, p, n, &out->as.i);
    case AUK_FLOAT:
    case AUK_DOUBLE:
        if (!parse_real(p, n, &out->as.real)) return AUK_INPUT;
        if (t.id == AUK_FLOAT) {
            /* The input grammar was checked above. Convert directly to
             * binary32 to avoid double rounding and accept FLT_MAX text. */
            char text[96];
            if (n >= sizeof(text)) return AUK_INPUT;
            memcpy(text, p, n);
            text[n] = 0;
            out->as.real = strtof(text, NULL);
        }
        break;
    case AUK_BOOLEAN:
        if (n == 4 && !strncasecmp(p, "true", 4)) out->as.i = 1;
        else if (n != 5 || strncasecmp(p, "false", 5)) return AUK_INPUT;
        break;
    case AUK_DECIMAL: {
        /* This borrowing API cannot allocate a coefficient span. Wide SQL
         * literals and casts use r_cast with caller-owned scratch space. */
        if (r_wide_decimal(t)) return AUK_INCOMPATIBLE;
        const char *end = p + n;
        bool neg = n && *p == '-';
        p += neg;
        if (p == end || *p < '0' || *p > '9') return AUK_INPUT;
        int scale = -1;
        int64_t v = 0;
        for (; p < end; p++) {
            if (*p == '.' && scale < 0) {
                scale = 0;
                continue;
            }
            if (*p < '0' || *p > '9') return AUK_INPUT;
            if (v >= INT64_C(100000000000000000)) return AUK_OVERFLOW;
            v = 10 * v + *p - '0';
            if (scale >= 0 && ++scale > t.scale) return AUK_INPUT;
        }
        if (!scale) return AUK_INPUT;
        if (scale < 0) scale = 0;
        while (scale++ < t.scale) {
            if (v >= INT64_C(100000000000000000)) return AUK_OVERFLOW;
            v *= 10;
        }
        out->as.i = neg ? -v : v;
        return v < r_power(t.precision) ? AUK_OK : AUK_OVERFLOW;
    }
    default: return auk_parse_temporal((auk_type)t.id, p, n, &out->as.i);
    }
    return r_valid(t, *out);
}
auk_status auk_datum_parse(dtype t, const char *p, cell *out) {
    if (!r_type(t) || !out) return AUK_INVALID;
    return parse_span(t, p, p ? strlen(p) : 0, out);
}
source *r_find(const auk_catalog *c, const char *name) {
    if (c && name)
        for (int i = 0; i < c->n; i++)
            if (!strcasecmp(c->entries[i].spec.name, name)) return (source *)&c->entries[i];
    return NULL;
}
auk_status r_register(auk_catalog *c, const char *name, source *s) {
    if (!c || !name || !name_ok(name) || r_find(c, name) || !r_schema(&s->spec.schema, true)) return AUK_BINDING;
#ifdef AUK_AGENT
    if (c->n >= R_TABLES + (s->kind == R_META ? 2 : 0)) return AUK_RESOURCE_LIMIT;
#else
    if (c->n == R_TABLES) return AUK_RESOURCE_LIMIT;
#endif
    strcpy(s->spec.name, name);
    c->entries[c->n++] = *s;
    return AUK_OK;
}
auk_status auk_catalog_create(auk_catalog **out) {
    if (!out) return AUK_INVALID;
    *out = calloc(1, sizeof(auk_catalog));
    return *out ? AUK_OK : AUK_NO_MEMORY;
}
static void release_source(source *s) {
    df_release(s->duck);
    free(s->path);
    if (s->file) r_drop(s->file);
    auk_db_close(s->reader);
}
/* Internal mutators hold the catalog write lock. Stored row buffers belong
 * to their registrant. File handles and paths belong to the catalog. */
void r_remove_source(auk_catalog *c, size_t slot) {
    if (!c || slot >= (size_t)c->n) return;
    size_t last = (size_t)--c->n;
    release_source(c->entries + slot);
    if (slot != last) c->entries[slot] = c->entries[last];
    c->entries[last] = (source){0};
}

void auk_catalog_destroy(auk_catalog *c) {
    if (c)
        for (int i = 0; i < c->n; ++i) release_source(c->entries + i);
    free(c);
}
const auk_schema *auk_catalog_schema(const auk_catalog *c, const char *name) {
    source *s = r_find(c, name);
    return s ? &s->spec.schema : NULL;
}
auk_status auk_catalog_info(const auk_catalog *c, const char *name, auk_storage_info *info) {
    source *s = r_find(c, name);
    if (!s || !info || !s->reader) return AUK_INVALID;
    *info = s->info;
    return AUK_OK;
}
static void pair_schema(source *s) {
    auk_schema *t = &s->spec.schema;
    t->count = 2;
    strcpy(t->fields[0].name, "event_id");
    strcpy(t->fields[1].name, "amount");
    t->fields[1].type = KIND(s->reader ? s->info.amount_type : s->table->amount_type);
}
auk_status auk_catalog_table(auk_catalog *c, const char *name, const auk_table *table) {
    if (!table || table->disk) return AUK_INVALID;
    source s = {.kind = R_MEMORY, .table = table};
    pair_schema(&s);
    return r_register(c, name, &s);
}

typedef struct {
    char *buf;
    unsigned char *input;
    size_t pos, end;
    uint64_t remaining;
    size_t cap, n, offset[AUK_FIELDS], length[AUK_FIELDS];
    bool missing[AUK_FIELDS];
    unsigned fields;
    bool bounded;
#ifdef AUK_AGENT
    bool allow_nul;
#endif
} csv;
enum { CSV_BLOCK = 65536 };
_Static_assert(CSV_BLOCK <= AUK_MAX_TEXT, "borrowed fields must fit the text limit");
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

static auk_status csv_record(FILE *f, csv *r) {
#ifdef AUK_AGENT
    const bool allow_nul = r->allow_nul;
#else
    const bool allow_nul = false;
#endif
    r->n = 0;
    r->fields = 0;
    int ch = csv_byte(f, r);
    if (ch == EOF) return ferror(f) ? AUK_IO : AUK_OK;
    for (;;) {
        if (r->fields >= AUK_FIELDS) return AUK_RESOURCE_LIMIT;
        size_t start = r->offset[r->fields] = r->n;
        bool quoted = ch == '"';
        if (quoted) ch = csv_byte(f, r);
        for (;;) {
            if (quoted && ch == '"') {
                ch = csv_byte(f, r);
                if (ch != '"') break;
            } else if (!quoted && (ch == ',' || ch == '\r' || ch == '\n' || ch == EOF)) break;
            else if (ch == EOF || (!ch && !allow_nul) || ch == '"') return AUK_INPUT;
            if (r->n - start >= AUK_MAX_TEXT) return AUK_RESOURCE_LIMIT;
            if (r->n + 1 >= r->cap) {
                size_t cap = r->cap ? 2 * r->cap : 256;
                if (cap > AG_LIMIT(SIZE_MAX)) return AUK_RESOURCE_LIMIT;
                char *p = realloc(r->buf, cap);
                if (!p) return AUK_NO_MEMORY;
                r->buf = p;
                r->cap = cap;
            }
            r->buf[r->n++] = (char)ch;
            ch = csv_byte(f, r);
        }
        r->length[r->fields] = r->n - start;
        r->missing[r->fields++] = !quoted && start == r->n;
        if (r->n == r->cap) {
            if (r->cap + 256 > AG_LIMIT(SIZE_MAX)) return AUK_RESOURCE_LIMIT;
            char *p = realloc(r->buf, r->cap + 256);
            if (!p) return AUK_NO_MEMORY;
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
            if (ch != '\n') return AUK_INPUT;
        }
        if (ch != '\n' && ch != EOF) return AUK_INPUT;
        return ferror(f) ? AUK_IO : AUK_OK;
    }
}
static auk_status csv_header(FILE *f, auk_schema *s, const char *spec, csv *r) {
    r->input = malloc(CSV_BLOCK);
    if (!r->input) return AUK_NO_MEMORY;
    TRY(csv_record(f, r));
    if (!r->fields) return AUK_INPUT;
    s->count = r->fields;
    for (unsigned i = 0; i < r->fields; i++) {
        const char *name = r->buf + r->offset[i];
        if (!name_ok(name)) return AUK_INPUT;
        strcpy(s->fields[i].name, name);
        if (spec) {
            const char *end = spec;
            int depth = 0;
            while (*end && (*end != ',' || depth)) {
                if (*end == '(') depth++;
                else if (*end == ')') depth--;
                end++;
            }
            if (end - spec >= 64 || (*end != 0) != (i + 1 < r->fields)) return AUK_INPUT;
            char buf[64];
            memcpy(buf, spec, (size_t)(end - spec));
            buf[end - spec] = 0;
            TRY(auk_dtype_parse(buf, &s->fields[i].type));
            spec = end + (*end != 0);
        }
    }
    return r_schema(s, true) ? AUK_OK : AUK_BINDING;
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
    if (type.id == AUK_DECIMAL) {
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
    } else if (type.id == AUK_INTEGER && n > (int64_t)INT32_MAX + neg) return NULL;
    *v = (cell){.as.i = neg ? -n : n};
    return p;
}

/* Borrow a complete row and consume simple fields once. Commit the
 * cursor only after validating every field and the record terminator.
 * Otherwise the general reader handles quoting, split records, large
 * numbers and diagnostics from the original record position. */
static bool csv_slices(csv *r, const auk_schema *s, cell *values) {
    const unsigned char *p = r->input + r->pos, *end = r->input + r->end;
    for (unsigned i = 0; i < s->count; i++) {
        if (p == end) return false;
        dtype type = s->fields[i].type;
        cell *v = values + i;
        if (*p == ',' || *p == '\n' || *p == '\r') {
            *v = (cell){.is_null = true};
        } else if (end - p >= 21 && (type.id == AUK_BIGINT || type.id == AUK_INTEGER ||
                                     (type.id == AUK_DECIMAL && type.precision <= 18))) {
            p = csv_number(p, type, v);
            if (!p) return false;
        } else if (type.id == AUK_DATE && end - p >= 11) {
            *v = (cell){0};
            if (!auk_iso_day((const char *)p, &v->as.i)) return false;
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
            if (type.id == AUK_TEXT && high < 128) *v = (cell){.as.text = text, .length = (uint32_t)(p - start)};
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

static auk_status csv_rows(FILE *f, const auk_schema *s, visitor emit, void *ctx, csv *r, auk_error *e,
                           size_t limit) {
#ifdef AUK_AGENT
    r->allow_nul = ag_active();
#endif
    for (size_t n = 2;; ++n) {
        cell values[AUK_FIELDS];
        if (!csv_slices(r, s, values)) {
            auk_status rc = csv_record(f, r);
            if (rc != AUK_OK || (r->fields && r->fields != s->count)) {
                if (e) e->row = n;
                return rc == AUK_OK ? AUK_INPUT : rc;
            }
            if (!r->fields) return AUK_OK;
            for (unsigned i = 0; i < r->fields; i++) {
                rc = parse_span(s->fields[i].type, r->missing[i] ? NULL : r->buf + r->offset[i], r->length[i],
                                values + i);
                if (rc != AUK_OK) {
                    if (e) {
                        e->row = n;
                        e->field = i + 1;
                    }
                    return rc;
                }
            }
        }
        TRY(emit(ctx, values));
        if (limit && n - 1 == limit) return AUK_OK;
    }
}
static auk_status csv_scan(FILE *f, const auk_schema *s, visitor emit, void *ctx, csv *r, auk_error *e) {
    auk_schema actual = *s;
    TRY(csv_header(f, &actual, NULL, r));
    if (!r_equal_schema(s, &actual)) return AUK_INCOMPATIBLE;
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
    auk_schema actual = src->spec.schema;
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

auk_status r_csv_range(const source *src, uint64_t begin, uint64_t end, visitor emit, void *ctx) {
    FILE *f = fopen(src->path, "rb");
    if (!f) return AUK_IO;
    csv r = {.bounded = true, .remaining = end - begin, .input = malloc(CSV_BLOCK)};
    auk_status rc = !r.input                            ? AUK_NO_MEMORY
                    : fseeko(f, (off_t)begin, SEEK_SET) ? AUK_IO
                                                        : csv_rows(f, &src->spec.schema, emit, ctx, &r, NULL, 0);
    free(r.input);
    free(r.buf);
    if ((fclose(f) || r.remaining) && !rc) rc = AUK_IO;
    return rc;
}
/* A completed file is synced before its name becomes visible. */
auk_status r_publish(const char *path, auk_status (*fill)(FILE *, void *), void *arg) {
    if (!path || !*path) return AUK_INVALID;
    size_t n = strlen(path);
    if (n > SIZE_MAX - 16) return AUK_INVALID;
    char *p = malloc(n + 16);
    if (!p) return AUK_NO_MEMORY;
    memcpy(p, path, n);
    strcpy(p + n, ".tmp.XXXXXX");
    int fd = mkstemp(p);
    if (fd < 0) {
        free(p);
        return AUK_IO;
    }
    FILE *f = fdopen(fd, "w+b");
    auk_status rc = f ? fill(f, arg) : AUK_IO;
    if (f) {
        if (rc == AUK_OK && (fflush(f) || fsync(fd))) rc = AUK_IO;
        if (fclose(f) && rc == AUK_OK) rc = AUK_IO;
    } else close(fd);
    if (rc == AUK_OK && link(p, path)) rc = errno == EEXIST ? AUK_EXISTS : AUK_IO;
    unlink(p);
    free(p);
    return rc;
}
typedef struct {
    char magic[8];
    uint64_t rows;
    auk_schema schema;
    uint32_t crc;
} pack_header;
static auk_status header(FILE *f, pack_header *h) {
    if (fread(h, 1, sizeof(*h), f) != sizeof(*h) || memcmp(h->magic, "AUK_PK01", 8) ||
        auk_crc32((uint8_t *)h, offsetof(pack_header, crc)) != h->crc || !r_schema(&h->schema, true))
        return AUK_CORRUPT;
    return AUK_OK;
}
static bool suffix(const char *p, const char *ext) {
    size_t n = strlen(p), m = strlen(ext);
    return n >= m && !strcmp(p + n - m, ext);
}
auk_status auk_catalog_file(auk_catalog *c, const char *name, const char *path, const char *types, auk_error *e) {
    if (e) *e = (auk_error){0};
    if (!path || !name || !c) return AUK_INVALID;
    source s = {0};
    auk_status rc = AUK_OK;
    if (!types && suffix(path, ".auk")) {
        TRY(auk_open_reader(path, &s.reader, &s.info, e));
        s.kind = R_DB;
        pair_schema(&s);
    } else if (!types && suffix(path, ".parquet")) {
        s.kind = R_PARQUET;
        rc = r_parquet(path, &s.spec.schema, NULL, NULL);
    } else {
        FILE *f = AG_FILE(path);
        if (!f) return AUK_IO;
        if (!types && suffix(path, ".aukpack")) {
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
        if (!s.path) rc = AUK_NO_MEMORY;
    }
    if (!rc) rc = r_register(c, name, &s);
    if (rc) release_source(&s);
    return rc;
}
static auk_status scan_pair(const auk_table *t, visitor emit, void *ctx, const scan_filter *filter) {
    for (size_t b = 0; b < t->blocks; b++) {
        if (filter && filter->key == 0 && outside_range(t->index + b, filter->low, filter->high)) {
            filter->stats->skipped++;
            continue;
        }
        auk_view v = view_block(t, b);
        for (size_t i = v.start; i < v.end; i++) {
            cell a[2] = {0};
            if (valid_at(v.keys, i)) a[0].as.i = v.keys.values[i];
            else a[0].is_null = 1;
            if (!valid_at(v.amounts, i)) a[1].is_null = 1;
            else {
                int64_t x = v.amounts.values[i];
                if (t->amount_type == AUK_DOUBLE) a[1].as.real = decode_double(x);
                else if (t->amount_type == AUK_TEXT) {
                    a[1].as.text = slot_text(x);
                    a[1].length = (uint32_t)strlen(a[1].as.text);
                } else a[1].as.i = x;
            }
            TRY(emit(ctx, a));
        }
    }
    return AUK_OK;
}
static auk_status scan_records(FILE *f, const source *s, visitor emit, void *ctx) {
    uint64_t offset = 0, rows = s->rows;
    if (s->kind == R_PACK) {
        pack_header h;
        TRY(header(f, &h));
        if (!r_equal_schema(&h.schema, &s->spec.schema)) return AUK_INCOMPATIBLE;
        rows = h.rows;
    }
    dtype types[AUK_FIELDS];
    cell values[AUK_FIELDS];
    for (unsigned i = 0; i < s->spec.schema.count; i++) types[i] = s->spec.schema.fields[i].type;
    for (uint64_t i = 0; i < rows; i++) {
        record_row *row = NULL;
        auk_status rc = s->kind == R_PACK ? r_sequential(f, &row) : r_read(s->file->fd, &offset, &row);
        if (!rc && row->serial != i) rc = AUK_CORRUPT;
        if (!rc) rc = r_decode(row, types, (int)s->spec.schema.count, values);
        /* Native packed text retains its existing NUL-free contract. */
        for (unsigned j = 0; !rc && j < s->spec.schema.count; ++j)
            if (types[j].id == AUK_TEXT && !values[j].is_null && memchr(values[j].as.text, 0, values[j].length))
                rc = AUK_CORRUPT;
        if (!rc) rc = emit(ctx, values);
        free(row);
        if (rc) return rc;
    }
    if (s->kind == R_PACK) return fgetc(f) == EOF && !ferror(f) ? AUK_OK : AUK_CORRUPT;
    char extra;
    return pread(s->file->fd, &extra, 1, (off_t)offset) == 0 ? AUK_OK : AUK_CORRUPT;
}
typedef struct {
    visitor emit;
    void *context;
    const scan_filter *filter;
} pair_scan;
static auk_status segment(void *state, const auk_table *t) {
    pair_scan *scan = state;
    return scan_pair(t, scan->emit, scan->context, scan->filter);
}
auk_status r_scan(const source *s, visitor emit, void *ctx, auk_error *e, const scan_filter *filter) {
    if (s->kind == R_DUCKFILE) return df_visit(s, emit, ctx, e, filter);
#ifdef AUK_AGENT
    if (s->kind == R_META) return ag_metadata(s, emit, ctx);
    if (s->kind == R_KEPT) return ag_kept_scan(s, emit, ctx);
#endif
    if (s->kind == R_DB) {
        pair_scan scan = {emit, ctx, filter};
        return auk_visit_reader(s->reader, segment, &scan);
    }
    if (s->kind == R_MEMORY) return scan_pair(s->table, emit, ctx, filter);
    if (s->kind == R_STORED) return s->scan_columns(s->store, emit, ctx, filter);
    if (s->kind == R_ARROW) return r_scan_arrow(s, emit, ctx);
    if (s->kind == R_STREAM) return scan_records(NULL, s, emit, ctx);
    if (s->kind == R_PARQUET) {
        auk_schema expected = s->spec.schema;
        return r_parquet(s->path, &expected, emit, ctx);
    }
    FILE *f = AG_FILE(s->path);
    if (!f) return AUK_IO;
    csv r = {0};
    auk_status rc =
        s->kind == R_PACK ? scan_records(f, s, emit, ctx) : csv_scan(f, &s->spec.schema, emit, ctx, &r, e);
    free(r.input);
    free(r.buf);
    if (fclose(f) && !rc) rc = AUK_IO;
    return rc;
}
typedef struct {
    const source *s;
    FILE *f;
    dtype types[AUK_FIELDS];
    uint64_t n;
    auk_error *e;
} writer;
static auk_status pack_one(void *state, const cell *v) {
    writer *w = state;
    record_row *row = NULL;
    TRY(r_encode(v, w->types, (int)w->s->spec.schema.count, w->n++, &row));
    auk_status rc = r_write(w->f, row);
    free(row);
    return rc;
}
static auk_status write_pack(FILE *f, void *arg) {
    writer *w = arg;
    w->f = f;
    pack_header h = {0};
    memcpy(h.magic, "AUK_PK01", 8);
    h.schema = w->s->spec.schema;
    if (fwrite(&h, 1, sizeof(h), f) != sizeof(h)) return AUK_IO;
    for (unsigned i = 0; i < h.schema.count; i++) w->types[i] = h.schema.fields[i].type;
    TRY(r_scan(w->s, pack_one, w, w->e, NULL));
    h.rows = w->n;
    h.crc = auk_crc32((uint8_t *)&h, offsetof(pack_header, crc));
    if (fseek(f, 0, SEEK_SET) || fwrite(&h, 1, sizeof(h), f) != sizeof(h)) return AUK_IO;
    return AUK_OK;
}
auk_status auk_catalog_pack(const auk_catalog *c, const char *name, const char *path, auk_error *error) {
    if (error) *error = (auk_error){0};
    source *s = r_find(c, name);
    if (!s) return AUK_BINDING;
    writer w = {.s = s, .e = error};
    return r_publish(path, write_pack, &w);
}
