#include "adapter.h"

duckdb_state duckdb_prepare(duckdb_connection conn, const char *sql, duckdb_prepared_statement *out) {
    if (!out) return DuckDBError;
    *out = NULL;
    if (!conn || !sql) return DuckDBError;
    dc_statement *s = calloc(1, sizeof(*s));
    if (!s) return DuckDBError;
    s->session = dc_conn(conn);
    dc_session_retain(s->session);
    s->db = s->session->db;
    s->handle.internal_ptr = s;
    *out = &s->handle;
    teal_error e = {0};
    int lock = s->session->state == DC_ACTIVE && !s->session->snapshot ? pthread_rwlock_wrlock(&s->db->lock)
                                                                       : pthread_rwlock_rdlock(&s->db->lock);
    if (lock) {
        s->error = DUCKDB_ERROR_CONNECTION;
        strcpy(s->message, "catalog lock unavailable");
        return DuckDBError;
    }
    teal_status rc = dc_bind_sql(s, sql, &e);
    if (rc && s->session->state == DC_ACTIVE) s->session->state = DC_ABORTED;
    pthread_rwlock_unlock(&s->db->lock);
    if (!rc) return DuckDBSuccess;
    s->error = dc_error_type(rc);
    snprintf(s->message, sizeof(s->message), "%s: %s (byte %zu)", teal_catalog_error_class(rc),
             e.message ? e.message : teal_status_string(rc), e.offset);
    return DuckDBError;
}
void duckdb_destroy_prepare(duckdb_prepared_statement *h) {
    if (!h || !*h) return;
    dc_statement *s = dc_stmt(*h);
    for (int i = 0; i < s->count; i++) free(s->param[i].owned);
    teal_program_destroy(s->program);
    teal_program_destroy(s->returning);
    free(s->projection);
    free(s->return_sql);
    free(s->sql);
    dc_session_release(s->session);
    free(s);
    *h = NULL;
}
const char *duckdb_prepare_error(duckdb_prepared_statement h) {
    dc_statement *s = dc_stmt(h);
    return s && s->error ? s->message : NULL;
}
idx_t duckdb_nparams(duckdb_prepared_statement h) {
    dc_statement *s = dc_stmt(h);
    return s && !s->error ? s->count : 0;
}
static dc_param *arg(duckdb_prepared_statement h, idx_t i) {
    return i && i <= duckdb_nparams(h) ? &dc_stmt(h)->param[i - 1] : NULL;
}
const char *duckdb_parameter_name(duckdb_prepared_statement h, idx_t i) {
    dc_param *v = arg(h, i);
    return v ? dc_copy(v->name, strlen(v->name)) : NULL;
}
duckdb_state duckdb_bind_parameter_index(duckdb_prepared_statement h, idx_t *idx, const char *name) {
    if (!idx || !name) return DuckDBError;
    for (idx_t i = 1; i <= duckdb_nparams(h); i++)
        if (!strcasecmp(name, arg(h, i)->name)) {
            *idx = i;
            return DuckDBSuccess;
        }
    return DuckDBError;
}
duckdb_type duckdb_param_type(duckdb_prepared_statement h, idx_t i) {
    dc_param *v = arg(h, i);
    if (!v) return DUCKDB_TYPE_INVALID;
    if (v->typed && !v->conflicting) return dc_type(v->hint);
    if (!v->bound) return DUCKDB_TYPE_INVALID;
    return v->value.is_null ? DUCKDB_TYPE_SQLNULL : dc_type(v->type);
}
duckdb_logical_type duckdb_param_logical_type(duckdb_prepared_statement h, idx_t i) {
    dc_param *v = arg(h, i);
    if (!v) return NULL;
    if (v->typed && !v->conflicting) return dc_logical(v->hint);
    if (!v->bound) return NULL;
    if (v->value.is_null) return duckdb_create_logical_type(DUCKDB_TYPE_SQLNULL);
    return dc_logical(v->type);
}
duckdb_statement_type duckdb_prepared_statement_type(duckdb_prepared_statement h) {
    dc_statement *s = dc_stmt(h);
    return s && !s->error ? s->kind : DUCKDB_STATEMENT_TYPE_INVALID;
}
static bool unresolved(dc_statement *s) {
    if (s->unknown_columns) return true;
    for (int i = 0; i < s->count; i++)
        if (!s->param[i].typed) return true;
    return false;
}
idx_t duckdb_prepared_statement_column_count(duckdb_prepared_statement h) {
    dc_statement *s = dc_stmt(h);
    if (!s || s->error) return 0;
    if (s->returning) return dc_output_schema(s->returning)->count;
    return s->kind == DUCKDB_STATEMENT_TYPE_SELECT && !unresolved(s) ? dc_output_schema(s->program)->count : 1;
}
const char *duckdb_prepared_statement_column_name(duckdb_prepared_statement h, idx_t i) {
    if (i >= duckdb_prepared_statement_column_count(h)) return NULL;
    dc_statement *s = dc_stmt(h);
    if (s->returning)
        return dc_copy(dc_output_schema(s->returning)->fields[i].name,
                       strlen(dc_output_schema(s->returning)->fields[i].name));
    const char *name = s->command || s->kind == DUCKDB_STATEMENT_TYPE_DROP ? "Success" : "Count";
    if (s->kind == DUCKDB_STATEMENT_TYPE_SELECT) name = unresolved(s) ? "unknown" : s->schema.fields[i].name;
    else if (s->kind == DUCKDB_STATEMENT_TYPE_EXPLAIN) name = "plan";
    return dc_copy(name, strlen(name));
}
duckdb_type duckdb_prepared_statement_column_type(duckdb_prepared_statement h, idx_t i) {
    if (i >= duckdb_prepared_statement_column_count(h)) return DUCKDB_TYPE_INVALID;
    dc_statement *s = dc_stmt(h);
    if (s->returning) return dc_type(dc_output_schema(s->returning)->fields[i].type);
    if (s->command || s->kind == DUCKDB_STATEMENT_TYPE_DROP) return DUCKDB_TYPE_BOOLEAN;
    if (s->kind == DUCKDB_STATEMENT_TYPE_EXPLAIN) return DUCKDB_TYPE_VARCHAR;
    if (s->kind != DUCKDB_STATEMENT_TYPE_SELECT) return DUCKDB_TYPE_BIGINT;
    return unresolved(s) ? DUCKDB_TYPE_INVALID : dc_type(dc_output_schema(s->program)->fields[i].type);
}
duckdb_logical_type duckdb_prepared_statement_column_logical_type(duckdb_prepared_statement h, idx_t i) {
    if (i >= duckdb_prepared_statement_column_count(h)) return NULL;
    duckdb_type t = duckdb_prepared_statement_column_type(h, i);
    if (t == DUCKDB_TYPE_DECIMAL) {
        dc_statement *s = dc_stmt(h);
        return dc_logical(dc_output_schema(s->returning ? s->returning : s->program)->fields[i].type);
    }
    return duckdb_create_logical_type(t);
}

duckdb_state duckdb_clear_bindings(duckdb_prepared_statement h) {
    dc_statement *s = dc_stmt(h);
    if (!s || s->error) return DuckDBError;
    for (int i = 0; i < s->count; i++) {
        dc_param *v = s->param + i;
        free(v->owned);
        v->owned = NULL;
        v->bound = false;
        v->value = (cell){0};
    }
    return DuckDBSuccess;
}
static duckdb_state bind_cell(duckdb_prepared_statement h, idx_t i, dtype type, cell value) {
    dc_param *v = arg(h, i);
    if (!v || r_valid(type, value)) return DuckDBError;
    char *copy = NULL;
    if (!value.is_null && r_span(type)) {
        copy = dc_copy(value.as.text, value.length);
        if (!copy) return DuckDBError;
        value.as.text = copy;
    }
    free(v->owned);
    v->owned = copy;
    v->value = value;
    v->type = type;
    v->bound = true;
    return DuckDBSuccess;
}
duckdb_state duckdb_bind_null(duckdb_prepared_statement h, idx_t i) {
    return bind_cell(h, i, KIND(TEAL_BIGINT), (cell){.is_null = 1});
}
#define BIND_INT(name, type, kind)                                                      \
    duckdb_state duckdb_bind_##name(duckdb_prepared_statement h, idx_t i, type value) { \
        return bind_cell(h, i, KIND(kind), (cell){.as.i = value});                      \
    }
BIND_INT(boolean, bool, TEAL_BOOLEAN)
BIND_INT(int8, int8_t, TEAL_INTEGER)
BIND_INT(int16, int16_t, TEAL_INTEGER)
BIND_INT(int32, int32_t, TEAL_INTEGER)
BIND_INT(int64, int64_t, TEAL_BIGINT)
BIND_INT(uint8, uint8_t, TEAL_INTEGER)
BIND_INT(uint16, uint16_t, TEAL_INTEGER)
BIND_INT(uint32, uint32_t, TEAL_BIGINT)
#undef BIND_INT
duckdb_state duckdb_bind_hugeint(duckdb_prepared_statement h, idx_t i, duckdb_hugeint v) {
    char scratch[R_SCRATCH];
    cell c;
    r_wide_cell(dc_unpack(v), &c, scratch);
    return bind_cell(h, i, KIND(TEAL_HUGEINT), c);
}
duckdb_state duckdb_bind_uint64(duckdb_prepared_statement h, idx_t i, uint64_t v) {
    if (v <= INT64_MAX) return duckdb_bind_int64(h, i, (int64_t)v);
    return duckdb_bind_hugeint(h, i, (duckdb_hugeint){.lower = v});
}
duckdb_state duckdb_bind_decimal(duckdb_prepared_statement h, idx_t i, duckdb_decimal v) {
    __int128 wide = dc_unpack(v.value);
    if (v.width > 18) {
        if (!dc_stmt(h) || dc_stmt(h)->db->options.sql.compact_decimals) return DuckDBError;
        char scratch[R_SCRATCH];
        cell value;
        r_wide_cell(wide, &value, scratch);
        return bind_cell(h, i, (dtype){TEAL_DECIMAL, v.width, v.scale}, value);
    }
    if (wide < INT64_MIN || wide > INT64_MAX) return DuckDBError;
    return bind_cell(h, i, (dtype){TEAL_DECIMAL, v.width, v.scale}, (cell){.as.i = (int64_t)wide});
}
duckdb_state duckdb_bind_double(duckdb_prepared_statement h, idx_t i, double value) {
    return bind_cell(h, i, KIND(TEAL_DOUBLE), (cell){.as.real = value});
}
duckdb_state duckdb_bind_float(duckdb_prepared_statement h, idx_t i, float value) {
    return bind_cell(h, i, KIND(TEAL_FLOAT), (cell){.as.real = value});
}
duckdb_state duckdb_bind_date(duckdb_prepared_statement h, idx_t i, duckdb_date value) {
    return bind_cell(h, i, KIND(TEAL_DATE), (cell){.as.i = value.days});
}
duckdb_state duckdb_bind_timestamp(duckdb_prepared_statement h, idx_t i, duckdb_timestamp value) {
    return bind_cell(h, i, KIND(TEAL_TIMESTAMP), (cell){.as.i = value.micros});
}
duckdb_state duckdb_bind_timestamp_tz(duckdb_prepared_statement h, idx_t i, duckdb_timestamp value) {
    return bind_cell(h, i, KIND(TEAL_TIMESTAMP_TZ), (cell){.as.i = value.micros});
}
duckdb_state duckdb_bind_varchar_length(duckdb_prepared_statement h, idx_t i, const char *s, idx_t n) {
    if (!s || n > TEAL_MAX_TEXT) return DuckDBError;
    return bind_cell(h, i, KIND(TEAL_TEXT), (cell){.as.text = s, .length = (uint32_t)n});
}
duckdb_state duckdb_bind_varchar(duckdb_prepared_statement h, idx_t i, const char *s) {
    return s ? duckdb_bind_varchar_length(h, i, s, strlen(s)) : DuckDBError;
}

duckdb_state duckdb_execute_prepared(duckdb_prepared_statement h, duckdb_result *out) {
    dc_statement *s = dc_stmt(h);
    if (out) *out = (duckdb_result){0};
    if (!s) return dc_fail(out, DUCKDB_ERROR_INVALID_INPUT, "invalid prepared statement");
    if (s->error) return dc_fail(out, s->error, s->message);
    for (unsigned i = 0; i < s->count; i++)
        if (!s->param[i].bound)
            return dc_fail(out, DUCKDB_ERROR_INVALID_INPUT, "missing prepared statement parameters");
    return dc_execute(s, out);
}
duckdb_state duckdb_query(duckdb_connection conn, const char *sql, duckdb_result *out) {
    duckdb_prepared_statement stmt = NULL;
    if (out) *out = (duckdb_result){0};
    duckdb_state rc = duckdb_prepare(conn, sql, &stmt);
    if (!stmt) return dc_fail(out, DUCKDB_ERROR_INVALID_INPUT, "invalid connection or SQL");
    dc_stmt(stmt)->direct = true;
    if (rc != DuckDBSuccess) rc = dc_fail(out, dc_stmt(stmt)->error, duckdb_prepare_error(stmt));
    else rc = duckdb_execute_prepared(stmt, out);
    duckdb_destroy_prepare(&stmt);
    return rc;
}
