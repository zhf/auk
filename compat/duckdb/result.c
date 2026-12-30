#include "adapter.h"
#include <float.h>
#include <limits.h>

/* Direct text results copy each referenced dictionary value once per
 * output column. Pages let a small selection touch only the codes it uses. */
typedef struct {
    char *bytes;
    duckdb_string_t value;
} exported_word;

typedef struct {
    duckdb_type id;
    dtype type;
    size_t width;
    void *data;
    char **strings;
    /* Writable chunks can reuse short out-of-line storage on reset. */
    char (*short_text)[32];
    bool *missing;
    uint64_t *valid;
    exported_word **pages;
    size_t npages;
} column;

typedef struct {
    atomic_size_t refs;
    duckdb_error_type error;
    duckdb_statement_type kind;
    char message[DC_MESSAGE];
    teal_schema schema;
    column cols[TEAL_FIELDS];
    size_t rows, next_chunk, capacity, changed, vector_bytes;
    bool legacy, chunks, prepared, returning;
} result_set;

typedef struct {
    struct _duckdb_vector handle;
    column *col;
    size_t first;
    bool writable, failed;
} vector_view;

typedef struct {
    struct _duckdb_data_chunk handle;
    result_set *set;
    size_t count;
    vector_view views[TEAL_FIELDS];
    bool writable;
} chunk_view;

typedef struct {
    struct _duckdb_logical_type handle;
    duckdb_type id;
    uint8_t precision, scale;
} logical;

/* One mapping for query output, metadata and caller-created vectors.
 * DECIMAL has a variable physical width selected by its precision. */
static const struct {
    duckdb_type id;
    size_t width;
} formats[] = {[TEAL_INTEGER] = {DUCKDB_TYPE_INTEGER, 4},
               [TEAL_BIGINT] = {DUCKDB_TYPE_BIGINT, 8},
               [TEAL_SQLNULL] = {DUCKDB_TYPE_SQLNULL, 8},
               [TEAL_TIME] = {DUCKDB_TYPE_TIME, 8},
               [TEAL_TIMESTAMP_NS] = {DUCKDB_TYPE_TIMESTAMP_NS, 8},
               [TEAL_SMALLINT] = {DUCKDB_TYPE_SMALLINT, 2},
               [TEAL_HUGEINT] = {DUCKDB_TYPE_HUGEINT, sizeof(duckdb_hugeint)},
               [TEAL_TEXT] = {DUCKDB_TYPE_VARCHAR, sizeof(duckdb_string_t)},
               [TEAL_DOUBLE] = {DUCKDB_TYPE_DOUBLE, sizeof(double)},
               [TEAL_FLOAT] = {DUCKDB_TYPE_FLOAT, sizeof(float)},
               [TEAL_TIMESTAMP_TZ] = {DUCKDB_TYPE_TIMESTAMP_TZ, sizeof(duckdb_timestamp)},
               [TEAL_BOOLEAN] = {DUCKDB_TYPE_BOOLEAN, sizeof(bool)},
               [TEAL_DATE] = {DUCKDB_TYPE_DATE, sizeof(duckdb_date)},
               [TEAL_TIMESTAMP] = {DUCKDB_TYPE_TIMESTAMP, sizeof(duckdb_timestamp)},
               [TEAL_DECIMAL] = {DUCKDB_TYPE_DECIMAL, 0}};
enum { FORMATS = sizeof(formats) / sizeof(formats[0]) };

duckdb_type dc_type(dtype t) { return t.id < FORMATS ? formats[t.id].id : DUCKDB_TYPE_INVALID; }
static unsigned physical_width(dtype t) {
    if (t.id != TEAL_DECIMAL) return (unsigned)formats[t.id].width;
    return t.precision <= 4 ? 2 : t.precision <= 9 ? 4 : t.precision <= 18 ? 8 : 16;
}
static unsigned type_id(duckdb_type id) {
    for (unsigned i = 0; i < FORMATS; ++i)
        if (formats[i].id == id) return i;
    return FORMATS;
}

static logical *type_info(duckdb_logical_type h) { return h ? h->internal_ptr : NULL; }
static duckdb_logical_type logical_type(duckdb_type id, uint8_t precision, uint8_t scale) {
    logical *l = calloc(1, sizeof(*l));
    if (!l) return NULL;
    l->handle.internal_ptr = l;
    l->id = id;
    l->precision = precision;
    l->scale = scale;
    return &l->handle;
}
duckdb_logical_type dc_logical(dtype type) { return logical_type(dc_type(type), type.precision, type.scale); }
duckdb_logical_type duckdb_create_logical_type(duckdb_type t) {
    if (t == DUCKDB_TYPE_DECIMAL || (t != DUCKDB_TYPE_INVALID && type_id(t) == FORMATS)) return NULL;
    return logical_type(t, 0, 0);
}
duckdb_logical_type duckdb_create_decimal_type(uint8_t width, uint8_t scale) {
    return width && width <= 38 && scale <= width ? logical_type(DUCKDB_TYPE_DECIMAL, width, scale) : NULL;
}
void duckdb_destroy_logical_type(duckdb_logical_type *p) {
    if (!p || !*p) return;
    free(type_info(*p));
    *p = NULL;
}
duckdb_type duckdb_get_type_id(duckdb_logical_type t) { return t ? type_info(t)->id : DUCKDB_TYPE_INVALID; }
uint8_t duckdb_decimal_width(duckdb_logical_type t) { return t ? type_info(t)->precision : 0; }
uint8_t duckdb_decimal_scale(duckdb_logical_type t) { return t ? type_info(t)->scale : 0; }
duckdb_type duckdb_decimal_internal_type(duckdb_logical_type t) {
    unsigned width = duckdb_decimal_width(t);
    if (!width) return DUCKDB_TYPE_INVALID;
    return width <= 4    ? DUCKDB_TYPE_SMALLINT
           : width <= 9  ? DUCKDB_TYPE_INTEGER
           : width <= 18 ? DUCKDB_TYPE_BIGINT
                         : DUCKDB_TYPE_HUGEINT;
}

static result_set *get(const duckdb_result *r) { return r ? r->internal_data : NULL; }
static column *get_column(duckdb_result *r, idx_t col) {
    result_set *s = get(r);
    return s && col < s->schema.count ? s->cols + col : NULL;
}
static void release(result_set *s) {
    if (!s || atomic_fetch_sub(&s->refs, 1) != 1) return;
    for (unsigned i = 0; i < s->schema.count; i++) {
        column *v = s->cols + i;
        if (v->pages) {
            for (size_t j = 0; j < v->npages; j++) {
                exported_word *page = v->pages[j];
                if (!page) continue;
                for (size_t k = 0; k < DC_LANES; k++) free(page[k].bytes);
                free(page);
            }
            free(v->pages);
        } else if (v->strings) {
            for (size_t j = 0; j < s->rows; j++) free(v->strings[j]);
        }
        free(v->data);
        free(v->valid);
        free(v->missing);
        free(v->short_text);
        free(v->strings);
    }
    free(s);
}
void duckdb_destroy_result(duckdb_result *r) {
    if (!r) return;
    release(get(r));
    *r = (duckdb_result){0};
}
duckdb_error_type dc_error_type(teal_status rc) {
    switch (rc) {
    case TEAL_OK: return DUCKDB_ERROR_INVALID;
    case TEAL_SYNTAX: return DUCKDB_ERROR_PARSER;
    case TEAL_BINDING: return DUCKDB_ERROR_BINDER;
    case TEAL_CATALOG_ERROR: return DUCKDB_ERROR_CATALOG;
    case TEAL_CONVERSION: return DUCKDB_ERROR_CONVERSION;
    case TEAL_NUMERIC_RANGE:
    case TEAL_OVERFLOW: return DUCKDB_ERROR_OUT_OF_RANGE;
    case TEAL_NO_MEMORY:
    case TEAL_RESOURCE_LIMIT: return DUCKDB_ERROR_OUT_OF_MEMORY;
    case TEAL_IO:
    case TEAL_SPILL_IO: return DUCKDB_ERROR_IO;
    case TEAL_CORRUPT: return DUCKDB_ERROR_DATA_CORRUPTION;
    case TEAL_READ_ONLY: return DUCKDB_ERROR_PERMISSION;
    case TEAL_INCOMPATIBLE: return DUCKDB_ERROR_NOT_IMPLEMENTED;
    default: return DUCKDB_ERROR_INVALID_INPUT;
    }
}
duckdb_state dc_fail(duckdb_result *out, duckdb_error_type type, const char *message) {
    if (out) {
        *out = (duckdb_result){0};
        result_set *s = calloc(1, sizeof(*s));
        if (s) {
            atomic_init(&s->refs, 1);
            s->error = type;
            snprintf(s->message, sizeof(s->message), "%s", message ? message : "Teal query failed");
            out->internal_data = s;
            out->deprecated_error_message = s->message;
        }
    }
    return DuckDBError;
}
duckdb_state dc_status(duckdb_result *out, teal_status rc, const teal_error *e) {
    char buf[DC_MESSAGE];
    if (e && e->message)
        snprintf(buf, sizeof(buf), "%s: %s (byte %zu)", teal_catalog_error_class(rc), e->message, e->offset);
    else snprintf(buf, sizeof(buf), "%s", teal_status_string(rc));
    return dc_fail(out, dc_error_type(rc), buf);
}
const char *duckdb_result_error(duckdb_result *r) {
    result_set *s = get(r);
    return s && s->error ? s->message : NULL;
}
duckdb_error_type duckdb_result_error_type(duckdb_result *r) {
    result_set *s = get(r);
    return s ? s->error : DUCKDB_ERROR_INVALID;
}
duckdb_statement_type duckdb_result_statement_type(duckdb_result r) {
    result_set *s = get(&r);
    if (!s || s->error) return DUCKDB_STATEMENT_TYPE_INVALID;
    return s->prepared ? DUCKDB_STATEMENT_TYPE_EXECUTE : s->kind;
}
duckdb_result_type duckdb_result_return_type(duckdb_result r) {
    result_set *s = get(&r);
    if (!s || s->error) return DUCKDB_RESULT_TYPE_INVALID;
    if (s->returning) return DUCKDB_RESULT_TYPE_QUERY_RESULT;
    if (s->kind == DUCKDB_STATEMENT_TYPE_INSERT || s->kind == DUCKDB_STATEMENT_TYPE_UPDATE ||
        s->kind == DUCKDB_STATEMENT_TYPE_DELETE || (s->kind == DUCKDB_STATEMENT_TYPE_CREATE && s->rows))
        return DUCKDB_RESULT_TYPE_CHANGED_ROWS;
    if (s->kind == DUCKDB_STATEMENT_TYPE_SELECT || s->kind == DUCKDB_STATEMENT_TYPE_EXPLAIN)
        return DUCKDB_RESULT_TYPE_QUERY_RESULT;
    return DUCKDB_RESULT_TYPE_NOTHING;
}
idx_t duckdb_column_count(duckdb_result *r) { return get(r) ? get(r)->schema.count : 0; }
idx_t duckdb_row_count(duckdb_result *r) { return get(r) ? get(r)->rows : 0; }
idx_t duckdb_rows_changed(duckdb_result *r) { return get(r) ? get(r)->changed : 0; }
const char *duckdb_column_name(duckdb_result *r, idx_t col) {
    return get_column(r, col) ? get(r)->schema.fields[col].name : NULL;
}
duckdb_type duckdb_column_type(duckdb_result *r, idx_t col) {
    column *v = get_column(r, col);
    return v ? v->id : DUCKDB_TYPE_INVALID;
}
const char *dc_column_label(duckdb_result *r, idx_t index, char *buf) {
    const column *c = get_column(r, index);
    if (!c) return NULL;
    if (c->id == DUCKDB_TYPE_SQLNULL) return "NULL";
    if (c->id == DUCKDB_TYPE_TIMESTAMP_TZ) return "TIMESTAMPTZ";
    return r_type_name(c->type, buf);
}

static duckdb_logical_type column_logical(const column *v) {
    return v ? logical_type(v->id, v->type.precision, v->type.scale) : NULL;
}
duckdb_logical_type duckdb_column_logical_type(duckdb_result *r, idx_t col) {
    return column_logical(get_column(r, col));
}
static column *legacy_column(duckdb_result *r, idx_t col) {
    column *v = get_column(r, col);
    if (!v || get(r)->chunks) return NULL;
    get(r)->legacy = true;
    return v;
}
void *duckdb_column_data(duckdb_result *r, idx_t col) {
    column *v = legacy_column(r, col);
    return !v ? NULL : v->strings ? (void *)v->strings : v->data;
}
bool *duckdb_nullmask_data(duckdb_result *r, idx_t col) {
    column *v = legacy_column(r, col);
    return v ? v->missing : NULL;
}

static teal_status reserve_rows(result_set *s, size_t count, size_t budget) {
    if (count <= s->capacity) return TEAL_OK;
    size_t cap = s->capacity ? s->capacity : 16;
    while (cap < count) {
        if (cap > SIZE_MAX / 32) return TEAL_RESOURCE_LIMIT;
        cap *= 2;
    }
    /* A direct projection accounts for all fixed vector capacity. The
     * ordinary conversion already paid for its materialized rows. */
    if (budget != SIZE_MAX) {
        size_t stride = 0;
        for (unsigned i = 0; i < s->schema.count; i++) {
            stride += s->cols[i].width + sizeof(bool);
            if (s->cols[i].id == DUCKDB_TYPE_VARCHAR) stride += sizeof(char *);
        }
        size_t masks = ((cap + 63) / 64) * sizeof(uint64_t);
        if (masks > budget / s->schema.count || cap > (budget - masks * s->schema.count) / stride)
            return TEAL_RESOURCE_LIMIT;
        s->vector_bytes = masks * s->schema.count + cap * stride;
    }
    for (unsigned i = 0; i < s->schema.count; i++) {
        column *c = s->cols + i;
        void *p = realloc(c->data, c->width * cap);
        if (!p) return TEAL_NO_MEMORY;
        c->data = p;
        p = realloc(c->missing, cap * sizeof(bool));
        if (!p) return TEAL_NO_MEMORY;
        c->missing = p;
        p = realloc(c->valid, ((cap + 63) / 64) * sizeof(uint64_t));
        if (!p) return TEAL_NO_MEMORY;
        c->valid = p;
        if (c->id == DUCKDB_TYPE_VARCHAR) {
            p = realloc(c->strings, cap * sizeof(char *));
            if (!p) return TEAL_NO_MEMORY;
            c->strings = p;
        }
    }
    s->capacity = cap;
    return TEAL_OK;
}
static duckdb_string_t pack_string(char *text, uint32_t length) {
    duckdb_string_t str = {0};
    str.value.inlined.length = length;
    if (length <= 12) memcpy(str.value.inlined.inlined, text, length);
    else {
        memcpy(str.value.pointer.prefix, text, 4);
        str.value.pointer.ptr = text;
    }
    return str;
}

static teal_status append(result_set *s, const cell *row) {
    if (s->rows == s->capacity) TRY(reserve_rows(s, s->rows + 1, SIZE_MAX));
    size_t i = s->rows++;
    /* A later allocation failure can destroy this partially written row. */
    for (unsigned j = 0; j < s->schema.count; j++)
        if (s->cols[j].strings) s->cols[j].strings[i] = NULL;
    for (unsigned j = 0; j < s->schema.count; j++) {
        column *c = s->cols + j;
        cell v = row[j];
        if (i % 64 == 0) c->valid[i / 64] = 0;
        c->missing[i] = v.is_null;
        if (v.is_null) {
            memset((char *)c->data + i * c->width, 0, c->width);
            continue;
        }
        c->valid[i / 64] |= UINT64_C(1) << (i % 64);
        switch (c->id) {
        case DUCKDB_TYPE_VARCHAR: {
            char *text = dc_copy(v.as.text, v.length);
            if (!text) return TEAL_NO_MEMORY;
            c->strings[i] = text;
            ((duckdb_string_t *)c->data)[i] = pack_string(text, v.length);
            break;
        }
        case DUCKDB_TYPE_BOOLEAN: ((bool *)c->data)[i] = v.as.i != 0; break;
        case DUCKDB_TYPE_INTEGER: ((int32_t *)c->data)[i] = (int32_t)v.as.i; break;
        case DUCKDB_TYPE_DATE: ((duckdb_date *)c->data)[i].days = (int32_t)v.as.i; break;
        case DUCKDB_TYPE_FLOAT: ((float *)c->data)[i] = (float)v.as.real; break;
        case DUCKDB_TYPE_TIMESTAMP_TZ:
        case DUCKDB_TYPE_TIMESTAMP: ((duckdb_timestamp *)c->data)[i].micros = v.as.i; break;
        case DUCKDB_TYPE_DOUBLE: ((double *)c->data)[i] = v.as.real; break;
        default:
            if (c->width == 16) ((duckdb_hugeint *)c->data)[i] = dc_pack(r_wide(v, c->type));
            else if (c->width == 2) ((int16_t *)c->data)[i] = (int16_t)v.as.i;
            else if (c->width == 4) ((int32_t *)c->data)[i] = (int32_t)v.as.i;
            else ((int64_t *)c->data)[i] = v.as.i;
        }
    }
    return TEAL_OK;
}

/* Convert only once. Both legacy getters and chunk views read these arrays.
 * No result depends on the statement, its parameter buffers or the catalog. */
static result_set *new_result(const dc_statement *stmt, const teal_schema *schema, idx_t changed) {
    result_set *set = calloc(1, sizeof(*set));
    if (!set) return NULL;
    atomic_init(&set->refs, 1);
    set->kind = stmt->kind;
    set->prepared = !stmt->direct;
    set->changed = changed;
    if (schema) set->schema = stmt->kind == DUCKDB_STATEMENT_TYPE_SELECT ? stmt->schema : *schema;
    else if (stmt->command || stmt->kind == DUCKDB_STATEMENT_TYPE_DROP) {
        set->schema.count = 1;
        strcpy(set->schema.fields[0].name, "Success");
        set->schema.fields[0].type = KIND(TEAL_BOOLEAN);
    } else {
        set->schema.count = 1;
        strcpy(set->schema.fields[0].name, "Count");
        set->schema.fields[0].type = KIND(TEAL_BIGINT);
    }
    for (unsigned j = 0; j < set->schema.count; j++) {
        column *c = set->cols + j;
        c->type = set->schema.fields[j].type;
        c->id = dc_type(c->type);
        c->width = physical_width(c->type);
        if (schema && stmt->kind == DUCKDB_STATEMENT_TYPE_SELECT) {
            const teal_program *p = stmt->program;
            const stage *s = p->steps + p->stages - 1;
            unsigned id = s->values[j];
            if (!s->concat && id) {
                const ins *n = p->code + id;
                if ((n->op == OP_LIT && n->missing) ||
                    (n->op == OP_PARAM && stmt->param[stmt->map[n->val]].value.is_null &&
                     !stmt->param[stmt->map[n->val]].typed))
                    c->id = DUCKDB_TYPE_SQLNULL;
            }
        }
    }
    return set;
}

bool dc_start_columns(column_sink *sink, size_t budget) {
    result_set *set = new_result(sink->stmt, &sink->stmt->schema, 0);
    if (!set) return false;
    sink->budget = budget;
    sink->result.internal_data = set;
    sink->result.deprecated_column_count = set->schema.count;
    return true;
}

/* A selection can start in the middle of a validity word. Preserve its
 * prefix and initialize every newly reached word, including the tail. */
static void write_validity(column *c, size_t row, const uint8_t *nulls, size_t n) {
    if (!nulls) memset(c->missing + row, 0, n * sizeof(bool));
    size_t i = 0;
    while (i < n) {
        unsigned shift = (unsigned)((row + i) % 64);
        size_t width = 64 - shift;
        if (width > n - i) width = n - i;
        uint64_t bits = 0;
        if (nulls) {
            for (size_t j = 0; j < width; j++) {
                c->missing[row + i + j] = nulls[i + j] != 0;
                bits |= (uint64_t)!nulls[i + j] << j;
            }
        } else {
            bits = UINT64_MAX >> (64 - width);
        }
        uint64_t *word = &c->valid[(row + i) / 64];
        *word = shift ? *word | (bits << shift) : bits;
        i += width;
    }
}

static void write_vector(column *c, size_t row, const dc_vector *v, size_t first, size_t n) {
    const int64_t *data = v->data + first;
    const uint8_t *nulls = v->nullable ? v->nulls + first : NULL;
    write_validity(c, row, nulls, n);
    unsigned char *dst = (unsigned char *)c->data + row * c->width;
    if (c->id == DUCKDB_TYPE_HUGEINT) {
        for (size_t i = 0; i < n; i++)
            ((duckdb_hugeint *)dst)[i] =
                nulls && nulls[i] ? (duckdb_hugeint){0} : (duckdb_hugeint){(uint64_t)data[i], v->upper[first + i]};
        return;
    }
    if (c->width == 8 && !nulls) {
        if (c->id == DUCKDB_TYPE_DOUBLE) {
            for (size_t i = 0; i < n; i++) ((double *)dst)[i] = dc_real(data[i]);
        } else if (r_timestamp(c->type)) {
            for (size_t i = 0; i < n; i++) ((duckdb_timestamp *)dst)[i].micros = data[i];
        } else {
            memcpy(dst, data, n * sizeof(int64_t));
        }
        return;
    }
    for (size_t i = 0; i < n; i++) {
        int64_t x = nulls && nulls[i] ? 0 : data[i];
        if (c->id == DUCKDB_TYPE_DOUBLE) ((double *)dst)[i] = dc_real(x);
        else if (r_timestamp(c->type)) ((duckdb_timestamp *)dst)[i].micros = x;
        else if (c->id == DUCKDB_TYPE_FLOAT) ((float *)dst)[i] = (float)dc_real(x);
        else if (c->id == DUCKDB_TYPE_DATE) ((duckdb_date *)dst)[i].days = (int32_t)x;
        else if (c->id == DUCKDB_TYPE_BOOLEAN) ((bool *)dst)[i] = x != 0;
        else if (c->width == 2) ((int16_t *)dst)[i] = (int16_t)x;
        else if (c->width == 4) ((int32_t *)dst)[i] = (int32_t)x;
        else ((int64_t *)dst)[i] = x;
    }
}

/* Reserve resident output bytes before allocating. A failed export
 * drops the entire private result before the executor retries. */
static bool charge_text(column_sink *sink, const result_set *s, size_t bytes) {
    if (bytes > sink->budget - s->vector_bytes) return false;
    sink->budget -= bytes;
    return true;
}

static bool write_text(column_sink *sink, result_set *s, column *c, const dc_vector *v, size_t first, size_t n) {
    const uint8_t *nulls = v->nullable ? v->nulls + first : NULL;
    write_validity(c, s->rows, nulls, n);
    if (!c->pages) {
        c->npages = v->dict->count / DC_LANES + 1;
        if (!charge_text(sink, s, c->npages * sizeof(*c->pages))) return false;
        c->pages = calloc(c->npages, sizeof(*c->pages));
        if (!c->pages) return false;
    }
    duckdb_string_t *dst = (duckdb_string_t *)c->data + s->rows;
    for (size_t j = 0; j < n; j++) {
        if (nulls && nulls[j]) {
            c->strings[s->rows + j] = NULL;
            dst[j] = (duckdb_string_t){0};
            continue;
        }
        uint32_t code = (uint32_t)v->data[first + j];
        size_t block = (code - 1) / DC_LANES;
        if (!c->pages[block]) {
            if (!charge_text(sink, s, DC_LANES * sizeof(exported_word))) return false;
            c->pages[block] = calloc(DC_LANES, sizeof(exported_word));
            if (!c->pages[block]) return false;
        }
        exported_word *word = c->pages[block] + (code - 1) % DC_LANES;
        if (!word->bytes) {
            cell x = dc_text(v->dict, code);
            if (!charge_text(sink, s, (size_t)x.length + 1)) return false;
            word->bytes = dc_copy(x.as.text, x.length);
            if (!word->bytes) return false;
            word->value = pack_string(word->bytes, x.length);
        }
        dst[j] = word->value;
        c->strings[s->rows + j] = word->bytes;
    }
    return true;
}

bool dc_write_columns(column_sink *sink, const dc_vector *const *values, size_t first, size_t n) {
    result_set *s = sink->result.internal_data;
    if (n > SIZE_MAX - s->rows || reserve_rows(s, s->rows + n, sink->budget)) return false;
    for (unsigned i = 0; i < s->schema.count; i++) {
        if (s->cols[i].id == DUCKDB_TYPE_VARCHAR) {
            if (!write_text(sink, s, s->cols + i, values[i], first, n)) return false;
        } else {
            write_vector(s->cols + i, s->rows, values[i], first, n);
        }
    }
    s->rows += n;
    return true;
}

teal_status dc_return_start(duckdb_result *out, const dc_statement *stmt) {
    if (!out) return TEAL_OK;
    result_set *r = new_result(stmt, dc_output_schema(stmt->returning), 0);
    if (!r) return TEAL_NO_MEMORY;
    r->returning = true;
    out->internal_data = r;
    out->deprecated_column_count = r->schema.count;
    return TEAL_OK;
}

teal_status dc_return_row(duckdb_result *out, const cell *row) { return out ? append(get(out), row) : TEAL_OK; }

teal_status dc_result(duckdb_result *out, const dc_statement *stmt, teal_output *rows, idx_t changed) {
    if (!out) return TEAL_OK;
    result_set *set = new_result(stmt, teal_output_schema(rows), changed);
    if (!set) return TEAL_NO_MEMORY;
    teal_status rc = TEAL_OK;
    if (rows) {
        const cell *row = NULL;
        while (!(rc = teal_output_next(rows, &row)) && row) {
            rc = append(set, row);
            if (rc) break;
        }
    } else if (stmt->kind == DUCKDB_STATEMENT_TYPE_INSERT || stmt->kind == DUCKDB_STATEMENT_TYPE_UPDATE ||
               stmt->kind == DUCKDB_STATEMENT_TYPE_DELETE ||
               (stmt->kind == DUCKDB_STATEMENT_TYPE_CREATE && stmt->body)) {
        cell count = {.as.i = (int64_t)changed};
        rc = append(set, &count);
    }
    if (rc) {
        release(set);
        return rc;
    }
    out->internal_data = set;
    out->deprecated_column_count = set->schema.count;
    return TEAL_OK;
}

static bool missing(duckdb_result *r, idx_t col, idx_t row) {
    column *c = get_column(r, col);
    if (!c || get(r)->chunks || row >= get(r)->rows) return true;
    get(r)->legacy = true;
    return c->missing[row];
}
bool duckdb_value_is_null(duckdb_result *r, idx_t col, idx_t row) {
    if (!get_column(r, col) || row >= get(r)->rows || get(r)->chunks) return false;
    return missing(r, col, row);
}
static cell read_value(column *c, idx_t i, char *scratch) {
    cell v = {0};
    switch (c->id) {
    case DUCKDB_TYPE_INTEGER: v.as.i = ((int32_t *)c->data)[i]; break;
    case DUCKDB_TYPE_BOOLEAN: v.as.i = ((bool *)c->data)[i]; break;
    case DUCKDB_TYPE_FLOAT: v.as.real = ((float *)c->data)[i]; break;
    case DUCKDB_TYPE_DOUBLE: v.as.real = ((double *)c->data)[i]; break;
    case DUCKDB_TYPE_DATE: v.as.i = ((duckdb_date *)c->data)[i].days; break;
    case DUCKDB_TYPE_TIMESTAMP_TZ:
    case DUCKDB_TYPE_TIMESTAMP: v.as.i = ((duckdb_timestamp *)c->data)[i].micros; break;
    case DUCKDB_TYPE_VARCHAR:
        v.as.text = c->strings[i];
        v.length = duckdb_string_t_length(((duckdb_string_t *)c->data)[i]);
        break;
    default:
        if (c->width == 16) r_wide_cell(dc_unpack(((duckdb_hugeint *)c->data)[i]), &v, scratch);
        else if (c->width == 2) v.as.i = ((int16_t *)c->data)[i];
        else if (c->width == 4) v.as.i = ((int32_t *)c->data)[i];
        else v.as.i = ((int64_t *)c->data)[i];
    }
    return v;
}

/* C getters return zero for a failed conversion. Test NULL separately. */
static __int128 integer_value(duckdb_result *r, idx_t col, idx_t row) {
    if (missing(r, col, row)) return 0;
    column *c = get_column(r, col);
    if (c->id == DUCKDB_TYPE_HUGEINT) return dc_unpack(((duckdb_hugeint *)c->data)[row]);
    char scratch[R_SCRATCH];
    cell v = read_value(c, row, scratch);
    if (c->id == DUCKDB_TYPE_DATE || r_timestamp(c->type)) return 0;
    if (r_real(c->type)) {
        double x = round(v.as.real);
        if (x < -0x1p127 || x >= 0x1p127) return 0;
        return (__int128)x;
    }
    if (c->id == DUCKDB_TYPE_VARCHAR) {
        __int128 wide;
        if (!r_parse_wide(v.as.text, v.length, &wide)) return 0;
        return wide;
    }
    if (c->id == DUCKDB_TYPE_DECIMAL) {
        __int128 div = r_pow128(c->type.scale), value = r_wide(v, c->type);
        return (value + (value < 0 ? -div / 2 : div / 2)) / div;
    }
    return v.as.i;
}
#define GET_INTEGER(name, type, lo, hi)                                \
    type duckdb_value_##name(duckdb_result *r, idx_t col, idx_t row) { \
        __int128 v = integer_value(r, col, row);                       \
        return v < (__int128)(lo) || v > (__int128)(hi) ? 0 : (type)v; \
    }
GET_INTEGER(int8, int8_t, INT8_MIN, INT8_MAX)
GET_INTEGER(int16, int16_t, INT16_MIN, INT16_MAX)
GET_INTEGER(int32, int32_t, INT32_MIN, INT32_MAX)
GET_INTEGER(int64, int64_t, INT64_MIN, INT64_MAX)
GET_INTEGER(uint8, uint8_t, 0, UINT8_MAX)
GET_INTEGER(uint16, uint16_t, 0, UINT16_MAX)
GET_INTEGER(uint32, uint32_t, 0, UINT32_MAX)
GET_INTEGER(uint64, uint64_t, 0, UINT64_MAX)
#undef GET_INTEGER
duckdb_hugeint duckdb_value_hugeint(duckdb_result *r, idx_t col, idx_t row) {
    return dc_pack(integer_value(r, col, row));
}
duckdb_decimal duckdb_value_decimal(duckdb_result *r, idx_t col, idx_t row) {
    if (missing(r, col, row)) return (duckdb_decimal){0};
    column *c = get_column(r, col);
    if (c->id != DUCKDB_TYPE_DECIMAL) return (duckdb_decimal){0};
    char buf[R_SCRATCH];
    return (duckdb_decimal){c->type.precision, c->type.scale, dc_pack(r_wide(read_value(c, row, buf), c->type))};
}
double duckdb_value_double(duckdb_result *r, idx_t col, idx_t row) {
    if (missing(r, col, row)) return 0;
    column *c = get_column(r, col);
    if (c->id == DUCKDB_TYPE_FLOAT) return ((float *)c->data)[row];
    if (c->id == DUCKDB_TYPE_DOUBLE) return ((double *)c->data)[row];
    if (c->id == DUCKDB_TYPE_VARCHAR) {
        double d;
        const char *s = c->strings[row];
        return parse_real(s, duckdb_string_t_length(((duckdb_string_t *)c->data)[row]), &d) ? d : 0;
    }
    if (c->id == DUCKDB_TYPE_DECIMAL) {
        char buf[R_SCRATCH];
        return (double)r_wide(read_value(c, row, buf), c->type) / (double)r_pow128(c->type.scale);
    }
    return (double)integer_value(r, col, row);
}
float duckdb_value_float(duckdb_result *r, idx_t col, idx_t row) {
    double d = duckdb_value_double(r, col, row);
    return d > FLT_MAX || d < -FLT_MAX ? 0 : (float)d;
}
bool duckdb_value_boolean(duckdb_result *r, idx_t col, idx_t row) {
    if (missing(r, col, row)) return false;
    column *c = get_column(r, col);
    if (c->id == DUCKDB_TYPE_VARCHAR) {
        uint32_t n = duckdb_string_t_length(((duckdb_string_t *)c->data)[row]);
        return (n == 4 && !strncasecmp(c->strings[row], "true", n)) || (n == 1 && c->strings[row][0] == '1');
    }
    return duckdb_value_double(r, col, row) != 0;
}
duckdb_date duckdb_value_date(duckdb_result *r, idx_t col, idx_t row) {
    if (!missing(r, col, row) && duckdb_column_type(r, col) == DUCKDB_TYPE_DATE)
        return ((duckdb_date *)duckdb_column_data(r, col))[row];
    return (duckdb_date){0};
}
duckdb_timestamp duckdb_value_timestamp(duckdb_result *r, idx_t col, idx_t row) {
    if (!missing(r, col, row) && r_timestamp(get_column(r, col)->type))
        return ((duckdb_timestamp *)duckdb_column_data(r, col))[row];
    return (duckdb_timestamp){0};
}
duckdb_string duckdb_value_string_internal(duckdb_result *r, idx_t col, idx_t row) {
    if (missing(r, col, row) || duckdb_column_type(r, col) != DUCKDB_TYPE_VARCHAR) return (duckdb_string){0};
    column *c = get_column(r, col);
    return (duckdb_string){c->strings[row], duckdb_string_t_length(((duckdb_string_t *)c->data)[row])};
}
char *duckdb_value_varchar_internal(duckdb_result *r, idx_t col, idx_t row) {
    return duckdb_value_string_internal(r, col, row).data;
}
duckdb_string duckdb_value_string(duckdb_result *r, idx_t col, idx_t row) {
    if (missing(r, col, row)) return (duckdb_string){0};
    column *c = get_column(r, col);
    char in[R_SCRATCH], out[R_SCRATCH];
    cell text, v = read_value(c, row, in);
    if (r_cast(v, c->type, KIND(TEAL_TEXT), &text, out, true)) return (duckdb_string){0};
    char *copy = dc_copy(text.as.text, text.length);
    return (duckdb_string){copy, copy ? text.length : 0};
}
char *duckdb_value_varchar(duckdb_result *r, idx_t col, idx_t row) {
    return duckdb_value_string(r, col, row).data;
}

bool duckdb_result_is_streaming(duckdb_result result) {
    (void)result;
    return false;
}
idx_t duckdb_vector_size(void) { return DC_CHUNK; }
idx_t duckdb_result_chunk_count(duckdb_result r) {
    result_set *s = get(&r);
    return s ? (s->rows + DC_CHUNK - 1) / DC_CHUNK : 0;
}
duckdb_data_chunk duckdb_result_get_chunk(duckdb_result r, idx_t n) {
    if (n >= duckdb_result_chunk_count(r)) return NULL;
    result_set *s = get(&r);
    if (s->legacy) return NULL;
    chunk_view *chunk = calloc(1, sizeof(*chunk));
    if (!chunk) return NULL;
    s->chunks = true;
    chunk->handle.internal_ptr = chunk;
    chunk->set = s;
    atomic_fetch_add(&s->refs, 1);
    size_t first = n * DC_CHUNK;
    chunk->count = s->rows - first;
    if (chunk->count > DC_CHUNK) chunk->count = DC_CHUNK;
    for (unsigned i = 0; i < s->schema.count; i++) {
        vector_view *view = chunk->views + i;
        view->handle.internal_ptr = view;
        view->first = first;
        view->col = s->cols + i;
    }
    return &chunk->handle;
}
duckdb_data_chunk duckdb_fetch_chunk(duckdb_result r) {
    result_set *s = get(&r);
    if (!s || s->legacy || s->next_chunk >= duckdb_result_chunk_count(r)) return NULL;
    duckdb_data_chunk h = duckdb_result_get_chunk(r, s->next_chunk);
    if (h) s->next_chunk++;
    else {
        s->error = DUCKDB_ERROR_OUT_OF_MEMORY;
        strcpy(s->message, "Could not allocate a chunk view");
    }
    return h;
}
void duckdb_destroy_data_chunk(duckdb_data_chunk *chunk) {
    if (!chunk || !*chunk) return;
    chunk_view *v = (*chunk)->internal_ptr;
    release(v->set);
    free(v);
    *chunk = NULL;
}
idx_t duckdb_data_chunk_get_size(duckdb_data_chunk chunk) {
    return chunk ? ((chunk_view *)chunk->internal_ptr)->count : 0;
}
idx_t duckdb_data_chunk_get_column_count(duckdb_data_chunk chunk) {
    return chunk ? ((chunk_view *)chunk->internal_ptr)->set->schema.count : 0;
}
duckdb_vector duckdb_data_chunk_get_vector(duckdb_data_chunk chunk, idx_t col) {
    if (col >= duckdb_data_chunk_get_column_count(chunk)) return NULL;
    chunk_view *v = chunk->internal_ptr;
    return &v->views[col].handle;
}
duckdb_logical_type duckdb_vector_get_column_type(duckdb_vector vector) {
    return vector ? column_logical(((vector_view *)vector->internal_ptr)->col) : NULL;
}
void *duckdb_vector_get_data(duckdb_vector vector) {
    if (!vector) return NULL;
    vector_view *v = vector->internal_ptr;
    return (char *)v->col->data + v->col->width * v->first;
}
uint64_t *duckdb_vector_get_validity(duckdb_vector vector) {
    if (!vector) return NULL;
    vector_view *v = vector->internal_ptr;
    return v->col->valid + v->first / 64;
}
bool duckdb_validity_row_is_valid(uint64_t *validity, idx_t row) {
    return !validity || ((validity[row / 64] >> (row % 64)) & 1u);
}
uint32_t duckdb_string_t_length(duckdb_string_t s) { return s.value.inlined.length; }
bool duckdb_string_is_inlined(duckdb_string_t s) { return duckdb_string_t_length(s) <= 12; }
const char *duckdb_string_t_data(duckdb_string_t *s) {
    if (!s) return NULL;
    return duckdb_string_is_inlined(*s) ? s->value.inlined.inlined : s->value.pointer.ptr;
}

typedef struct {
    struct _duckdb_error_data handle;
    duckdb_error_type code;
    char message[];
} error_data;
duckdb_error_data duckdb_create_error_data(duckdb_error_type type, const char *message) {
    if (!message) return NULL;
    size_t n = strlen(message);
    if (n >= SIZE_MAX - sizeof(error_data)) return NULL;
    error_data *e = malloc(sizeof(*e) + n + 1);
    if (!e) return NULL;
    e->handle.internal_ptr = e;
    e->code = type;
    memcpy(e->message, message, n + 1);
    return &e->handle;
}
void duckdb_destroy_error_data(duckdb_error_data *h) {
    if (!h || !*h) return;
    free((*h)->internal_ptr);
    *h = NULL;
}
duckdb_error_type duckdb_error_data_error_type(duckdb_error_data h) {
    return h ? ((error_data *)h->internal_ptr)->code : DUCKDB_ERROR_INVALID;
}
bool duckdb_error_data_has_error(duckdb_error_data h) {
    return duckdb_error_data_error_type(h) != DUCKDB_ERROR_INVALID;
}
const char *duckdb_error_data_message(duckdb_error_data h) {
    return h ? ((error_data *)h->internal_ptr)->message : NULL;
}

/* Owned chunks share the result vector layout and destructor, with a
 * fixed allocation independent of the current logical row count. */
duckdb_data_chunk duckdb_create_data_chunk(duckdb_logical_type *types, idx_t count) {
    if (!types || !count || count > TEAL_FIELDS) return NULL;
    result_set *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    atomic_init(&s->refs, 1);
    s->schema.count = (uint32_t)count;
    for (idx_t j = 0; j < count; j++) {
        logical *l = type_info(types[j]);
        if (!l) goto failed;
        dtype t = {(uint8_t)type_id(l->id), l->precision, l->scale};
        if (!r_type(t)) goto failed;
        s->schema.fields[j].type = t;
        s->cols[j] = (column){.type = t, .id = l->id, .width = physical_width(t)};
    }
    if (reserve_rows(s, DC_CHUNK, SIZE_MAX)) goto failed;
    s->rows = DC_CHUNK;
    for (idx_t j = 0; j < count; j++) {
        column *c = s->cols + j;
        memset(c->data, 0, c->width * DC_CHUNK);
        memset(c->valid, 255, DC_CHUNK / 8);
        if (c->strings) memset(c->strings, 0, DC_CHUNK * sizeof(char *));
    }
    duckdb_data_chunk h = duckdb_result_get_chunk((duckdb_result){.internal_data = s}, 0);
    if (!h) goto failed;
    chunk_view *chunk = h->internal_ptr;
    chunk->count = 0;
    chunk->writable = true;
    for (idx_t j = 0; j < count; j++) chunk->views[j].writable = true;
    release(s);
    return h;
failed:
    release(s);
    return NULL;
}

void duckdb_data_chunk_set_size(duckdb_data_chunk h, idx_t n) {
    chunk_view *c = h ? h->internal_ptr : NULL;
    if (c && c->writable && n <= DC_CHUNK) c->count = n;
}

void duckdb_data_chunk_reset(duckdb_data_chunk h) {
    chunk_view *v = h ? h->internal_ptr : NULL;
    if (!v || !v->writable) return;
    for (unsigned j = 0; j < v->set->schema.count; j++) {
        column *c = v->set->cols + j;
        v->views[j].failed = false;
        if (c->strings) {
            for (unsigned i = 0; i < DC_CHUNK; i++) {
                free(c->strings[i]);
                c->strings[i] = NULL;
            }
        }
        memset(c->data, 0, c->width * DC_CHUNK);
        memset(c->valid, 255, DC_CHUNK / 8);
    }
    v->count = 0;
}
void duckdb_vector_ensure_validity_writable(duckdb_vector v) {
    /* The mask is allocated with every vector, including all-valid chunks. */
    (void)v;
}
void duckdb_validity_set_row_validity(uint64_t *mask, idx_t i, bool valid) {
    if (!mask || i >= DC_CHUNK) return;
    uint64_t bit = UINT64_C(1) << (i % 64);
    if (valid) mask[i / 64] |= bit;
    else mask[i / 64] &= ~bit;
}
void duckdb_validity_set_row_valid(uint64_t *mask, idx_t i) { duckdb_validity_set_row_validity(mask, i, true); }
void duckdb_validity_set_row_invalid(uint64_t *mask, idx_t i) { duckdb_validity_set_row_validity(mask, i, false); }
void duckdb_vector_assign_string_element_len(duckdb_vector h, idx_t i, const char *text, idx_t n) {
    vector_view *v = h ? h->internal_ptr : NULL;
    if (!v || !v->writable || i >= DC_CHUNK || v->col->id != DUCKDB_TYPE_VARCHAR) return;
    column *c = v->col;
    duckdb_string_t str = {0};
    char *owned = NULL;
    bool ok = teal_valid_utf8(text, n);
    if (ok && n <= sizeof(str.value.inlined.inlined)) {
        str.value.inlined.length = (uint32_t)n;
        memcpy(str.value.inlined.inlined, text, n);
    } else if (ok) {
        char *copy;
        if (n <= sizeof(*c->short_text)) {
            if (!c->short_text) c->short_text = malloc(DC_CHUNK * sizeof(*c->short_text));
            copy = c->short_text ? c->short_text[i] : NULL;
            if (copy) memmove(copy, text, n);
        } else owned = copy = dc_copy(text, n);
        ok = copy != NULL;
        if (ok) str = pack_string(copy, (uint32_t)n);
    }
    free(c->strings[i]);
    c->strings[i] = owned;
    ((duckdb_string_t *)c->data)[i] = str;
    if (!ok) {
        v->failed = true;
        duckdb_validity_set_row_invalid(c->valid, i);
    }
}
void duckdb_vector_assign_string_element(duckdb_vector v, idx_t i, const char *text) {
    duckdb_vector_assign_string_element_len(v, i, text, text ? strlen(text) : 0);
}
/* Chunk boundaries align with validity words. Fall back to checked
 * cell conversion if a column needs a cast or other representation. */
bool dc_chunk_columns(duckdb_data_chunk h, const column_store *t, dc_chunk_input *out) {
    chunk_view *v = h->internal_ptr;
    for (int j = 0; j < t->width; ++j) {
        const vector_view *view = v->views + j;
        if (view->failed || !r_same(view->col->type, t->types[j]) || (!integral(t->types[j]) && !dc_coded(t, j)))
            return false;
        out[j].data = (const char *)view->col->data + view->first * view->col->width;
        out[j].valid = view->col->valid + view->first / 64;
    }
    return true;
}

teal_status dc_read_chunk(duckdb_data_chunk h, idx_t j, idx_t i, dtype to, cell *out, char *buf) {
    chunk_view *v = h->internal_ptr;
    vector_view *view = v->views + j;
    column *c = view->col;
    size_t at = view->first + i;
    if (view->failed) return TEAL_INPUT;
    if (!duckdb_validity_row_is_valid(c->valid, at)) {
        *out = (cell){.is_null = 1};
        return TEAL_OK;
    }
    cell value = read_value(c, at, buf);
    if (c->id == DUCKDB_TYPE_VARCHAR) value.as.text = duckdb_string_t_data((duckdb_string_t *)c->data + at);
    TRY(r_valid_span(c->type, value));
    if (r_same(c->type, to)) {
        *out = value;
        return TEAL_OK;
    }
    TRY(dc_assign(value, c->type, to, out, buf));
    return r_valid_span(to, *out);
}
