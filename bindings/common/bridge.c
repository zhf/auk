#include "adapter.h"
#include "bridge.h"
#include "integer.h"

void tb_clear(tb_request *r) {
    free(r->op);
    free(r->text);
    for (size_t i = 0; i < TB_MAX_ARGS; ++i) {
        free(r->args[i].name);
        free(r->args[i].value);
    }
}

void tb_close(tb_handle *h) {
    if (!h) return;
    switch (h->kind) {
    case TB_DATABASE: duckdb_close(&h->as.db); break;
    case TB_CONNECTION: duckdb_disconnect(&h->as.conn); break;
    case TB_STATEMENT: duckdb_destroy_prepare(&h->as.stmt); break;
    case TB_RESULT: duckdb_destroy_result(&h->as.result); break;
    case TB_CLOSED: break;
    }
    h->kind = TB_CLOSED;
}
void tb_free(tb_handle *h) {
    tb_close(h);
    free(h);
}

static void error(tb_request *r, int code, const char *message) {
    r->error = code ? code : DUCKDB_ERROR_INVALID_INPUT;
    snprintf(r->message, sizeof(r->message), "%s", message ? message : "Teal operation failed");
}

static void open_db(tb_request *r, tb_handle *out) {
    duckdb_config cfg = NULL;
    if (duckdb_create_config(&cfg)) {
        error(r, DUCKDB_ERROR_OUT_OF_MEMORY, "cannot allocate config");
        return;
    }
    duckdb_set_config(cfg, "teal_wide_decimals", "true");
    for (size_t i = 0; i < r->count; ++i) {
        if (duckdb_set_config(cfg, r->args[i].name, r->args[i].value)) {
            error(r, DUCKDB_ERROR_SETTINGS, "unknown configuration key or invalid value");
            break;
        }
    }
    out->kind = TB_DATABASE;
    char *message = NULL;
    if (!r->error && duckdb_open_ext(r->text, &out->as.db, cfg, &message)) error(r, DUCKDB_ERROR_IO, message);
    duckdb_free(message);
    duckdb_destroy_config(&cfg);
}

static duckdb_state bind(duckdb_prepared_statement s, idx_t i, const tb_argument *a) {
    const char *p = a->value;
    size_t n = strlen(p);
    switch (a->tag) {
    case 'n': return duckdb_bind_null(s, i);
    case 'b': return duckdb_bind_boolean(s, i, *p == '1');
    case 's': return duckdb_bind_varchar_length(s, i, p, n);
    case 'i':
    case 'I': {
        __int128 x;
        if (!r_parse_wide(p, n, &x)) return DuckDBError;
        if (a->tag == 'i' && x >= INT32_MIN && x <= INT32_MAX) return duckdb_bind_int32(s, i, (int32_t)x);
        if (x >= INT64_MIN && x <= INT64_MAX) return duckdb_bind_int64(s, i, (int64_t)x);
        return duckdb_bind_hugeint(s, i, dc_pack(x));
    }
    case 'f': {
        char *end;
        double x = strtod(p, &end);
        return end == p || *end || !isfinite(x) ? DuckDBError : duckdb_bind_double(s, i, x);
    }
    case 'd': {
        const char *dot = strchr(p, '.');
        size_t scale = dot ? strlen(dot + 1) : 0;
        size_t integer = dot ? (size_t)(dot - p) : n;
        integer -= integer && *p == '-';
        if (integer == 1 && p[*p == '-'] == '0' && scale) integer = 0;
        if (n >= R_SCRATCH || (!integer && !scale) || integer + scale > 38) return DuckDBError;
        dtype t = {TEAL_DECIMAL, (uint8_t)(integer + scale), (uint8_t)scale};
        char buf[R_SCRATCH];
        cell v, text = {.as.text = p, .length = (uint32_t)n};
        if (r_cast(text, KIND(TEAL_TEXT), t, &v, buf, true)) return DuckDBError;
        return duckdb_bind_decimal(s, i, (duckdb_decimal){t.precision, t.scale, dc_pack(r_wide(v, t))});
    }
    case 'D':
    case 't':
    case 'z': {
        cell text = {.as.text = p, .length = (uint32_t)n}, v;
        char buf[R_SCRATCH];
        dtype t = KIND(a->tag == 'D' ? TEAL_DATE : a->tag == 't' ? TEAL_TIMESTAMP : TEAL_TIMESTAMP_TZ);
        if (r_cast(text, KIND(TEAL_TEXT), t, &v, buf, true)) return DuckDBError;
        if (a->tag == 'D') return duckdb_bind_date(s, i, (duckdb_date){(int32_t)v.as.i});
        duckdb_timestamp stamp = {v.as.i};
        return a->tag == 'z' ? duckdb_bind_timestamp_tz(s, i, stamp) : duckdb_bind_timestamp(s, i, stamp);
    }
    default: return DuckDBError;
    }
}

static void execute(tb_request *r, duckdb_prepared_statement s, tb_handle *out) {
    out->kind = TB_RESULT;
    if (r->count != duckdb_nparams(s)) {
        error(r, DUCKDB_ERROR_INVALID_INPUT, "parameter count mismatch");
        return;
    }
    duckdb_clear_bindings(s);
    uint32_t seen = 0;
    for (size_t j = 0; j < r->count; ++j) {
        const tb_argument *a = r->args + j;
        idx_t index = j + 1;
        if ((*a->name && duckdb_bind_parameter_index(s, &index, a->name)) || index < 1 || index > TB_MAX_ARGS ||
            (seen & (UINT32_C(1) << (index - 1)))) {
            error(r, DUCKDB_ERROR_INVALID_INPUT, "unknown or repeated parameter name");
            break;
        }
        seen |= UINT32_C(1) << (index - 1);
        if (bind(s, index, a)) {
            error(r, DUCKDB_ERROR_CONVERSION, "invalid or out-of-range bound value");
            break;
        }
    }
    duckdb_result *result = &out->as.result;
    if (!r->error && duckdb_execute_prepared(s, result))
        error(r, duckdb_result_error_type(result), duckdb_result_error(result));
    duckdb_clear_bindings(s);
}

tb_handle *tb_run(tb_request *r) {
    tb_handle *parent = r->parent;
    tb_kind kind = parent ? parent->kind : TB_CLOSED;
    if (!strcmp(r->op, "close")) {
        tb_close(parent);
        return NULL;
    }
    tb_handle *out = calloc(1, sizeof(*out));
    if (!out) {
        error(r, DUCKDB_ERROR_OUT_OF_MEMORY, "unable to allocate handle");
        return NULL;
    }
    if (!strcmp(r->op, "open") && !parent) open_db(r, out);
    else if (!strcmp(r->op, "connect") && kind == TB_DATABASE) {
        out->kind = TB_CONNECTION;
        if (duckdb_connect(parent->as.db, &out->as.conn)) error(r, DUCKDB_ERROR_CONNECTION, "connect failed");
    } else if (!strcmp(r->op, "execute") && kind == TB_STATEMENT) execute(r, parent->as.stmt, out);
    else if ((!strcmp(r->op, "prepare") || !strcmp(r->op, "query")) && kind == TB_CONNECTION) {
        duckdb_prepared_statement s = NULL;
        if (duckdb_prepare(parent->as.conn, r->text, &s)) {
            error(r, s ? dc_stmt(s)->error : DUCKDB_ERROR_OUT_OF_MEMORY, duckdb_prepare_error(s));
        } else if (!strcmp(r->op, "prepare")) {
            out->kind = TB_STATEMENT;
            out->as.stmt = s;
            s = NULL;
        } else execute(r, s, out);
        duckdb_destroy_prepare(&s);
    } else error(r, DUCKDB_ERROR_CONNECTION, "closed or invalid handle");
    if (r->error) {
        tb_free(out);
        return NULL;
    }
    return out;
}

const char *tb_type(duckdb_result *r, idx_t col, char *buf) { return dc_column_label(r, col, buf); }
