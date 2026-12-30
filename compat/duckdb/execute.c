#include "order.h"

static bool numeric_type(dtype t) { return r_integer(t) || t.id == TEAL_DECIMAL || r_real(t); }

teal_status dc_assign(cell value, dtype from, dtype to, cell *out, char *buf) {
    if (value.is_null || r_same(from, to)) {
        *out = value;
        return TEAL_OK;
    }
    if (from.id == TEAL_TEXT || to.id == TEAL_TEXT) return r_cast(value, from, to, out, buf, true);
    if ((from.id == TEAL_DATE && r_timestamp(to)) ||
        (r_timestamp(from) && (to.id == TEAL_DATE || r_timestamp(to))))
        return r_cast(value, from, to, out, buf, true);
    if (!numeric_type(from) || !numeric_type(to)) return TEAL_CONVERSION;
    if (r_real(from) && !r_real(to)) {
        double d = round(value.as.real * (double)r_pow128(to.scale));
        if (!isfinite(d) || d < -0x1p127 || d >= 0x1p127) return TEAL_CONVERSION;
        return r_narrow((__int128)d, to, out, buf) ? TEAL_CONVERSION : TEAL_OK;
    }
    return r_cast(value, from, to, out, buf, true);
}

static teal_status append_rows(column_store *table, teal_output *input, const uint8_t *map,
                               const dc_dictionary *saved) {
    const teal_schema *schema = teal_output_schema(input);
    const cell *values = NULL;
    while (true) {
        TRY(teal_output_next(input, &values));
        if (!values) return TEAL_OK;
        cell row[TEAL_FIELDS] = {0};
        char buf[TEAL_FIELDS][R_SCRATCH];
        for (int j = 0; j < table->width; j++) row[j].is_null = 1;
        for (unsigned j = 0; j < schema->count; j++) {
            unsigned target = map ? map[j] : j;
            TRY(dc_assign(values[j], schema->fields[j].type, table->types[target], row + target, buf[target]));
        }
        TRY(dc_append(table, saved, row));
    }
}
/* For a plain field projection, filling an unpublished table is the
 * materialization step. Keep expressions, self-inserts, filters, limits
 * and sorting on the normal execution path. */
static const source *projected_file(const dc_statement *s) {
    const teal_program *p = s->program;
    if (!p || s->kind != DUCKDB_STATEMENT_TYPE_CREATE || s->conditional || p->stages != 1 || p->params ||
        p->explain)
        return NULL;
    const stage *step = p->steps;
    if (!step->left || step->right || step->filter || step->distinct || step->norder || step->limit ||
        p->options[0].offset || step->having || r_aggregate(p, step))
        return NULL;
    for (unsigned i = 0; i < step->schema.count; i++)
        if (p->code[step->values[i]].op != OP_FIELD) return NULL;
    const source *file = r_find(dc_view(s->session), p->refs[step->left - 1].name);
    return file && file->kind != R_STORED ? file : NULL;
}

static teal_status create(dc_statement *s, teal_output *input, duckdb_result *out, const source *file,
                          teal_error *e) {
    dc_database *db = s->db;
    if (r_find(dc_view(s->session), s->target))
        return s->conditional ? dc_result(out, s, NULL, 0) : TEAL_CATALOG_ERROR;
    if (dc_view(s->session)->n >= R_TABLES) return TEAL_RESOURCE_LIMIT;
    column_store *store = dc_new_store(db, &s->schema);
    if (!store) return TEAL_NO_MEMORY;
    teal_status rc = TEAL_OK;
    if (file) {
        rc = dc_import(store, file, s->program, e);
    } else if (input) rc = append_rows(store, input, NULL, NULL);
    if (!rc && (input || file)) dc_index_columns(store);
    if (!rc) rc = dc_result(out, s, NULL, store->n);
    if (!rc) rc = dc_register_store(dc_view(s->session), s->target, &s->schema, store);
    if (rc) {
        dc_free_columns(store);
        if (out) duckdb_destroy_result(out);
    } else {
        store->identity = ++db->generation;
        store->revision = ++db->revision;
    }
    return rc;
}

static teal_status modify(dc_statement *s, teal_output *input, duckdb_result *out) {
    dc_database *db = s->db;
    if (s->kind == DUCKDB_STATEMENT_TYPE_CREATE) return create(s, input, out, NULL, NULL);
    source *src = r_find(dc_view(s->session), s->target);
    if (!src) return s->conditional ? dc_result(out, s, NULL, 0) : TEAL_CATALOG_ERROR;
    if (src->kind != R_STORED) return TEAL_READ_ONLY;
    size_t slot = (size_t)(src - dc_view(s->session)->entries);
    column_store *store = src->store;
    if (s->kind == DUCKDB_STATEMENT_TYPE_DROP) {
        TRY(dc_result(out, s, NULL, 0));
        dc_free_columns(store);
        r_remove_source(dc_view(s->session), slot);
        db->generation++;
        return TEAL_OK;
    }
    if (!r_equal_schema(&src->spec.schema, &s->schema)) return TEAL_INCOMPATIBLE;
    TRY(dc_writable(src));
    store = src->store;
    size_t first = store->n;
    dc_dictionary saved = store->dict;
    teal_status rc = append_rows(store, input, s->columns, &saved);
    if (!rc) rc = dc_result(out, s, NULL, store->n - first);
    if (rc) dc_truncate(store, first);
    dc_end_words(&store->dict, &saved, store->work, rc == TEAL_OK);
    src->rows = store->n;
    if (!rc && store->n != first) store->revision = ++db->revision;
    return rc;
}

duckdb_state dc_execute(dc_statement *s, duckdb_result *out) {
    dc_database *db = s->db;
    bool write = s->kind != DUCKDB_STATEMENT_TYPE_SELECT && s->kind != DUCKDB_STATEMENT_TYPE_EXPLAIN;
    dc_connection *c = s->session;
    bool exclusive = write || (c->state == DC_ACTIVE && !c->snapshot);
    int lock = exclusive ? pthread_rwlock_wrlock(&db->lock) : pthread_rwlock_rdlock(&db->lock);
    if (lock) return dc_fail(out, DUCKDB_ERROR_CONNECTION, "catalog lock unavailable");
    if (c->state == DC_ABORTED && s->command != DC_ROLLBACK && s->command != DC_COMMIT) {
        pthread_rwlock_unlock(&db->lock);
        return dc_fail(out, DUCKDB_ERROR_TRANSACTION, "transaction is aborted, please ROLLBACK");
    }
    if (s->command) {
        duckdb_state status = dc_control(s, out);
        if (status && c->state == DC_ACTIVE) c->state = DC_ABORTED;
        pthread_rwlock_unlock(&db->lock);
        return status;
    }
    teal_error e = {0};
    bool automatic = false;
    teal_status rc = write && db->options.read_only ? TEAL_READ_ONLY
                     : write                        ? dc_auto_begin(c, &automatic)
                                                    : dc_pin(c);
    if (!rc && write && dc_conflict(c, s->target, s->kind == DUCKDB_STATEMENT_TYPE_DROP)) {
        if (c->state == DC_ACTIVE) c->state = DC_ABORTED;
        dc_auto_end(c, automatic, true);
        pthread_rwlock_unlock(&db->lock);
        return dc_fail(out, DUCKDB_ERROR_TRANSACTION, "transaction conflict on table write");
    }
    if (!rc) rc = dc_compile(s, false, &e);
    teal_output *result = NULL;
    dc_order order;
    column_sink sink = {.stmt = s, .order = &order};
    const source *file = rc ? NULL : projected_file(s);
    if (!rc && s->projection) rc = dc_modify_rows(s, out, &e);
    else if (file) {
        rc = r_verify(dc_view(c), s->program);
        if (!rc) rc = create(s, NULL, out, file, &e);
    } else if (!rc && s->program) {
        cell args[R_PARAMS];
        for (int i = 0; i < s->slots; i++) args[i] = s->param[s->map[i]].value;
        teal_run_options options = {.max_bytes = db->options.max_bytes};
        bool direct = out && s->kind == DUCKDB_STATEMENT_TYPE_SELECT;
        rc = r_run_into(dc_view(c), s->program, args, s->slots, &options, &result, &e, direct ? &sink : NULL);
    }
    if (!rc && write && !file && !s->projection) rc = modify(s, result, out);
    duckdb_error_type commit_error = dc_auto_end(c, automatic, rc != TEAL_OK);
    if (commit_error) {
        if (out) duckdb_destroy_result(out);
        pthread_rwlock_unlock(&db->lock);
        teal_output_destroy(result);
        return dc_fail(out, commit_error, "could not commit catalog, close and reopen before retrying");
    }
    if (rc && c->state == DC_ACTIVE) c->state = DC_ABORTED;
    pthread_rwlock_unlock(&db->lock);
    if (rc) duckdb_destroy_result(&sink.result);
    else if (out && sink.result.internal_data) *out = sink.result;
    else if (!write) rc = dc_result(out, s, result, 0);
    teal_output_destroy(result);
    if (rc) return dc_status(out, rc, &e);
    return DuckDBSuccess;
}
