#include "agent.h"
#include "parquet.h"

/* CSV uses an unquoted empty field for NULL. Quote all text, including
 * empty strings, and keep byte lengths independent of NUL termination. */
static auk_status quoted(agent *a, const char *s, size_t n) {
    TRY(ag_bytes(a, "\"", 1));
    while (n) {
        const char *q = memchr(s, '"', n);
        size_t k = q ? (size_t)(q - s) + 1 : n;
        TRY(ag_bytes(a, s, k));
        if (q) TRY(ag_bytes(a, "\"", 1));
        s += k;
        n -= k;
    }
    return ag_bytes(a, "\"", 1);
}

static auk_status csv(agent *a, auk_output *o, uint64_t *rows) {
    const auk_schema *schema = auk_output_schema(o);
    const cell *row = NULL;
    for (;;) {
        for (unsigned j = 0; j < schema->count; j++) {
            if (j) TRY(ag_bytes(a, ",", 1));
            const auk_field *field = schema->fields + j;
            if (!row) TRY(quoted(a, field->name, strlen(field->name)));
            else if (!row[j].is_null) {
                cell x = row[j];
                if (field->type.id == AUK_TEXT) TRY(quoted(a, x.as.text, x.length));
                else {
                    char buf[R_SCRATCH];
                    cell v;
                    TRY(r_cast(x, field->type, KIND(AUK_TEXT), &v, buf, true));
                    TRY(ag_bytes(a, v.as.text, v.length));
                }
            }
        }
        TRY(ag_bytes(a, "\n", 1));
        TRY(auk_output_next(o, &row));
        if (!row) return AUK_OK;
        ++*rows;
    }
}

/* Flat Parquet, uncompressed PLAIN data pages. Each row group has one
 * page per column. Only the footer descriptors survive a group flush. */
enum { GROUP_ROWS = 2048 };
typedef struct {
    uint8_t *data;
    size_t n, capacity;
    size_t *available;
    bool failed;
} buffer;
typedef struct {
    buffer values;
    uint8_t valid[GROUP_ROWS / 8];
    unsigned present;
} column;
typedef struct {
    const auk_schema *schema;
    size_t available;
    buffer groups;
    column cols[AUK_FIELDS];
    unsigned n, count;
} parquet;

static void append(buffer *b, const void *p, size_t n) {
    if (!n || b->failed) return;
    if (n > UINT32_MAX - b->n) {
        b->failed = true;
        return;
    }
    if (b->n + n > b->capacity) {
        size_t capacity = b->capacity ? b->capacity * 2 : 128;
        if (capacity < b->n + n) capacity = b->n + n;
        if (!b->available || capacity - b->capacity > *b->available) {
            b->failed = true;
            return;
        }
        uint8_t *data = realloc(b->data, capacity);
        if (!data) {
            b->failed = true;
            return;
        }
        *b->available -= capacity - b->capacity;
        b->data = data;
        b->capacity = capacity;
    }
    memcpy(b->data + b->n, p, n);
    b->n += n;
}

static void byte(buffer *b, unsigned v) {
    uint8_t x = (uint8_t)v;
    append(b, &x, 1);
}
static void varint(buffer *b, uint64_t v) {
    while (v >= 128) {
        byte(b, 128 | (v & 127));
        v >>= 7;
    }
    byte(b, (unsigned)v);
}
static void field(buffer *b, unsigned delta, unsigned type) { byte(b, delta * 16 + type); }
static void number(buffer *b, unsigned delta, unsigned type, uint64_t positive) {
    field(b, delta, type);
    varint(b, positive * 2);
}
static void list(buffer *b, unsigned type, unsigned n) {
    field(b, 1, PQ_LIST);
    byte(b, ((n >= 15 ? 15 : n) << 4) | type);
    if (n >= 15) varint(b, n);
}
static void string(buffer *b, const char *s) {
    size_t n = strlen(s);
    varint(b, n);
    append(b, s, n);
}

static int physical(dtype t) {
    switch (t.id) {
    case AUK_BOOLEAN: return 0;
    case AUK_INTEGER:
    case AUK_SMALLINT:
    case AUK_DATE: return 1;
    case AUK_TIMESTAMP_NS:
    case AUK_TIMESTAMP:
    case AUK_TIMESTAMP_TZ:
    case AUK_TIME:
    case AUK_BIGINT: return 2;
    case AUK_FLOAT: return 4;
    case AUK_DOUBLE: return 5;
    case AUK_TEXT: return 6;
    case AUK_DECIMAL: return t.precision <= 18 ? 2 : 7;
    case AUK_HUGEINT: return 7;
    default: return -1;
    }
}
static void schema_column(buffer *b, const auk_field *f) {
    dtype t = f->type;
    int kind = physical(t);
    number(b, 1, PQ_I32, kind);
    if (kind == 7) number(b, 1, PQ_I32, 16);
    number(b, kind == 7 ? 1 : 2, PQ_I32, 1); /* OPTIONAL */
    field(b, 1, PQ_BINARY);
    string(b, f->name);
    if (t.id == AUK_DECIMAL || t.id == AUK_HUGEINT) {
        number(b, 2, PQ_I32, 5);
        number(b, 1, PQ_I32, t.scale);
        number(b, 1, PQ_I32, t.id == AUK_HUGEINT ? 38 : t.precision);
    } else if (t.id == AUK_TIMESTAMP || t.id == AUK_TIMESTAMP_TZ || t.id == AUK_TIMESTAMP_NS || t.id == AUK_TIME) {
        field(b, 6, PQ_STRUCT);
        field(b, t.id == AUK_TIME ? 7 : 8, PQ_STRUCT);
        field(b, 1, t.id == AUK_TIMESTAMP_TZ ? PQ_TRUE : PQ_FALSE);
        field(b, 1, PQ_STRUCT);
        field(b, t.id == AUK_TIMESTAMP_NS ? 3 : 2, PQ_STRUCT);
        for (int k = 0; k < 4; k++) byte(b, 0);
    } else if (t.id == AUK_TEXT || t.id == AUK_DATE || t.id == AUK_SMALLINT)
        number(b, 2, PQ_I32, t.id == AUK_TEXT ? 0 : t.id == AUK_DATE ? 6 : 16);
    byte(b, 0);
}

static auk_status plain(column *c, dtype t, cell x, unsigned i) {
    if (x.is_null) return AUK_OK;
    buffer *b = &c->values;
    c->valid[i / 8] |= (uint8_t)(1u << (i % 8));
    switch (physical(t)) {
    case 0:
        if (!(c->present % 8)) byte(b, 0);
        if (!b->failed && x.as.i) b->data[b->n - 1] |= (uint8_t)(1u << (c->present % 8));
        break;
    case 1: {
        int32_t v = (int32_t)x.as.i;
        append(b, &v, 4);
        break;
    }
    case 2: append(b, &x.as.i, 8); break;
    case 4: {
        float v = (float)x.as.real;
        append(b, &v, 4);
        break;
    }
    case 5: append(b, &x.as.real, 8); break;
    case 6:
        append(b, &x.length, 4);
        append(b, x.as.text, x.length);
        break;
    case 7: {
        if (t.id == AUK_HUGEINT && x.length - (x.as.text[0] == '-') > 38) return AUK_OVERFLOW;
        unsigned __int128 v = (unsigned __int128)r_wide(x, t);
        for (int k = 15; k >= 0; k--) byte(b, (unsigned)(v >> (8 * k)));
        break;
    }
    default: return AUK_INCOMPATIBLE;
    }
    c->present++;
    return b->failed ? AUK_RESOURCE_LIMIT : AUK_OK;
}

static auk_status group(agent *a, parquet *p) {
    buffer *meta = &p->groups;
    uint64_t begin = ag_position(a);
    list(meta, PQ_STRUCT, p->schema->count);
    bool release = p->available < a->policy->memory_bytes / 3;
    for (unsigned i = 0; i < p->schema->count; i++) {
        column *c = p->cols + i;
        const auk_field *f = p->schema->fields + i;
        uint64_t at = ag_position(a);
        uint8_t head[96], run[12];
        buffer h = {.data = head, .capacity = sizeof(head)}, levels = {.data = run, .capacity = sizeof(run)};
        unsigned bits = (p->n + 7) / 8;
        varint(&levels, 2 * bits + 1); /* bit-packed definition levels */
        uint32_t n = (uint32_t)levels.n + bits;
        uint64_t size = 4 + n + c->values.n;
        if (size > INT32_MAX) return AUK_RESOURCE_LIMIT;
        number(&h, 1, PQ_I32, 0);
        number(&h, 1, PQ_I32, size);
        number(&h, 1, PQ_I32, size);
        field(&h, 2, PQ_STRUCT);
        number(&h, 1, PQ_I32, p->n);
        number(&h, 1, PQ_I32, 0);
        number(&h, 1, PQ_I32, 3);
        number(&h, 1, PQ_I32, 3);
        byte(&h, 0);
        byte(&h, 0);
        if (h.failed || levels.failed) return AUK_RESOURCE_LIMIT;
        TRY(ag_bytes(a, head, h.n));
        TRY(ag_bytes(a, &n, 4));
        TRY(ag_bytes(a, run, levels.n));
        TRY(ag_bytes(a, c->valid, bits));
        TRY(ag_bytes(a, c->values.data, c->values.n));
        uint64_t bytes = ag_position(a) - at;
        number(meta, 2, PQ_I64, at);
        field(meta, 1, PQ_STRUCT);
        number(meta, 1, PQ_I32, physical(f->type));
        list(meta, PQ_I32, 2);
        varint(meta, 0);
        varint(meta, 6);
        list(meta, PQ_BINARY, 1);
        string(meta, f->name);
        number(meta, 1, PQ_I32, 0);
        number(meta, 1, PQ_I64, p->n);
        number(meta, 1, PQ_I64, bytes);
        number(meta, 1, PQ_I64, bytes);
        number(meta, 2, PQ_I64, at);
        byte(meta, 0);
        byte(meta, 0);
        if (release) {
            p->available += c->values.capacity;
            free(c->values.data);
            c->values = (buffer){.available = &p->available};
        }
        c->values.n = 0;
        c->present = 0;
        memset(c->valid, 0, bits);
    }
    number(meta, 1, PQ_I64, ag_position(a) - begin);
    number(meta, 1, PQ_I64, p->n);
    byte(meta, 0);
    p->n = 0;
    p->count++;
    return meta->failed ? AUK_RESOURCE_LIMIT : AUK_OK;
}

static auk_status write_parquet(agent *a, auk_output *o, parquet *p, uint64_t *rows) {
    const auk_schema *s = p->schema = auk_output_schema(o);
    p->available = a->policy->memory_bytes;
    p->groups.available = &p->available;
    for (unsigned i = 0; i < s->count; i++) {
        if (physical(s->fields[i].type) < 0)
            return ag_fail(a, "UNSUPPORTED_TYPE", "Cast untyped NULL to a Parquet type");
        p->cols[i].values.available = &p->available;
    }
    TRY(ag_bytes(a, "PAR1", 4));
    for (;;) {
        const cell *row;
        TRY(auk_output_next(o, &row));
        if (!row) break;
        for (unsigned i = 0; i < s->count; i++) TRY(plain(p->cols + i, s->fields[i].type, row[i], p->n));
        (*rows)++;
        if (++p->n == GROUP_ROWS || p->available < a->policy->memory_bytes / 3) TRY(group(a, p));
    }
    if (p->n) TRY(group(a, p));
    uint8_t footer[8192];
    buffer b = {.data = footer, .capacity = sizeof(footer)};
    number(&b, 1, PQ_I32, 1);
    list(&b, PQ_STRUCT, s->count + 1);
    field(&b, 4, PQ_BINARY);
    string(&b, "schema");
    number(&b, 1, PQ_I32, s->count);
    byte(&b, 0);
    for (unsigned i = 0; i < s->count; i++) schema_column(&b, s->fields + i);
    number(&b, 1, PQ_I64, *rows);
    list(&b, PQ_STRUCT, p->count);
    if (b.failed || b.n + p->groups.n + 1 > UINT32_MAX) return AUK_RESOURCE_LIMIT;
    uint32_t length = (uint32_t)(b.n + p->groups.n + 1);
    TRY(ag_bytes(a, footer, b.n));
    TRY(ag_bytes(a, p->groups.data, p->groups.n));
    TRY(ag_bytes(a, "", 1));
    TRY(ag_bytes(a, &length, 4));
    return ag_bytes(a, "PAR1", 4);
}

auk_status ag_export(agent *a) {
    const char *name = a->task->name, *dest = a->task->destination;
    const char *ext = dest ? strrchr(dest, '.') : NULL;
    if (!ext || (strcmp(ext, ".csv") && strcmp(ext, ".parquet")))
        return ag_fail(a, "INVALID_REQUEST", "Choose a .csv or .parquet destination");
    auk_output *out = NULL;
    TRY(ag_begin_export(a, dest));
    TRY(ag_read_result(a, name, &out));
    uint64_t rows = 0;
    auk_status rc;
    if (!strcmp(ext, ".csv")) rc = csv(a, out, &rows);
    else {
        parquet p = {0};
        rc = write_parquet(a, out, &p, &rows);
        for (unsigned i = 0; i < AUK_FIELDS; i++) free(p.cols[i].values.data);
        free(p.groups.data);
    }
    auk_output_destroy(out);
    if (rc) return rc;
    ag_write(&a->out, "{\"version\":1,\"result\":\"%s\",\"row_count\":%llu,\"bytes\":%llu,\"file\":", name,
             (unsigned long long)rows, (unsigned long long)ag_position(a));
    ag_quote(&a->out, dest);
    ag_write(&a->out, "}");
    return AUK_OK;
}
