/* Private, bounded staging. A flush holds the catalog write lock for
 * one atomic append. No pointer to a catalog slot survives the lock. */
#include "adapter.h"

typedef struct {
    struct _duckdb_appender handle;
    dc_database *db;
    dc_connection *session;
    uint64_t epoch;
    relation target;
    uint64_t identity;
    workspace memory;
    column_store pending;
    cell row[TEAL_FIELDS];
    char small[TEAL_FIELDS][48];
    uint8_t columns[TEAL_FIELDS];
    unsigned active, filled;
    duckdb_error_type error;
    const char *message;
    bool invalid, closed, fixed, allocated;
} appender;

static appender *get(duckdb_appender h) { return h ? h->internal_ptr : NULL; }
static duckdb_state fail(appender *a, duckdb_error_type code, const char *message) {
    if (a) {
        a->error = code;
        a->message = message;
    }
    return DuckDBError;
}
static bool open_for_write(const appender *a) { return a && !a->invalid && !a->closed; }
static unsigned width(const appender *a) { return a->active ? a->active : a->target.schema.count; }
static unsigned target(const appender *a, unsigned j) { return a->active ? a->columns[j] : j; }
static void clear_row(appender *a) {
    for (int j = 0; j < a->pending.width; j++) {
        cell v = a->row[j];
        if (!v.is_null && r_span(a->pending.types[j]) && v.as.text && v.as.text != a->small[j])
            r_release(&a->memory, (void *)v.as.text, (size_t)v.length + 1);
        a->row[j] = (cell){.is_null = 1};
    }
    a->allocated = false;
    a->filled = 0;
}

duckdb_state duckdb_appender_create_ext(duckdb_connection conn, const char *catalog, const char *schema,
                                        const char *table, duckdb_appender *out) {
    if (!out) return DuckDBError;
    *out = NULL;
    dc_connection *c = dc_conn(conn);
    if (!c || !table) return DuckDBError;
    appender *a = calloc(1, sizeof(*a));
    if (!a) return DuckDBError;
    *out = &a->handle;
    a->handle.internal_ptr = a;
    a->invalid = true;
    a->db = c->db;
    a->session = c;
    dc_session_retain(c);
    if ((schema && *schema && strcasecmp(schema, "main")) ||
        (catalog && *catalog && strcasecmp(catalog, "memory")))
        return fail(a, DUCKDB_ERROR_CATALOG, "Unknown catalog or schema");
    if (pthread_rwlock_wrlock(&a->db->lock)) return fail(a, DUCKDB_ERROR_CONNECTION, "Catalog lock unavailable");
    a->epoch = c->epoch;
    source *src = c->state == DC_ABORTED || dc_pin(c) ? NULL : r_find(dc_view(c), table);
    if (src && src->kind == R_STORED && !a->db->options.read_only) {
        a->target = src->spec;
        a->identity = src->store->identity;
        a->memory.max = a->db->memory.max;
        a->pending.work = &a->memory;
        a->pending.width = src->store->width;
        a->pending.coded = src->store->coded;
        a->pending.plain = src->store->plain;
        memcpy(a->pending.types, src->store->types, sizeof(a->pending.types));
        a->fixed = true;
        for (int j = 0; j < a->pending.width; ++j)
            if (r_span(a->pending.types[j]) && !dc_coded(&a->pending, j)) a->fixed = false;
        clear_row(a);
        a->invalid = false;
    }
    pthread_rwlock_unlock(&a->db->lock);
    return a->invalid ? fail(a, DUCKDB_ERROR_CATALOG, "Writable table not found") : DuckDBSuccess;
}
duckdb_state duckdb_appender_create(duckdb_connection c, const char *schema, const char *table,
                                    duckdb_appender *out) {
    return duckdb_appender_create_ext(c, NULL, schema, table, out);
}
const char *duckdb_appender_error(duckdb_appender h) {
    appender *a = get(h);
    return a ? a->message : NULL;
}
duckdb_error_data duckdb_appender_error_data(duckdb_appender h) {
    appender *a = get(h);
    return a ? duckdb_create_error_data(a->error, a->message ? a->message : "") : NULL;
}
idx_t duckdb_appender_column_count(duckdb_appender h) {
    appender *a = get(h);
    return a ? width(a) : 0;
}
duckdb_logical_type duckdb_appender_column_type(duckdb_appender h, idx_t col) {
    appender *a = get(h);
    return a && col < width(a) ? dc_logical(a->pending.types[target(a, (unsigned)col)]) : NULL;
}

static teal_status publish(appender *a) {
    source *src = r_find(dc_view(a->session), a->target.name);
    if (!src || src->kind != R_STORED || src->store->identity != a->identity) return TEAL_CATALOG_ERROR;
    TRY(dc_writable(src));
    column_store *table = src->store;
    size_t first = table->n;
    /* A new empty target has no committed dictionary or index to
     * reconcile. Transfer the complete staging allocation under the
     * write lock, preserving table identity and the resident budget. */
    if (!first && !table->first && !table->dict.capacity && !table->indexed &&
        a->memory.used <= r_available(table->work)) {
        dc_move_blocks(table, &a->pending);
        table->dict = a->pending.dict;
        src->rows = table->n;
        r_charge(table->work, a->memory.used);
        a->memory.used = 0;
        a->pending.dict = (dc_dictionary){0};
        return TEAL_OK;
    }
    if (a->fixed && dc_link_staged(table, &a->pending)) {
        src->rows = table->n;
        return TEAL_OK;
    }
    teal_status rc = dc_copy_rows(table, &a->pending);
    src->rows = table->n;
    return rc;
}

duckdb_state duckdb_appender_flush(duckdb_appender h) {
    appender *a = get(h);
    if (!open_for_write(a)) return DuckDBError;
    if (a->filled) return fail(a, DUCKDB_ERROR_INVALID_INPUT, "Cannot flush an incomplete row");
    if (!a->pending.n) return DuckDBSuccess;
    if (pthread_rwlock_wrlock(&a->db->lock)) return fail(a, DUCKDB_ERROR_CONNECTION, "Catalog lock unavailable");
    dc_connection *c = a->session;
    bool conflict = a->epoch != c->epoch || c->state == DC_ABORTED || dc_conflict(c, a->target.name, false);
    bool automatic = false;
    teal_status rc = conflict ? TEAL_INVALID : dc_auto_begin(c, &automatic);
    if (!rc) rc = publish(a);
    if (!rc) r_find(dc_view(c), a->target.name)->store->revision = ++a->db->revision;
    else if (c->state == DC_ACTIVE && c->epoch == a->epoch) c->state = DC_ABORTED;
    if (dc_auto_end(c, automatic, rc != TEAL_OK)) rc = TEAL_IO;
    pthread_rwlock_unlock(&a->db->lock);
    dc_discard_rows(&a->pending);
    if (!rc) return DuckDBSuccess;
    a->invalid = true;
    if (conflict) return fail(a, DUCKDB_ERROR_TRANSACTION, "Appender transaction ended or conflicted");
    return fail(a, dc_error_type(rc), teal_status_string(rc));
}
duckdb_state duckdb_appender_clear(duckdb_appender h) {
    appender *a = get(h);
    if (!open_for_write(a)) return DuckDBError;
    clear_row(a);
    dc_discard_rows(&a->pending);
    return DuckDBSuccess;
}
duckdb_state duckdb_appender_close(duckdb_appender h) {
    appender *a = get(h);
    if (!a || a->invalid) return DuckDBError;
    if (!a->closed && duckdb_appender_flush(h)) return DuckDBError;
    a->closed = true;
    return DuckDBSuccess;
}
duckdb_state duckdb_appender_destroy(duckdb_appender *h) {
    appender *a = h ? get(*h) : NULL;
    if (!a) return DuckDBError;
    duckdb_state rc = duckdb_appender_close(*h);
    *h = NULL;
    clear_row(a);
    dc_discard_rows(&a->pending);
    dc_session_release(a->session);
    free(a);
    return rc;
}
duckdb_state duckdb_appender_add_column(duckdb_appender h, const char *name) {
    appender *a = get(h);
    if (!open_for_write(a) || !name) return DuckDBError;
    unsigned j = 0;
    while (j < a->target.schema.count && strcasecmp(name, a->target.schema.fields[j].name)) ++j;
    if (j == a->target.schema.count) return fail(a, DUCKDB_ERROR_INVALID_INPUT, "Unknown column");
    for (unsigned i = 0; i < a->active; i++)
        if (a->columns[i] == j) return fail(a, DUCKDB_ERROR_INVALID_INPUT, "Duplicate column");
    if (duckdb_appender_flush(h)) return DuckDBError;
    /* A partial column list must not reuse values from a full row. */
    clear_row(a);
    a->columns[a->active++] = (uint8_t)j;
    return DuckDBSuccess;
}
duckdb_state duckdb_appender_clear_columns(duckdb_appender h) {
    if (duckdb_appender_flush(h)) return DuckDBError;
    get(h)->active = 0;
    return DuckDBSuccess;
}
duckdb_state duckdb_appender_begin_row(duckdb_appender h) {
    return open_for_write(get(h)) ? DuckDBSuccess : DuckDBError;
}
duckdb_state duckdb_appender_end_row(duckdb_appender h) {
    appender *a = get(h);
    if (!open_for_write(a)) return DuckDBError;
    if (a->filled != width(a)) return fail(a, DUCKDB_ERROR_INVALID_INPUT, "Incomplete row");
    dc_dictionary saved = a->pending.dict;
    size_t before = a->pending.n;
    teal_status rc = a->fixed ? dc_bulk_row(&a->pending, a->row, &saved) : dc_append(&a->pending, &saved, a->row);
    if (rc) dc_truncate(&a->pending, before);
    if (rc || a->pending.dict.count != saved.count) dc_end_words(&a->pending.dict, &saved, &a->memory, !rc);
    if (rc) return fail(a, dc_error_type(rc), teal_status_string(rc));
    /* Full rows overwrite every field before the next commit. */
    if (a->active || a->allocated) clear_row(a);
    else a->filled = 0;
    return DuckDBSuccess;
}

static duckdb_state put(duckdb_appender h, dtype from, cell v) {
    appender *a = get(h);
    if (!open_for_write(a)) return DuckDBError;
    if (a->filled == width(a)) return fail(a, DUCKDB_ERROR_INVALID_INPUT, "Too many values for row");
    unsigned col = target(a, a->filled);
    dtype type = a->pending.types[col];
    /* Integer and Boolean append calls already supply a value of
     * the declared width. Narrowing still uses the checked conversion below. */
    if (v.is_null || (type.id == from.id && (integral(from) || from.id == TEAL_BOOLEAN))) {
        a->row[col] = v;
        ++a->filled;
        return DuckDBSuccess;
    }
    char buf[R_SCRATCH];
    cell converted;
    if (r_valid_span(from, v)) return fail(a, DUCKDB_ERROR_INVALID_INPUT, "Invalid value for column");
    if (r_same(from, type)) converted = v;
    else if (dc_assign(v, from, type, &converted, buf) || r_valid_span(type, converted))
        return fail(a, DUCKDB_ERROR_INVALID_INPUT, "Invalid value for column");
    if (!converted.is_null && r_span(type)) {
        char *copy = converted.length < sizeof(a->small[col])
                         ? a->small[col]
                         : r_reserve(&a->memory, (size_t)converted.length + 1);
        if (!copy) return fail(a, DUCKDB_ERROR_OUT_OF_MEMORY, "Appender memory limit");
        memcpy(copy, converted.as.text, converted.length);
        a->allocated |= copy != a->small[col];
        copy[converted.length] = 0;
        converted.as.text = copy;
    }
    a->row[col] = converted;
    a->filled++;
    return DuckDBSuccess;
}
#define APPEND_INT(name, type, kind) \
    duckdb_state duckdb_append_##name(duckdb_appender h, type v) { return put(h, KIND(kind), (cell){.as.i = v}); }
APPEND_INT(bool, bool, TEAL_BOOLEAN)
APPEND_INT(int8, int8_t, TEAL_INTEGER)
APPEND_INT(int16, int16_t, TEAL_INTEGER)
APPEND_INT(int32, int32_t, TEAL_INTEGER)
APPEND_INT(int64, int64_t, TEAL_BIGINT)
APPEND_INT(uint8, uint8_t, TEAL_INTEGER)
APPEND_INT(uint16, uint16_t, TEAL_INTEGER)
APPEND_INT(uint32, uint32_t, TEAL_BIGINT)
#undef APPEND_INT
duckdb_state duckdb_append_hugeint(duckdb_appender h, duckdb_hugeint v) {
    char buf[R_SCRATCH];
    cell x;
    r_wide_cell(dc_unpack(v), &x, buf);
    return put(h, KIND(TEAL_HUGEINT), x);
}
duckdb_state duckdb_append_uint64(duckdb_appender h, uint64_t v) {
    return duckdb_append_hugeint(h, (duckdb_hugeint){.lower = v});
}
duckdb_state duckdb_append_double(duckdb_appender h, double v) {
    return put(h, KIND(TEAL_DOUBLE), (cell){.as.real = v});
}
duckdb_state duckdb_append_float(duckdb_appender h, float v) {
    return put(h, KIND(TEAL_FLOAT), (cell){.as.real = v});
}
duckdb_state duckdb_append_date(duckdb_appender h, duckdb_date v) {
    return put(h, KIND(TEAL_DATE), (cell){.as.i = v.days});
}
duckdb_state duckdb_append_timestamp(duckdb_appender h, duckdb_timestamp v) {
    return put(h, KIND(TEAL_TIMESTAMP), (cell){.as.i = v.micros});
}
duckdb_state duckdb_append_null(duckdb_appender h) { return put(h, KIND(TEAL_BIGINT), (cell){.is_null = 1}); }
duckdb_state duckdb_append_default(duckdb_appender h) { return duckdb_append_null(h); }
duckdb_state duckdb_append_varchar_length(duckdb_appender h, const char *s, idx_t n) {
    if (!s || n > TEAL_MAX_TEXT) return fail(get(h), DUCKDB_ERROR_INVALID_INPUT, "Invalid text");
    return put(h, KIND(TEAL_TEXT), (cell){.as.text = s, .length = (uint32_t)n});
}
duckdb_state duckdb_append_varchar(duckdb_appender h, const char *s) {
    return duckdb_append_varchar_length(h, s, s ? strlen(s) : 0);
}
duckdb_state duckdb_append_data_chunk(duckdb_appender h, duckdb_data_chunk chunk) {
    appender *a = get(h);
    if (!open_for_write(a)) return DuckDBError;
    if (a->filled || !chunk || duckdb_data_chunk_get_column_count(chunk) != width(a))
        return fail(a, DUCKDB_ERROR_INVALID_INPUT, "Expected a complete chunk with matching width");
    size_t before = a->pending.n;
    dc_dictionary saved = a->pending.dict;
    idx_t n = duckdb_data_chunk_get_size(chunk);
    dc_chunk_input inputs[TEAL_FIELDS];
    bool direct = !a->active && dc_chunk_columns(chunk, &a->pending, inputs);
    teal_status rc = direct ? dc_stage_vectors(&a->pending, &saved, inputs, n) : TEAL_OK;
    for (idx_t i = 0; !direct && !rc && i < n; i++) {
        cell row[TEAL_FIELDS];
        char scratch[TEAL_FIELDS][R_SCRATCH];
        for (int j = 0; j < a->pending.width; j++) row[j].is_null = 1;
        for (unsigned j = 0; j < width(a) && !rc; j++) {
            unsigned k = target(a, j);
            rc = dc_read_chunk(chunk, j, i, a->pending.types[k], row + k, scratch[k]);
        }
        if (!rc) rc = dc_append(&a->pending, &saved, row);
    }
    if (rc) dc_truncate(&a->pending, before);
    dc_end_words(&a->pending.dict, &saved, &a->memory, !rc);
    if (rc) return fail(a, dc_error_type(rc), teal_status_string(rc));
    return DuckDBSuccess;
}
