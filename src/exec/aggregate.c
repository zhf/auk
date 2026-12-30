#include "catalog.h"

/* Trace a chain of inner equijoins through projections. A
 * consumer can drop or reorder columns, so comparing slot numbers from
 * two independently bound SELECTs would not establish equivalence. */
static bool add_input(const teal_catalog *cat, const teal_program *p, unsigned ref, unsigned start,
                      input_path *path) {
    if (!ref || ref >= R_SOURCE || path->count == R_TABLES) return false;
    const source *src = r_find(cat, p->refs[ref - 1].name);
    if (!src || src->kind != R_STORED) return false;
    for (unsigned j = 0; j < src->spec.schema.count; j++)
        path->slots[start + j] = (uint16_t)(path->count * TEAL_FIELDS + j);
    path->tables[path->count++] = src;
    return true;
}

bool r_input_path(const teal_catalog *cat, const teal_program *p, const stage *s, input_path *path) {
    const stage *chain[R_STAGES];
    unsigned depth = 0;
    for (;;) {
        unsigned id = (unsigned)(s - p->steps);
        /* The array starts on an eight-byte boundary in a saved plan.
         * Individual join clauses have a smaller alignment and stride. */
        const join_clause *join = p->joins + id;
        if (s->outer || s->concat || !s->left || p->options[id].parent || p->options[id].value_rows ||
            join->nested || join->predicate)
            return false;
        if (depth && (s->limit || s->norder || s->hidden || s->distinct || s->having || p->options[id].offset ||
                      r_aggregate(p, s)))
            return false;
        chain[depth++] = s;
        if (s->left < R_SOURCE) break;
        s = p->steps + (s->left - R_SOURCE);
    }
    path->count = path->steps = 0;
    path->projection = NULL;
    if (!add_input(cat, p, s->left, 0, path)) return false;
    while (depth) {
        s = chain[--depth];
        path->filters[path->steps++] = s->filter;
        unsigned width = r_fields(p, s->left)->count;
        if (s->right) {
            unsigned k = path->count;
            if (!add_input(cat, p, s->right, width, path)) return false;
            path->parent_key[k] = path->slots[s->lkey];
            path->key[k] = s->rkey;
            width += r_fields(p, s->right)->count;
        }
        for (unsigned i = s->lo; i < s->hi; i++) {
            if (p->code[i].op != OP_FIELD) continue;
            if ((uint64_t)p->code[i].val >= width) return false;
            path->field[i] = path->slots[p->code[i].val];
        }
        if (depth) {
            for (unsigned j = 0; j < s->schema.count; j++) {
                unsigned id = s->values[j];
                if (p->code[id].op == OP_FIELD) {
                    path->slots[j] = path->field[id];
                    continue;
                }
                /* Only the last projection may compute a measure or
                 * group key. Never move evaluation across a filter. */
                if (depth != 1 || chain[0]->right || chain[0]->filter) return false;
                path->projection = s;
                path->slots[j] = (uint16_t)(R_DERIVED + id);
            }
        }
    }
    return true;
}

static bool equivalent(const teal_program *p, const input_path *a, unsigned i, const input_path *b, unsigned j) {
    if (!i || !j) return i == j;
    const ins *x = p->code + i, *y = p->code + j;
    if (x->op != y->op || !r_same(x->type, y->type)) return false;
    if (x->op == OP_FIELD) return a->field[i] == b->field[j];
    if (x->op == OP_LIT) return r_same_expr(p, i, j);
    if ((x->op >= OP_OUTER && x->op <= OP_WINDOW) || x->op == OP_SERIES || x->val != y->val ||
        x->length != y->length || x->missing != y->missing)
        return false;
    return equivalent(p, a, x->a, b, y->a) && equivalent(p, a, x->b, b, y->b) && equivalent(p, a, x->c, b, y->c);
}

/* Called lazily when a scalar subquery is first evaluated. The view covers
 * every group before HAVING and LIMIT. Merge wide states, never finalized
 * SQL values: cancellation, all-NULL groups and AVG weights must survive. */
bool r_share_totals(const teal_catalog *cat, const teal_program *p, const stage *outer, const group_view *view,
                    const stage *scalar, total *dst) {
    if (scalar->ngroup || scalar->having || scalar->limit || scalar->norder || scalar->hidden ||
        scalar->distinct || scalar->schema.count != 1 || p->options[scalar - p->steps].offset)
        return false;
    unsigned id = 0;
    for (unsigned i = scalar->lo; i < scalar->hi; i++) {
        const ins *n = p->code + i;
        if (n->op >= OP_OUTER && n->op <= OP_WINDOW) return false;
        if (r_agg_op(n->op)) {
            if (id || !r_mergeable(n, p->code)) return false;
            id = i;
        }
    }
    if (!id) return false;
    input_path a, b;
    if (!r_input_path(cat, p, outer, &a) || !r_input_path(cat, p, scalar, &b) || a.projection || b.projection ||
        a.count != b.count || a.steps != b.steps)
        return false;
    for (unsigned i = 0; i < a.count; i++)
        if (a.tables[i] != b.tables[i] || (i && (a.key[i] != b.key[i] || a.parent_key[i] != b.parent_key[i])))
            return false;
    for (unsigned i = 0; i < a.steps; i++)
        if (!equivalent(p, &a, a.filters[i], &b, b.filters[i])) return false;
    for (unsigned j = 0; j < view->stride; j++) {
        if (!equivalent(p, &a, view->ids[j], &b, id)) continue;
        total result = {0};
        for (size_t i = 0; i < view->groups; i++)
            if (r_merge_total(&result, view->states + i * view->stride + j, p->code + id)) return false;
        dst[id] = result;
        return true;
    }
    return false;
}
