#include "adapter.h"

typedef struct {
    dc_statement *stmt;
    r_projection *match, *returning;
    const column_store *other;
    column_store *next;
    duckdb_result *out;
    size_t count;
} mutation;

/* UPDATE FROM reports every matching pair, but a single physical target
 * is stored once. DELETE USING reports a target only on its first match. */
static teal_status apply(mutation *m, const cell *old, const cell *values, bool first) {
    dc_statement *s = m->stmt;
    cell row[TEAL_FIELDS];
    char scratch[TEAL_FIELDS][R_SCRATCH];
    if (m->count == INT64_MAX) return TEAL_RESOURCE_LIMIT;
    ++m->count;
    const cell *returned = old;
    if (s->kind == DUCKDB_STATEMENT_TYPE_UPDATE) {
        const teal_schema *schema = dc_output_schema(s->program);
        memcpy(row, old, s->schema.count * sizeof(*row));
        for (unsigned i = 0; i < s->width; ++i) {
            unsigned target = s->columns[i], expr = s->expression[i];
            TRY(dc_assign(values[expr], schema->fields[expr].type, s->schema.fields[target].type, row + target,
                          scratch[target]));
        }
        if (first) TRY(dc_append(m->next, &(dc_dictionary){0}, row));
        returned = row;
    }
    if (m->returning) {
        bool matched;
        cell result[TEAL_FIELDS];
        TRY(r_project_row(m->returning, returned, NULL, &matched, result));
        TRY(dc_return_row(m->out, result));
    }
    return TEAL_OK;
}

static teal_status mutate(void *ctx, const cell *old) {
    mutation *m = ctx;
    cell values[TEAL_FIELDS], joined[TEAL_FIELDS];
    bool matched, seen = false;
    if (!m->other) {
        TRY(r_project_row(m->match, old, NULL, &matched, values));
        if (matched) return apply(m, old, values, true);
    } else {
        for (const dc_block *b = m->other->first; b; b = b->next) {
            for (size_t i = 0; i < b->count; ++i) {
                for (int j = 0; j < m->other->width; ++j)
                    joined[j] = dc_read(m->other, b->columns + j, (unsigned)j, i);
                TRY(r_project_row(m->match, old, joined, &matched, values));
                if (matched) {
                    TRY(apply(m, old, values, !seen));
                    if (m->stmt->kind == DUCKDB_STATEMENT_TYPE_DELETE) return TEAL_OK;
                    seen = true;
                }
            }
        }
    }
    return seen ? TEAL_OK : dc_append(m->next, &(dc_dictionary){0}, old);
}

teal_status dc_modify_rows(dc_statement *s, duckdb_result *out, teal_error *e) {
    teal_catalog *catalog = dc_view(s->session);
    source *target = r_find(catalog, s->target);
    if (!target || !target->store || !r_equal_schema(&target->spec.schema, &s->schema)) return TEAL_INCOMPATIBLE;
    cell args[R_PARAMS];
    for (int i = 0; i < s->slots; ++i) args[i] = s->param[s->map[i]].value;
    workspace work = {.max = s->db->options.max_bytes};
    mutation m = {.stmt = s, .out = out};
    const stage *step = &s->program->steps[s->program->stages - 1];
    if (step->right) {
        source *other = r_find(catalog, s->program->refs[step->right - 1].name);
        if (!other || !other->store) return TEAL_INCOMPATIBLE;
        m.other = other->store;
    }
    m.next = dc_empty_like(target->store);
    if (!m.next) return TEAL_NO_MEMORY;
    teal_status rc = r_projection_open(catalog, s->program, args, &work, e, &m.match);
    if (!rc && s->returning)
        rc = r_projection_open(catalog, s->returning, args + s->program->params, &work, e, &m.returning);
    if (!rc && m.returning) rc = dc_return_start(out, s);
    if (!rc) rc = dc_scan(target->store, mutate, &m, NULL);
    if (!rc && !m.returning) rc = dc_result(out, s, NULL, m.count);
    r_projection_close(m.match);
    r_projection_close(m.returning);
    if (rc && out) duckdb_destroy_result(out);
    if (!rc && m.count) {
        if (target->store->indexed) dc_index_columns(m.next);
        dc_free_columns(target->store);
        target->store = m.next;
        target->rows = m.next->n;
        m.next->revision = ++s->db->revision;
    } else dc_free_columns(m.next);
    return rc;
}
