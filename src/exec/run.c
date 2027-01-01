#define _POSIX_C_SOURCE 200809L
#include "exec/execution.h"
#include "storage.h"
#include <unistd.h>
#include "integer.h"

static void init_stage(context *c, execution *x, unsigned i) {
    c->x = x;
    c->s = x->p->steps + i;
    c->opt = x->p->options + i;
    c->on = x->p->joins + i;
    /* A scalar aggregate can be visited once per correlated probe. Keep
     * its update and reset loops independent of the filter's node count. */
    for (unsigned j = c->s->lo; j < c->s->hi; ++j)
        if (r_agg_op(x->p->code[j].op)) c->aggregates[c->nagg++] = (uint16_t)j;
}

static auk_status run_forward(execution *, unsigned, context *, row_store *, visitor, void *, const scan_filter *,
                               const context *);
auk_status r_run_once(execution *x, unsigned i, context *parent, row_store *out) {
    return run_forward(x, i, parent, out, NULL, NULL, NULL, NULL);
}

/* Resolve fields before entering the recursive evaluator. Correlated
 * comparisons often read only a local field and a field in the outer row. */
static auk_status eval_expr(context *, int, cell *);
static auk_status eval(context *c, int id, cell *out) {
    const auk_program *p = c->x->p;
    const ins *n = p->code + id;
    switch (n->op) {
    case OP_FIELD: *out = c->fields[n->val]; return AUK_OK;
    case OP_OUTER:
        if (!c->outer) return AUK_INCOMPATIBLE;
        *out = c->outer[n->val];
        return AUK_OK;
    default: return eval_expr(c, id, out);
    }
}

/* All stage dependencies point backwards. Delay execution for subqueries
 * in conditional arms, then share the materialized rows within this call. */
auk_status r_materialize(execution *x, unsigned i, const context *groups) {
    if (!x->ready[i]) {
        TRY(run_forward(x, i, NULL, x->results + i, NULL, NULL, NULL, groups));
        x->ready[i] = true;
    }
    return AUK_OK;
}
static auk_status flush_inputs(context *c) {
    TRY(r_flush(c->out));
    TRY(r_flush(&c->pending));
    TRY(r_flush(&c->groups));
    for (int i = c->s->lo; i < c->s->hi; i++)
        if (c->totals[i].unique) TRY(r_flush(c->totals[i].unique));
    return AUK_OK;
}

/* A scalar result can outlive a spilled read window or a correlated
 * execution. Copy only variable-width values and charge their owner. */
void r_release_held(context *c) {
    while (c->nlive) {
        cell *v = c->held + c->live[--c->nlive];
        c->x->work->used -= v->length + 1;
        free((void *)v->as.text);
        *v = (cell){0};
    }
}
static auk_status hold(context *c, int id, cell *v) {
    workspace *w = c->x->work;
    if (v->length + 1 > r_available(w) && w->spill) TRY(flush_inputs(c));
    if (v->length + 1 > r_available(w)) return AUK_RESOURCE_LIMIT;
    char *copy = malloc(v->length + 1);
    if (!copy) return AUK_NO_MEMORY;
    memcpy(copy, v->as.text, v->length);
    copy[v->length] = 0;
    v->as.text = copy;
    c->held[id] = *v;
    c->live[c->nlive++] = (uint16_t)id;
    r_charge(w, v->length + 1);
    return AUK_OK;
}
/* Reuse an immutable intermediate for equality probes. Index physical
 * positions only when they are exactly the rows a cursor would return.
 * Reverse insertion keeps duplicate matches in their original order. */
void r_index_rows(correlation *idx, const row_store *s, int col, bool membership, size_t probes) {
    if (idx->attempted) return;
    idx->attempted = true;
    if (!s->n || s->file || s->distinct || s->skip || s->limit < s->n || s->n >= UINT32_MAX || s->n != s->count)
        return;
    /* A compact range can use one bit per key. This set is local to
     * the execution, even when the consuming scan runs on workers. */
    if (membership) {
        auk_block range = {0};
        for (size_t i = 0; i < s->n; i++) {
            cell v = s->list[i]->v[col];
            if (v.is_null) idx->has_null = true;
            else index_key(&range, v.as.i);
        }
        uint64_t span = (uint64_t)range.max - (uint64_t)range.min;
        workspace *w = s->work;
        size_t bytes = (span / 64 + 1) * sizeof(uint64_t);
        /* A large probe can amortize a wider membership bitmap. Keep the
         * small-input threshold and charge at most one eighth of spare space. */
        bool fits = bytes <= 1048576 || (bytes <= 8388608 && bytes <= probes / 4);
        if (range.has_key && fits && bytes <= r_available(w) / 8) {
            uint64_t *bits = calloc(1, bytes);
            if (bits) {
                idx->base = (uint64_t)range.min;
                idx->mask = span;
                idx->data = bits;
                idx->dense = true;
                idx->bytes = bytes;
                r_charge(w, bytes);
                for (size_t i = 0; i < s->n; i++) {
                    cell v = s->list[i]->v[col];
                    if (!v.is_null) {
                        uint64_t pos = (uint64_t)v.as.i - idx->base;
                        bits[pos >> 6] |= UINT64_C(1) << (pos & 63);
                    }
                }
                w->stats.scanned += s->n;
                return;
            }
        }
    }
    size_t slots = 1;
    while (slots < s->n) slots *= 2;
    size_t bytes = (slots + s->n) * sizeof(uint32_t);
    workspace *w = s->work;
    if (bytes > r_available(w) / 2) return;
    uint32_t *heads = calloc(1, bytes);
    if (!heads) return;
    for (size_t i = s->n; i; i--) {
        cell v = s->list[i - 1]->v[col];
        if (v.is_null) {
            /* For a correlated AND, NULL can still require evaluation
             * of the remaining conjuncts, including their errors. */
            if (!membership) {
                free(heads);
                return;
            }
            idx->has_null = true;
            continue;
        }
        size_t h = auk_bucket(v.as.i, slots - 1);
        heads[slots + i - 1] = heads[h];
        heads[h] = (uint32_t)i;
    }
    idx->mask = slots - 1;
    idx->bytes = bytes;
    idx->data = heads;
    r_charge(w, bytes);
    w->stats.scanned += s->n;
}

static bool contains(const correlation *idx, const row_store *s, int64_t key) {
    if (idx->dense) return r_in_bitmap(idx, key);
    const uint32_t *heads = idx->data;
    for (uint32_t i = heads[auk_bucket(key, idx->mask)]; i; i = heads[idx->mask + i])
        if (s->list[i - 1]->v[0].as.i == key) return true;
    return false;
}

static auk_status indexed_match(context *, unsigned, bool, cell *, bool *);
static auk_status read_subquery(context *c, int id, cell lhs, const row_store *store, cell *out) {
    const auk_program *p = c->x->p;
    const ins *n = p->code + id;
    auk_status rc = AUK_OK;
    row_iter it = {.store = store};
    bool saw_null = false;
    while (!rc) {
        const cell *row = NULL;
        rc = r_next(&it, &row);
        if (rc) break;
        if (!row) {
            out->is_null = n->op == OP_SCALAR || saw_null;
            break;
        }
        if (n->op == OP_EXISTS) {
            out->as.i = 1;
            break;
        }
        if (n->op == OP_SCALAR) {
            *out = row[0];
            if (!out->is_null && r_span(n->type)) rc = hold(c, id, out);
            if (!rc) rc = r_next(&it, &row);
            if (!rc && row && !(p->features & R_SCALAR_FIRST)) {
                if (c->x->error)
                    c->x->error->message = "More than one row returned by a subquery used as an expression";
                rc = AUK_SQL_ARGUMENT;
            }
            break;
        }
        if (lhs.is_null || row[0].is_null) {
            saw_null = true;
            continue;
        }
        dtype type = p->code[n->a].type;
        bool match =
            r_integer(type) ? r_wide(lhs, type) == r_wide(row[0], store->types[0]) : !r_compare(lhs, row[0], type);
        if (match) {
            out->as.i = 1;
            break;
        }
    }
    r_end_iter(&it);
    return rc;
}

/* Only a correlated fallback owns a temporary row store. The common
 * indexed and materialized cases need neither a new cursor nor a copy. */
static auk_status correlated_rows(context *c, int id, cell lhs, cell *out) {
    row_store temp = {0};
    unsigned index = (unsigned)c->x->p->code[id].val;
    auk_status rc = r_run_once(c->x, index, c, &temp);
    if (!rc) rc = read_subquery(c, id, lhs, &temp, out);
    r_clean(&temp);
    return rc;
}

static auk_status subquery(context *c, int id, cell *out) {
    execution *x = c->x;
    const auk_program *p = x->p;
    const ins *n = p->code + id;
    if (c->held[id].as.text) {
        *out = c->held[id];
        return AUK_OK;
    }
    unsigned index = (unsigned)n->val;
    cell lhs = {0};
    if (n->op == OP_IN) TRY(eval(c, n->a, &lhs));

    bool correlated = p->options[index].parent != 0;
    if (correlated && n->op != OP_IN && x->allow_indexes) {
        bool handled = false;
        TRY(indexed_match(c, index, n->op == OP_SCALAR, out, &handled));
        if (handled) return !out->is_null && r_span(n->type) ? hold(c, id, out) : AUK_OK;
    }

    const row_store *store = x->shared[index];
    if (!store || correlated) {
        if ((correlated || !x->ready[index]) && x->work->spill && x->work->used > x->work->max / 2)
            TRY(flush_inputs(c));
        if (correlated) return correlated_rows(c, id, lhs, out);
        if (!x->ready[index]) TRY(r_materialize(x, index, n->op == OP_SCALAR && c->completed.states ? c : NULL));
        store = x->results + index;
    }
    if (n->op == OP_SCALAR && !store->file && !store->skip && store->limit && store->n == 1) {
        *out = r_cell_at(store->list[0], 0, store->types[0]);
        return AUK_OK;
    }
    if (n->op == OP_IN && x->allow_indexes && range_integer(p->code[n->a].type) &&
        range_integer(store->types[0])) {
        const correlation *idx = x->sets[index];
        if (!idx) {
            idx = x->seeks + index;
            if (!idx->attempted) r_index_rows(x->seeks + index, store, 0, true, 0);
        }
        if (idx->data) {
            out->as.i = !lhs.is_null && contains(idx, store, lhs.as.i);
            out->is_null = lhs.is_null || (!out->as.i && idx->has_null);
            return AUK_OK;
        }
    }
    return read_subquery(c, id, lhs, store, out);
}

/* Equal-length text literals can often be rejected by the final byte.
 * Always compare the remaining bytes before accepting a match. */
static bool matches_text(cell v, const char *text, uint32_t length) {
    if (v.length != length) return false;
    return !length || (v.as.text[length - 1] == text[length - 1] && !memcmp(v.as.text, text, length - 1));
}

/* The compiler expands IN lists into a balanced OR. For equality
 * tests of the same simple value against literals, evaluate it once.
 * Preserve three-valued logic and never advance past a fallible arm. */
static bool list_terms(context *c, unsigned id, uint16_t *head) {
    const auk_program *p = c->x->p;
    const ins *n = p->code + id;
    if (n->op == OP_OR) return list_terms(c, n->b, head) && list_terms(c, n->a, head);
    if (n->op != OP_EQ || p->code[n->b].op != OP_LIT || p->code[n->b].missing) return false;
    const ins *a = p->code + n->a;
    if (a->op != OP_FIELD && !(a->op == OP_SUBSTRING && p->code[a->a].op == OP_FIELD)) return false;
    if (a->type.id != AUK_TEXT && !range_integer(a->type)) return false;
    if (!(range_integer(a->type) && range_integer(p->code[n->b].type)) && !r_same(a->type, p->code[n->b].type))
        return false;
    if (*head && !r_same_expr(p, p->code[*head].a, n->a)) return false;
    c->next_test[id] = *head;
    *head = (uint16_t)id;
    return true;
}

/* A Boolean OR has no string result. Its per-expression scratch can hold
 * short, equal-width ASCII literals for SUBSTRING(field, 1, width) IN (...).
 * Comparing the first bytes is exact: a multibyte character cannot match
 * an ASCII literal, and every successful match ends on a UTF-8 boundary. */
static void prefix_list(context *c, unsigned id, unsigned head) {
    const auk_program *p = c->x->p;
    const ins *value = p->code + p->code[head].a;
    if (value->op != OP_SUBSTRING || value->val != 1 || !value->length || value->length > 8) return;
    char *buf = c->scratch[id];
    unsigned n = 0;
    for (unsigned i = head; i; i = c->next_test[i]) {
        const ins *literal = p->code + p->code[i].b;
        if (n >= R_SCRATCH / 8 - 1 || literal->length != value->length) return;
        const char *s = p->literals + literal->val;
        for (unsigned j = 0; j < value->length; ++j)
            if ((unsigned char)s[j] >= 128) return;
        memcpy(buf + 8 * ++n, s, value->length);
    }
    buf[0] = (char)n;
}

static auk_status eval_expr(context *c, int id, cell *out) {
    const auk_program *p = c->x->p;
    const ins *n = p->code + id;
    cell a = {0}, b = {0};
    *out = (cell){0};
    switch (n->op) {
    case OP_OR: {
        uint16_t head = c->list_head[id];
        if (!head) {
            if (!list_terms(c, id, &head)) head = UINT16_MAX;
            else prefix_list(c, id, head);
            c->list_head[id] = head;
        }
        if (head == UINT16_MAX) break;
        const ins *value = p->code + p->code[head].a;
        const char *buf = c->scratch[id];
        if (*buf) {
            a = c->fields[p->code[value->a].val];
            out->is_null = a.is_null;
            if (a.is_null || a.length < value->length) return AUK_OK;
            uint64_t word = 0;
            memcpy(&word, a.as.text, value->length);
            for (int i = 1; i <= *buf; ++i) {
                uint64_t key;
                memcpy(&key, buf + 8 * i, 8);
                out->as.i |= word == key;
            }
            return AUK_OK;
        }
        TRY(eval(c, p->code[head].a, &a));
        if (a.is_null) {
            out->is_null = 1;
            return AUK_OK;
        }
        for (unsigned i = head; i; i = c->next_test[i]) {
            const ins *literal = p->code + p->code[i].b;
            if (value->type.id == AUK_TEXT ? matches_text(a, p->literals + literal->val, literal->length)
                                            : a.as.i == literal->val) {
                out->as.i = 1;
                break;
            }
        }
        return AUK_OK;
    }
    case OP_CAST:
        if (!r_span(n->type) && p->code[n->a].op == OP_LIT) {
            if (!c->folded[id]) {
                TRY(eval(c, n->a, &a));
                if (r_eval_op(p, n, a, b, &c->held[id], c->scratch[id]))
                    break; /* normal path supplies conversion diagnostics */
                c->folded[id] = true;
            }
            *out = c->held[id];
            return AUK_OK;
        }
        break;
    case OP_SERIES: return AUK_INCOMPATIBLE; /* valid only as a scan input */
    case OP_PARAM:
    case OP_LIT: *out = r_value(p, c->x->args, n); return AUK_OK;
    case OP_PARENT_AGG:
        if (!c->parent) return AUK_INCOMPATIBLE;
        return eval(c->parent, (int)n->val, out);
    case OP_SCALAR:
    case OP_EXISTS:
    case OP_IN: return subquery(c, id, out);
    case OP_FIRST:
    case OP_LAST:
    case OP_STDDEV_SAMP:
    case OP_STDDEV_POP:
    case OP_COUNT:
    case OP_SUM:
    case OP_MIN:
    case OP_MAX:
    case OP_AVG: {
        unsigned slot = c->hashed && c->alias_id[id] ? c->alias_id[id] : (unsigned)id;
        return r_answer(c->totals + slot, n, p->code[n->a].type, out, c->scratch[id]);
    }
    default: break;
    }
    TRY(eval(c, n->a, &a));
    if (n->op == OP_CASE || n->op == OP_COALESCE) {
        int selected = n->op == OP_CASE ? (!a.is_null && a.as.i ? n->b : n->c) : (a.is_null ? n->b : n->a);
        if (selected != n->a) TRY(eval(c, selected, &a));
        return r_convert(a, p->code[selected].type, n->type, out, c->scratch[id]);
    }
    if ((n->op == OP_AND || n->op == OP_OR) && !a.is_null &&
        (r_wide(a, p->code[n->a].type) != 0) == (n->op == OP_OR)) {
        out->as.i = n->op == OP_OR;
        return AUK_OK;
    }
    if (n->b) TRY(eval(c, n->b, &b));
    /* Same-scale integers, compact decimals and temporal values already
     * have comparable signed slots. Preserve SQL UNKNOWN for either NULL. */
    if (n->op >= OP_EQ && n->op <= OP_GE) {
        dtype left = p->code[n->a].type, right = p->code[n->b].type;
        if (!r_span(left) && !r_real(left) && !r_span(right) && !r_real(right) && left.scale == right.scale) {
            out->is_null = a.is_null || b.is_null;
            if (!out->is_null) out->as.i = r_compare_int(n->op, a.as.i, b.as.i);
            return AUK_OK;
        }
    }
    auk_status rc = r_eval_op(p, n, a, b, out, c->scratch[id]);
    if (rc && c->x->error) {
        auk_error *e = c->x->error;
        if (rc == AUK_CONVERSION) {
            if (r_timestamp(n->type)) e->message = "invalid timestamp field format";
            else if (n->type.id == AUK_DATE) e->message = "invalid date field format";
            else if (p->code[n->a].type.id == AUK_TEXT) e->message = "Could not convert string to target type";
            else if (p->code[n->a].type.id == AUK_HUGEINT)
                e->message =
                    r_detail("Type INT128 with value %.*s outside target range", (int)a.length, a.as.text);
            else e->message = "value outside target range";
        } else if (rc == AUK_OVERFLOW) {
            e->message = n->op == OP_MUL && n->type.id == AUK_DECIMAL
                             ? "Overflow in multiplication of DECIMAL values"
                             : "numeric expression overflow";
        } else if (rc == AUK_DIVIDE_BY_ZERO) e->message = "Division by zero";
    }
    return rc;
}
void r_reset_totals(context *c) {
    c->has_sets = false;
    for (unsigned j = 0; j < c->nagg; j++) {
        total *t = c->totals + c->aggregates[j];
        if (t->unique) {
            r_clean(t->unique);
            free(t->unique);
        }
        if (t->text) {
            c->x->work->used -= t->best.length + 1;
            free(t->text);
        }
        *t = (total){0};
    }
}
static auk_status collect(context *c, total *partial) {
    r_release_held(c);
    const auk_program *p = c->x->p;
    unsigned end = partial ? c->map.count : c->nagg;
    for (unsigned j = 0; j < end; j++) {
        unsigned i = partial ? c->map.ids[j] : c->aggregates[j];
        const ins *n = p->code + i;
        total *t = partial ? partial + j : c->totals + i;
        if (n->b) {
            cell filter;
            TRY(eval(c, n->b, &filter));
            if (filter.is_null || !filter.as.i) continue;
        }
        cell x = {0};
        if (n->a) TRY(eval(c, n->a, &x));
        if (x.is_null && n->op != OP_FIRST && n->op != OP_LAST) continue;
        dtype type = p->code[n->a].type;
        /* MIN and MAX are invariant under duplicate removal. */
        if (!n->val || n->op == OP_MIN || n->op == OP_MAX) {
            TRY(r_accumulate(c->x->work, t, n, type, x));
            continue;
        }
        if (partial) {
            TRY(r_count_distinct(&c->map, c->x->work, t, x.as.i));
            continue;
        }
        if (!t->unique) {
            row_store *set = calloc(1, sizeof(*set));
            if (!set) return AUK_NO_MEMORY;
            *set = (row_store){.work = c->x->work, .width = 1, .keys = 1, .distinct = true, .limit = UINT64_MAX};
            set->types[0] = type;
            t->unique = set;
            c->has_sets = true;
        }
        auk_status rc = r_store_add(t->unique, &x);
        if (rc == AUK_RESOURCE_LIMIT && c->x->work->spill) {
            TRY(flush_inputs(c));
            rc = r_store_add(t->unique, &x);
        }
        TRY(rc);
    }
    return AUK_OK;
}
static auk_status distinct_totals(context *c) {
    c->has_sets = false;
    const auk_program *p = c->x->p;
    for (int i = c->s->lo; i < c->s->hi; i++) {
        total *t = c->totals + i;
        if (!t->unique) continue;
        TRY(r_finish(t->unique));
        row_iter it = {.store = t->unique};
        auk_status rc = AUK_OK;
        while (!rc) {
            const cell *row = NULL;
            rc = r_next(&it, &row);
            if (rc || !row) break;
            rc = r_accumulate(c->x->work, t, p->code + i, t->unique->types[0], row[0]);
        }
        r_end_iter(&it);
        r_clean(t->unique);
        free(t->unique);
        t->unique = NULL;
        TRY(rc);
    }
    return AUK_OK;
}
/* Once the first group has evaluated HAVING in normal expression
 * order, an independent scalar has a stable value for this execution.
 * Align the decimal scales once. Both sides fit the signed 128-bit
 * comparison domain after the normal final SUM range check. */
static void bind_having(context *c) {
    c->having.tried = true;
    const auk_program *p = c->x->p;
    const ins *test = p->code + c->s->having;
    if (test->op < OP_EQ || test->op > OP_GE) return;
    const ins *a = p->code + test->a, *b = p->code + test->b;
    if (a->op != OP_SUM || a->type.id != AUK_DECIMAL || r_wide_decimal(a->type) || r_wide_decimal(b->type) ||
        (b->type.id != AUK_DECIMAL && !range_integer(b->type)))
        return;
    cell bound;
    if (b->op == OP_SCALAR && !p->options[b->val].parent && c->x->ready[b->val]) {
        const row_store *store = c->x->results + b->val;
        if (store->file || store->skip || !store->limit || store->n != 1) return;
        bound = store->list[0]->v[0];
    } else if (b->op == OP_PARAM || b->op == OP_LIT) bound = r_value(c->x->p, c->x->args, b);
    else return;
    int scale = a->type.scale > b->type.scale ? a->type.scale : b->type.scale;
    c->having.factor = r_power(scale - a->type.scale);
    c->having.limit = r_power(a->type.precision);
    c->having.missing = bound.is_null;
    c->having.bound = bound.is_null ? 0 : (__int128)bound.as.i * r_power(scale - b->type.scale);
    c->having.slot = c->hashed && c->alias_id[test->a] ? c->alias_id[test->a] : test->a;
    c->having.op = test->op;
}
static bool passes_having(const context *c) {
    const total *v = c->totals + c->having.slot;
    if (!v->count || c->having.missing) return false;
    return r_compare_int(c->having.op, v->sum * c->having.factor, c->having.bound);
}

static auk_status project(context *c) {
    r_release_held(c);
    const stage *s = c->s;
    cell result[R_WIDTH];
    if (c->forward) {
        context *next = c->forward == r_probe ? c->consumer : NULL;
        cell *dest = next && !next->s->concat ? next->fields : result;
        if (c->computed) {
            for (unsigned i = 0; i < s->schema.count; i++) TRY(eval(c, s->values[i], dest + i));
        } else {
            for (unsigned i = 0; i < c->copies; i++) dest[c->to[i]] = c->fields[c->from[i]];
        }
        return c->forward(c->consumer, dest);
    }
    if (c->has_sets) TRY(distinct_totals(c));
    if (c->having.op) {
        const total *v = c->totals + c->having.slot;
        if (v->count && (v->sum <= -c->having.limit || v->sum >= c->having.limit)) {
            /* The ordinary final conversion reports the overflow,
             * even when a NULL threshold would reject this group. */
            cell result_value;
            TRY(eval(c, s->having, &result_value));
            if (result_value.is_null || !result_value.as.i) return AUK_OK;
        } else if (!passes_having(c)) return AUK_OK;
    } else if (s->having) {
        cell v;
        TRY(eval(c, s->having, &v));
        if (!c->having.tried && c->x->allow_indexes) bind_having(c);
        if (v.is_null || !v.as.i) return AUK_OK;
    }
    if (!c->pending.width && !s->norder && !s->distinct && c->out->count >= c->out->skip &&
        c->out->count - c->out->skip >= c->out->limit)
        return AUK_OK;
    unsigned key = c->out->width;
    for (unsigned i = 0; i < s->schema.count; i++) {
        const ins *n = c->x->p->code + s->values[i];
        if (n->op != OP_WINDOW) {
            TRY(eval(c, s->values[i], result + i));
            continue;
        }
        result[i] = (cell){0};
        if (n->a) TRY(eval(c, n->a, result + i));
        const window_spec *w = c->x->p->windows + n->length;
        for (unsigned j = 0; j < w->keys; j++) TRY(eval(c, w->roots[j], result + key++));
    }
    for (int i = 0; i < s->hidden; i++) TRY(eval(c, s->extra[i], result + s->schema.count + i));
    if (c->pending.width) {
        if (c->pending.count >= INT64_MAX) return AUK_OVERFLOW;
        result[key] = (cell){.as.i = (int64_t)c->pending.count};
        return r_store_add(&c->pending, result);
    }
    return r_store_add(c->out, result);
}
/* Accumulate fixed-size states in input order. Variable-width extrema,
 * DISTINCT sets and spill use the existing sorted reduction. */
static bool hash_groups(context *c) {
    const stage *s = c->s;
    if (!s->ngroup || !c->x->allow_indexes || c->outer) return false;
    for (int i = s->lo; i < s->hi; i++) {
        const ins *n = c->x->p->code + i;
        if (!r_agg_op(n->op)) continue;
        bool count_set = n->op == OP_COUNT && n->val && range_integer(c->x->p->code[n->a].type);
        if ((n->val && !count_set) || n->op >= OP_FIRST ||
            ((n->op == OP_MIN || n->op == OP_MAX) && r_span(n->type)))
            return false;
        /* Repeated expressions in SELECT, HAVING and ORDER BY can use
         * one accumulator. Only hash reduction uses this slot mapping. */
        for (unsigned j = 0; j < c->map.count; j++) {
            unsigned slot = c->map.ids[j];
            if (r_same_expr(c->x->p, slot, (unsigned)i)) {
                c->alias_id[i] = (uint16_t)slot;
                break;
            }
        }
        if (!c->alias_id[i]) c->map.ids[c->map.count++] = (uint16_t)i;
    }
    c->x->streamed = true;
    return true;
}

static auk_status update_group(context *c) {
    if (c->last_group) return collect(c, c->last_group);
    total *state;
    cell keys[R_KEYS];
    if (c->compact)
        for (int k = 0; k < c->s->ngroup; k++) keys[k] = c->fields[c->s->groups[k]];
    TRY(r_group_find(&c->map, &c->groups, c->compact ? keys : c->fields, &state));
    if (c->group_by_build) c->last_group = state;
    return collect(c, state);
}

/* An inner equijoin guarantees its key equality. Trace direct field
 * projections to find the same equality or literal test already applied
 * by a preceding stage. Never infer a predicate from one arm of an OR. */
static bool prior_test(const auk_program *p, unsigned root, const ins *test, int a, int b) {
    if (!root) return false;
    const ins *n = p->code + root;
    if (n->op == OP_AND) return prior_test(p, n->a, test, a, b) || prior_test(p, n->b, test, a, b);
    if (n->op != test->op || p->code[n->a].op != OP_FIELD || p->code[n->a].val != a) return false;
    return b >= 0 ? (p->code[n->b].op == OP_FIELD && p->code[n->b].val == b) : r_same_expr(p, test->b, n->b);
}
static bool guaranteed(const auk_program *p, const stage *s, const ins *n) {
    if ((n->op != OP_LIKE && (n->op < OP_EQ || n->op > OP_GE)) || p->code[n->a].op != OP_FIELD) return false;
    const ins *rhs = p->code + n->b;
    if (rhs->op != OP_FIELD && rhs->op != OP_LIT && rhs->op != OP_PARAM &&
        !(rhs->op == OP_CAST && p->code[rhs->a].op == OP_LIT))
        return false;
    int a = (int)p->code[n->a].val, b = rhs->op == OP_FIELD ? (int)rhs->val : -1;
    while (s->left) {
        int width = (int)r_fields(p, s->left)->count;
        const join_clause *join = p->joins + (s - p->steps);
        if (n->op == OP_EQ && !s->outer && s->right && !join->nested &&
            ((a == s->lkey && b == width + s->rkey) || (b == s->lkey && a == width + s->rkey)))
            return true;
        if (s->left < R_SOURCE || a >= width || b >= width) break;
        unsigned id = s->left - R_SOURCE;
        s = p->steps + id;
        if (s->concat || p->options[id].value_rows || !s->left || p->code[s->values[a]].op != OP_FIELD ||
            (b >= 0 && p->code[s->values[b]].op != OP_FIELD))
            return false;
        a = (int)p->code[s->values[a]].val;
        if (b >= 0) b = (int)p->code[s->values[b]].val;
        if (prior_test(p, s->filter, n, a, b)) return true;
    }
    return false;
}
static void filter_terms(context *c, unsigned id) {
    if (!id) return;
    const ins *n = c->x->p->code + id;
    if (n->op == OP_AND) {
        filter_terms(c, n->a);
        filter_terms(c, n->b);
    } else if (!guaranteed(c->x->p, c->s, n)) c->terms[c->nterms++] = (uint16_t)id;
}

/* Keep evaluating after UNKNOWN: a later term can still fail. */
static auk_status passes_terms(context *c, unsigned first, bool *pass) {
    *pass = false;
    bool unknown = false;
    for (unsigned j = first; j < c->nterms; j++) {
        cell v;
        unsigned id = c->terms[j];
        const ins *code = c->x->p->code, *n = code + id;
        /* A field comparison against another field or an already folded
         * constant needs no recursive evaluator. The first evaluation of a
         * cast still occurs at its original position in the AND chain. */
        if (n->op >= OP_EQ && n->op <= OP_GE) {
            const ins *a = code + n->a, *b = code + n->b;
            if (a->op == OP_FIELD && (b->op == OP_FIELD || c->folded[n->b]) &&
                !r_span(a->type) && !r_real(a->type) && !r_span(b->type) && !r_real(b->type) &&
                a->type.scale == b->type.scale) {
                const cell *x = c->fields + a->val, *y = b->op == OP_FIELD ? c->fields + b->val : c->held + n->b;
                if (x->is_null || y->is_null) unknown = true;
                else if (!r_compare_int(n->op, x->as.i, y->as.i)) return AUK_OK;
                continue;
            }
        }
        TRY(eval(c, id, &v));
        if (v.is_null) unknown = true;
        else if (!(r_span(n->type) ? r_wide(v, n->type) != 0 : v.as.i != 0)) return AUK_OK;
    }
    *pass = !unknown;
    return AUK_OK;
}

static auk_status consume(context *c) {
    r_release_held(c);
    bool pass;
    TRY(passes_terms(c, 0, &pass));
    if (!pass) return AUK_OK;
    AG_CHECK(AG_MATCH, c->s);
    if (c->s->ngroup) {
        int col = c->width;
        for (int i = 0; i < c->s->ngroup; i++)
            if (c->opt->group[i]) TRY(eval(c, c->opt->group[i], c->fields + col++));
        return c->hashed ? update_group(c) : r_store_add(&c->groups, c->fields);
    }
    return c->grouped ? collect(c, NULL) : project(c);
}
static auk_status reduce_groups(context *c) {
    row_store *s = &c->groups;
    if (c->x->work->spill) TRY(r_flush(s));
    /* An explicit ordering that includes every key already determines
     * group order. Other projections retain the key sort as tie breaker. */
    bool covered = c->hashed && c->s->norder && !c->pending.width;
    for (int k = 0; covered && k < c->s->ngroup; k++) {
        covered = false;
        if (c->opt->group[k]) break;
        for (int j = 0; j < c->s->norder; j++) {
            unsigned col = c->s->order[j].index;
            const ins *value = c->x->p->code + (col < c->s->schema.count ? c->s->values[col]
                                                                         : c->s->extra[col - c->s->schema.count]);
            if (value->op == OP_FIELD && value->val == c->s->groups[k]) covered = true;
        }
    }
    if (c->hashed && c->out->top && !c->pending.width && !c->s->having) {
        /* Use the original group keys only to resolve equal ORDER BY
         * keys. With no HAVING there is exactly one candidate per group. */
        c->out->ties = s;
        covered = true;
    }
    if (!covered && !c->map.ordered) TRY(r_finish(s));
    if (c->hashed) {
        c->completed = (group_view){c->map.state, c->map.ids, s->n, c->map.count};
        for (size_t i = 0; i < s->n; i++) {
            const record_row *row = s->list[i];
            for (int j = 0; j < s->width; j++)
                c->fields[c->compact ? c->s->groups[j] : j] = r_cell_at(row, j, s->types[j]);
            const total *states = c->map.state + row->serial * c->map.count;
            for (unsigned j = 0; j < c->map.count; j++) c->totals[c->map.ids[j]] = states[j];
            TRY(project(c));
        }
        return AUK_OK;
    }
    row_iter it = {.store = s};
    record_row *key = NULL;
    auk_status rc = AUK_OK;
    for (;;) {
        const cell *row = NULL;
        rc = r_next(&it, &row);
        if (rc) break;
        record_row *next = row ? (s->file ? it.owned : s->list[it.position - 1]) : NULL;
        if (key && (!row || r_cmp_rows(s, key, next))) {
            rc = r_decode(key, s->types, s->width, c->fields);
            if (!rc) rc = project(c);
            r_reset_totals(c);
            free(key);
            key = NULL;
            if (rc) break;
        }
        if (!row) break;
        if (!key) {
            key = malloc(next->size);
            if (!key) {
                rc = AUK_NO_MEMORY;
                break;
            }
            memcpy(key, next, next->size);
        }
        memcpy(c->fields, row, s->width * sizeof(cell));
        rc = collect(c, NULL);
        if (rc) break;
    }
    free(key);
    r_end_iter(&it);
    return rc;
}
/* A grouped COUNT always returns a non-NULL BIGINT. A single consumer
 * computing COUNT(*) by this value needs only its frequency distribution.
 * Exclude filters, computed keys, distinct states and additional aggregates. */
static bool count_distribution(const context *c, const stage *input) {
    const auk_program *p = c->x->p;
    if (!input->ngroup || !c->compact || c->s->ngroup != 1 || c->s->right || c->s->filter ||
        p->options[input - p->steps].parent || c->map.count != 1 || c->pending.width)
        return false;
    const ins *agg = p->code + c->map.ids[0];
    if (agg->op != OP_COUNT || agg->a || agg->b || agg->val) return false;
    unsigned count = input->values[c->s->groups[0]];
    if (p->code[count].op != OP_COUNT || p->code[count].type.id != AUK_BIGINT) return false;
    for (int i = input->lo; i < input->hi; ++i) {
        const ins *n = p->code + i;
        if (n->op == OP_COUNT && !n->val && !n->b) continue;
        if (n->op != OP_FIELD) return false;
    }
    return true;
}

/* A single-use projection has no rows to revisit. Forward it while
 * borrowed text is live. Keep shared, ordered and correlated inputs
 * materialized, including the indexed input of a correlated scan. */
static bool can_forward(const context *c, int ref) {
    const execution *x = c->x;
    const auk_program *p = x->p;
    int id = ref - R_SOURCE;
    const stage *s = p->steps + id;
    if (!x->allow_indexes || c->outer || x->ready[id] || !s->left || s->concat || s->distinct || s->limit ||
        s->norder || s->having || s->hidden || p->options[id].offset || p->options[id].value_rows ||
        (r_aggregate(p, s) && !count_distribution(c, s)))
        return false;
    for (unsigned i = 0; i < s->schema.count; i++) {
        int op = p->code[s->values[i]].op;
        if (op == OP_WINDOW || (op != OP_FIELD && (!c->hashed || c->s->left != ref))) return false;
    }
    int uses = 0;
    for (unsigned i = id + 1; i < p->stages; i++) uses += (p->steps[i].left == ref) + (p->steps[i].right == ref);
    for (unsigned i = 1; i <= p->nodes; i++)
        if (p->code[i].op >= OP_SCALAR && p->code[i].op <= OP_IN && p->code[i].val == id) uses++;
    return uses == 1;
}

static auk_status series(context *c, const ins *n, visitor emit, bool left) {
    const auk_program *p = c->x->p;
    uint16_t args[] = {n->b ? n->a : 0, n->b ? n->b : n->a, n->c};
    int64_t bounds[] = {0, 0, 1};
    for (int i = 0; i < 3; i++) {
        if (!args[i]) continue;
        cell v;
        TRY(eval(c, args[i], &v));
        if (v.is_null) return AUK_OK;
        __int128 value = r_wide(v, p->code[args[i]].type);
        if (value < INT64_MIN || value > INT64_MAX) return AUK_CONVERSION;
        bounds[i] = (int64_t)value;
    }
    int64_t step = bounds[2];
    if (!step) {
        if (c->x->error) c->x->error->message = "interval cannot be 0!";
        return AUK_BINDING;
    }
    /* The half-open end and final increment can lie outside BIGINT. */
    __int128 end = (__int128)bounds[1] + (n->val ? (step > 0 ? 1 : -1) : 0);
    __int128 value = bounds[0];
    const stage *s = c->s;
    bool limited = left && !s->right && !s->filter && !c->grouped && !s->distinct && !s->norder &&
                   !c->pending.width && !c->forward;
    if (limited && s->schema.count == 1 && p->code[s->values[0]].op == OP_FIELD) {
        value += (__int128)c->out->skip * step;
        c->out->skip = 0;
    }
    for (; step > 0 ? value < end : value > end; value += step) {
        if (limited && c->out->count >= c->out->skip && c->out->count - c->out->skip >= c->out->limit) break;
        cell row = {.as.i = (int64_t)value};
        TRY(emit(c, &row));
    }
    return AUK_OK;
}

/* Push an outer equality back through field-only inner joins when
 * every lookup is indexed or small. Reject any expression, filter or
 * ordered input that would change which rows are examined. */
bool r_indexed_chain(const execution *x, int ref, int col) {
    const auk_program *p = x->p;
    while (ref >= R_SOURCE) {
        unsigned k = ref - R_SOURCE;
        const stage *s = p->steps + k;
        const join_clause *join = p->joins + k;
        if (!s->left || s->concat || s->filter || s->outer || s->limit || s->distinct || s->having || s->hidden ||
            s->norder || p->options[k].offset || join->nested || join->predicate || s->right >= R_SOURCE ||
            r_aggregate(p, s))
            return false;
        for (unsigned i = 0; i < s->schema.count; i++)
            if (p->code[s->values[i]].op != OP_FIELD) return false;
        col = (int)p->code[s->values[col]].val;
        if (col >= (int)r_fields(p, s->left)->count) return false;
        if (s->right) {
            const source *r = r_find(x->catalog, p->refs[s->right - 1].name);
            if (!r->indexed_keys || (r->rows > 128 && !r->indexed_keys(r->store, s->rkey))) return false;
        }
        ref = s->left;
    }
    const source *l = r_find(x->catalog, p->refs[ref - 1].name);
    return l->indexed_keys && l->indexed_keys(l->store, col);
}
/* Keep common counts in a small local histogram. Larger keys use the
 * ordinary group map, so the array size never limits query results. */
enum { COUNT_BINS = 256 };
typedef struct {
    context *out;
    int64_t counts[COUNT_BINS];
} frequencies;

static auk_status add_frequency(context *c, int64_t key, int64_t n) {
    total *state;
    cell value = {.as.i = key};
    TRY(r_group_find(&c->map, &c->groups, &value, &state));
    if (__builtin_add_overflow(state->count, n, &state->count)) return AUK_OVERFLOW;
    return AUK_OK;
}
static auk_status record_frequency(frequencies *f, int64_t key) {
    context *c = f->out;
    AG_CHECK(AG_SCAN, c->s);
    c->x->work->stats.scanned++;
    if ((uint64_t)key >= COUNT_BINS) return add_frequency(c, key, 1);
    if (f->counts[key] == INT64_MAX) return AUK_OVERFLOW;
    ++f->counts[key];
    return AUK_OK;
}
static auk_status frequency(void *ctx, const cell *row) {
    frequencies *f = ctx;
    return record_frequency(f, row[f->out->s->groups[0]].as.i);
}

static auk_status scan_counts(context *c, unsigned id) {
    frequencies f = {.out = c};
    row_store empty = {0};
    TRY(run_forward(c->x, id, NULL, &empty, frequency, &f, NULL, NULL));
    for (int i = 0; i < COUNT_BINS; i++)
        if (f.counts[i]) TRY(add_frequency(c, i, f.counts[i]));
    return AUK_OK;
}

static auk_status scan(context *c, int ref, visitor emit, const scan_filter *filter) {
    if (!ref) return consume(c);
    if (ref < R_SOURCE) {
        source *s = r_find(c->x->catalog, c->x->p->refs[ref - 1].name);
        return r_scan(s, emit, c, c->x->error, filter);
    }
    const stage *input = c->x->p->steps + (ref - R_SOURCE);
    const ins *last = c->x->p->code + (input->hi - 1);
    if (last->op == OP_SERIES && input->lo < input->hi) return series(c, last, emit, filter != NULL);
    bool push = filter && filter->seek && !filter->seek->data && r_indexed_chain(c->x, ref, filter->column);
    if (push || can_forward(c, ref)) {
        c->x->streamed = true;
        if (input->ngroup) return scan_counts(c, (unsigned)(ref - R_SOURCE));
        row_store empty = {0};
        return run_forward(c->x, (unsigned)(ref - R_SOURCE), NULL, &empty, emit, c, push ? filter : NULL, NULL);
    }
    if (c->x->partition && c->outer) return AUK_RESOURCE_LIMIT; /* no speculative full scan for a NULL key */
    TRY(r_materialize(c->x, (unsigned)(ref - R_SOURCE), NULL));
    row_iter it = {.store = c->x->results + (ref - R_SOURCE)};
    /* A scalar extremum over an existing in-memory result needs one
     * fixed-width slot per row. Avoid decoding the other columns. */
    const row_store *rows = it.store;
    const stage *s = c->s;
    if (c->x->allow_indexes && filter && filter->totals && !filter->seek && !s->filter && !s->having &&
        !s->hidden && s->schema.count == 1 && !rows->file && !rows->skip && rows->n == rows->count &&
        rows->n <= rows->limit) {
        unsigned id = s->values[0];
        const ins *agg = c->x->p->code + id, *arg = c->x->p->code + agg->a;
        if ((agg->op == OP_MIN || agg->op == OP_MAX) && !agg->b && arg->op == OP_FIELD && !r_span(arg->type)) {
            total *v = filter->totals + id;
            int sign = agg->op == OP_MIN ? -1 : 1;
            for (size_t j = 0; j < rows->n; j++) {
                cell x = rows->list[j]->v[arg->val];
                if (x.is_null) continue;
                if (!v->count || r_compare(x, v->best, arg->type) == sign) v->best = x;
                v->count++;
            }
            filter->stats->scanned += rows->n;
            return AUK_OK;
        }
    }
    if (filter && filter->seek) {
        correlation *idx = filter->seek;
        const row_store *s = it.store;
        int col = filter->column;
        r_index_rows(idx, s, col, false, 0);
        if (idx->data) {
            const uint32_t *heads = idx->data;
            size_t h = auk_bucket(filter->value, idx->mask);
            for (uint32_t i = heads[h]; i; i = heads[idx->mask + i]) {
                const record_row *row = s->list[i - 1];
                if (row->v[col].as.i != filter->value) continue;
                TRY(r_decode(row, s->types, s->width, it.row));
                TRY(emit(c, it.row));
            }
            return AUK_OK;
        }
    }
    auk_status rc;
    do {
        const cell *v = NULL;
        rc = r_next(&it, &v);
        if (rc || !v) break;
        rc = emit(c, v);
    } while (!rc);
    r_end_iter(&it);
    return rc;
}
static int64_t key_value(cell key, dtype t) {
    if (t.id == AUK_HUGEINT) return (int64_t)r_wide(key, t);
    if (t.id == AUK_TEXT) {
        uint64_t h = UINT64_C(14695981039346656037);
        for (size_t j = 0; j < key.length; j++) h = (h ^ (unsigned char)key.as.text[j]) * UINT64_C(1099511628211);
        return (int64_t)h;
    }
    if (r_real(t) && key.as.real == 0) return 0;
    return key.as.i;
}
static size_t bucket(context *c, cell v, dtype type) { return auk_bucket(key_value(v, type), c->mask); }
static auk_status flush_index(context *c) {
    if (!c->buffered) return AUK_OK;
    size_t n = c->buffered;
    c->buffered = 0;
    return auk_disk_add(c->disk, (auk_column){c->keys, NULL}, (auk_column){c->offsets, NULL}, n);
}
static auk_status build_one(void *state, const cell *v) {
    context *c = state;
    cell key = v[c->s->rkey];
    AG_CHECK(AG_SCAN, c->s);
    c->x->work->stats.scanned++;
    if (key.is_null && c->s->outer != R_FULL) return AUK_OK;
    if (!c->disk) return r_store_add(&c->right, v);
    uint64_t pos = c->payload->length;
    record_row *row = NULL;
    TRY(r_encode(v, c->right.types, c->right.width, c->right.count++, &row));
    auk_status rc = r_spool_record(c->payload, row);
    free(row);
    if (rc) return rc;
    if (key.is_null) return AUK_OK; /* retained for FULL, never a hash candidate */
    c->keys[c->buffered] = key_value(key, c->right.types[c->s->rkey]);
    c->offsets[c->buffered++] = pos;
    return c->buffered == 128 ? flush_index(c) : AUK_OK;
}
/* The final stage can reference a column solely through a child
 * subquery's outer expression, or through an implicit join/group key. */
static void project_inputs(context *c, scan_filter *left, scan_filter *right) {
    const auk_program *p = c->x->p;
    const stage *s = c->s;
    bool *used = c->needed;
    bool roots[R_NODES + 1] = {0};
    memset(used, 0, sizeof(c->needed));
    left->count = right->count = c->copies = 0;
    if (s->right) used[s->lkey] = used[c->left + s->rkey] = true;
    for (int i = 0; i < s->ngroup; i++) {
        if (!c->opt->group[i]) used[s->groups[i]] = true;
        else roots[c->opt->group[i]] = true;
    }
    for (unsigned i = 0; i < c->nterms; i++) roots[c->terms[i]] = true;
    roots[c->on->predicate] = roots[s->having] = true;
    for (int i = 0; i < s->hidden; i++) roots[s->extra[i]] = true;
    const context *next = c->forward == r_probe ? c->consumer : NULL;
    for (unsigned i = 0; i < s->schema.count; i++) {
        if (c->forward && !c->computed) {
            if (next && !next->s->concat && !next->needed[i]) continue;
            c->from[c->copies] = (uint8_t)p->code[s->values[i]].val;
            c->to[c->copies++] = (uint8_t)i;
        }
        roots[s->values[i]] = true;
    }
    for (int i = s->hi - 1; i >= s->lo; i--) {
        const ins *n = p->code + i;
        if (!roots[i] && !r_agg_op(n->op)) continue;
        roots[n->a] = roots[n->b] = roots[n->c] = true;
        if (n->op == OP_WINDOW) {
            const window_spec *w = p->windows + n->length;
            for (unsigned j = 0; j < w->keys; j++) roots[w->roots[j]] = true;
        }
        if (n->op == OP_FIELD) used[n->val] = true;
        if (n->op >= OP_SCALAR && n->op <= OP_IN && p->options[n->val].parent) {
            const stage *sub = p->steps + n->val;
            for (int j = sub->lo; j < sub->hi; j++)
                if (p->code[j].op == OP_OUTER) used[p->code[j].val] = true;
        }
    }
    c->conditions = (input_filter){p, c->x->catalog, c->x->args, s, NULL};
    /* A correlated point probe already has an index. Propagating its
     * consumer here would rebuild the whole filtered index per outer row. */
    if (c->forward && !c->computed && !c->pushed) {
        const context *next = c->consumer;
        if (!next->s->concat && !next->on->predicate && next->s->left == R_SOURCE + (s - p->steps))
            c->conditions.consumer = &next->conditions;
    }
    if (!s->outer && !c->outer && !c->on->predicate && !c->on->nested) {
        left->conditions = &c->conditions;
        if (s->right) right->conditions = &c->conditions;
    }
    /* A later build may also test a column of the probe input. Let
     * the provider reject impossible keys only after it has proven
     * that the intervening predicate cannot raise an error. */
    if (c->conditions.consumer && left->conditions && !c->on->nested) {
        const context *next = c->consumer;
        if (next->indexed && !next->s->outer) {
            int col = (int)p->code[s->values[next->s->lkey]].val;
            if (col < c->left) {
                left->future = &next->lookup;
                left->future_field = col;
            }
        }
    }
    /* If the next join consumes a column of this build, weed out
     * impossible keys before inserting them. Never cross a residual. */
    if (c->conditions.consumer && !s->filter && !c->on->predicate && !c->on->nested && s->right && !s->outer) {
        const context *next = c->consumer;
        if (next->indexed && !next->s->outer) {
            int col = (int)p->code[s->values[next->s->lkey]].val;
            if (col >= c->left) {
                right->required = &next->lookup;
                right->required_field = col - c->left;
            }
        }
        /* After the first ordinary evaluation of a leading IN, its immutable
         * set may reject subsequent probe keys. Do not force a lazy subquery
         * to run or discard UNKNOWN before the remaining predicate. */
        const ins *n = p->code + c->conditions.consumer->step->filter;
        while (n->op == OP_AND) n = p->code + n->a;
        const ins *arg = n->op == OP_IN ? p->code + n->a : NULL;
        if (arg && !p->options[n->val].parent && arg->op == OP_FIELD && range_integer(arg->type) &&
            arg->val < s->schema.count) {
            int col = (int)p->code[s->values[arg->val]].val;
            if (col == c->left + s->rkey && range_integer(c->groups.types[s->lkey])) col = s->lkey;
            if (col < c->left) {
                c->member_column = col;
                c->members = c->x->results + n->val;
                c->membership = c->x->seeks + n->val;
            }
        }
    }
    if (!s->right && !c->outer && s->filter && c->x->allow_indexes) {
        const ins *n = p->code + s->filter;
        while (n->op == OP_AND) n = p->code + n->a;
        if (n->op == OP_IN && !p->options[n->val].parent && p->code[n->a].op == OP_FIELD &&
            range_integer(p->code[n->a].type) && range_integer(p->steps[n->val].schema.fields[0].type)) {
            left->subset = c->x->seeks + n->val;
            left->subset_column = (int)p->code[n->a].val;
        }
    } else if (c->membership) {
        left->subset = c->membership;
        left->subset_column = c->member_column;
    }
    left->target = c->fields;
    right->target = c->fields + c->left;
    for (int i = 0; i < c->width; i++) {
        if (!used[i]) c->fields[i].is_null = 1;
        else if (i < c->left) left->fields[left->count++] = (uint8_t)i;
        else right->fields[right->count++] = (uint8_t)(i - c->left);
    }
}

static auk_status build_join(context *c) {
    workspace *w = c->x->work;
    const row_store *r = &c->right;
    const stage *s = c->s;
    if (s->outer < R_FULL && c->x->prune && !w->spill && s->right < R_SOURCE && range_integer(c->key) &&
        range_integer(r->types[s->rkey])) {
        const source *src = r_find(c->x->catalog, c->x->p->refs[s->right - 1].name);
        if (src->kind == R_STORED) {
            scan_filter *f = &c->match;
            f->join = true;
            f->workers = c->x->catalog->workers;
            f->column = s->rkey;
            const ins *code = c->x->p->code, *test = code + s->filter;
            if (!s->outer && !c->on->predicate && test->op == OP_EQ) {
                const ins *a = code + test->a, *b = code + test->b;
                if (a->op == OP_FIELD && b->op == OP_FIELD && range_integer(a->type) && range_integer(b->type) &&
                    (a->val < c->left) != (b->val < c->left)) {
                    c->other = (int)(a->val < c->left ? a->val : b->val);
                    f->second = (int)(a->val < c->left ? b->val : a->val) - c->left + 1;
                }
            }
            f->seek = &c->lookup;
            f->work = w;
            f->stats = &w->stats;
            TRY(src->scan_columns(src->store, NULL, NULL, f));
            if (c->lookup.data || c->lookup.index) {
                c->indexed = src;
                return AUK_OK;
            }
        }
    }
    if (w->spill) {
        TRY(auk_disk_begin(AUK_BIGINT, &c->disk));
        c->payload = r_temp();
        if (!c->payload) return AUK_SPILL_IO;
    }
    /* A materialized aggregate already owns stable, encoded rows for
     * this execution. Build the index over those rows directly. Never
     * borrow a spill cursor, a limited view or a FULL join's ordinals. */
    if (c->x->allow_indexes && !c->outer && !w->spill && s->outer < R_FULL && s->right >= R_SOURCE) {
        unsigned index = s->right - R_SOURCE;
        const auk_program *p = c->x->p;
        const stage *input = p->steps + index;
        if (!input->limit && !input->hidden && !p->options[index].offset && !p->options[index].parent &&
            r_aggregate(p, input)) {
            TRY(r_materialize(c->x, index, NULL));
            const row_store *store = c->x->results + index;
            if (!store->file && !store->skip && store->n == store->count && store->width == r->width &&
                store->n <= store->limit) {
                c->borrowed = store;
                w->stats.scanned += store->n;
            }
        }
    }
    if (!c->borrowed) TRY(scan(c, c->s->right, build_one, NULL));
    if (c->disk) {
        TRY(flush_index(c));
        TRY(auk_disk_finish(c->disk));
        TRY(r_seal(c->payload));
        w->stats.join_bytes += c->payload->length + auk_disk_lookup_bytes(c->disk);
        return AUK_OK;
    }
    if (c->borrowed) r = c->borrowed;
    size_t slots = 1;
    while (slots < r->n) slots *= 2;
    if (slots + r->n > r_available(w) / sizeof(size_t)) return AUK_RESOURCE_LIMIT;
    c->heads = calloc(slots + r->n, sizeof(size_t));
    if (!c->heads) return AUK_NO_MEMORY;
    c->mask = slots - 1;
    c->next = c->heads + slots;
    c->hash_bytes = (slots + r->n) * sizeof(size_t);
    r_charge(w, c->hash_bytes);
    for (size_t i = r->n; i; i--) {
        cell key = r_cell_at(r->list[i - 1], s->rkey, r->types[s->rkey]);
        if (key.is_null) continue;
        size_t h = bucket(c, key, r->types[s->rkey]);
        c->next[i - 1] = c->heads[h];
        c->heads[h] = i;
    }
    return AUK_OK;
}
/* FULL tracks right rows by their original ordinal, including duplicates
 * and NULL keys. Mark matches before applying WHERE. Under a tight spill
 * budget use a sparse file with one addressable byte per right row. */
static auk_status track_right(context *c) {
    uint64_t rows = c->right.count;
    if (!rows) return AUK_OK;
    workspace *w = c->x->work;
    uint64_t bytes = rows / 8 + (rows % 8 != 0);
    if (w->spill && bytes > r_available(w) / 4) {
        if (rows > INT64_MAX) return AUK_RESOURCE_LIMIT;
        c->seen_file = r_temp();
#ifdef AUK_AGENT
        if (ag_active()) TRY(ag_scratch(rows));
#endif
        if (!c->seen_file || ftruncate(c->seen_file->fd, (off_t)rows)) return AUK_SPILL_IO;
        c->seen_file->length = rows;
        w->stats.join_bytes += rows;
        return AUK_OK;
    }
    if (bytes > r_available(w)) return AUK_RESOURCE_LIMIT;
    c->right_seen = calloc((size_t)bytes, 1);
    if (!c->right_seen) return AUK_NO_MEMORY;
    c->seen_bytes = (size_t)bytes;
    r_charge(w, c->seen_bytes);
    return AUK_OK;
}

static auk_status unmatched_right(context *c) {
    if (c->payload) {
        c->right.file = c->payload;
        c->payload = NULL;
    }
    for (int j = 0; j < c->left; j++) c->fields[j] = (cell){.is_null = 1};
    row_iter it = {.store = &c->right};
    auk_status rc;
    for (;;) {
        const cell *row = NULL;
        rc = r_next(&it, &row);
        if (rc || !row) break;
        uint64_t i = it.position - 1;
        uint8_t seen;
        if (c->seen_file) {
            if (auk_read_at(c->seen_file->fd, i, &seen, 1)) {
                rc = AUK_SPILL_IO;
                break;
            }
        } else seen = c->right_seen[i / 8] & (1u << (i % 8));
        if (!seen) {
            memcpy(c->fields + c->left, row, c->right.width * sizeof(cell));
            rc = consume(c);
            if (rc) break;
        }
    }
    r_end_iter(&it);
    return rc;
}

static void drop_join(context *c) {
    free(c->right_seen);
    c->right_seen = NULL;
    c->x->work->used -= c->seen_bytes;
    c->seen_bytes = 0;
    r_drop(c->seen_file);
    c->seen_file = NULL;
    free(c->lookup.data);
    c->x->work->used -= c->lookup.bytes;
    c->lookup = (correlation){0};
    c->indexed = NULL;
    free(c->heads);
    c->heads = NULL;
    c->x->work->used -= c->hash_bytes;
    c->hash_bytes = 0;
    auk_disk_lookup_destroy(c->disk);
    c->disk = NULL;
    if (c->payload) r_drop(c->payload);
    c->payload = NULL;
    c->borrowed = NULL;
    r_clean(&c->right);
}
static auk_status joined(void *state, const cell *row) {
    context *c = state;
    (void)row; /* already in c->fields */
    if (c->on->predicate) {
        r_release_held(c);
        cell value;
        TRY(eval(c, c->on->predicate, &value));
        if (value.is_null || !value.as.i) return AUK_OK;
    }
    AG_CHECK(AG_PAIR, c->s);
    c->matched = true;
    if (c->s->outer >= R_SEMI) return AUK_OK;
    if (c->s->outer == R_FULL) {
        uint64_t i = c->right_id;
        if (i >= c->right.count) return AUK_CORRUPT;
        if (c->seen_file) {
            uint8_t yes = 1;
            if (auk_write_at(c->seen_file->fd, i, &yes, 1)) return AUK_SPILL_IO;
        } else c->right_seen[i / 8] |= (uint8_t)(1u << (i % 8));
    }
    return consume(c);
}

/* The right input of a non-equality join is retained once. Rewinding
 * this cursor also works on a spool under a bounded spill budget. */
static auk_status keep_right(void *state, const cell *v) {
    context *c = state;
    AG_CHECK(AG_SCAN, c->s);
    c->x->work->stats.scanned++;
    return r_store_add(&c->right, v);
}
static auk_status nested_probe(context *c) {
    row_iter it = {.store = &c->right};
    auk_status rc;
    for (;;) {
        const cell *row = NULL;
        rc = r_next(&it, &row);
        if (rc || !row) break;
        memcpy(c->fields + c->left, row, c->right.width * sizeof(*row));
        c->right_id = it.position - 1;
#ifdef AUK_AGENT
        if (ag_active() && (rc = ag_event(AG_JOIN, c->s))) break;
#endif
        rc = joined(c, row);
        if (rc || (c->matched && c->s->outer >= R_SEMI)) break;
    }
    r_end_iter(&it);
    return rc;
}

auk_status r_probe(void *state, const cell *v) {
    context *c = state;
    const stage *s = c->s;
    AG_CHECK(AG_SCAN, c->s);
#ifdef AUK_AGENT
    if (ag_active()) ag_samples(s, v);
#endif
    c->x->work->stats.scanned++;
    if (s->concat) {
        cell values[AUK_FIELDS];
        for (unsigned i = 0; i < s->schema.count; i++)
            TRY(r_cast(v[i], c->branch->fields[i].type, s->schema.fields[i].type, values + i, c->scratch[i],
                       (c->x->p->features & R_DUCK) != 0));
        return r_store_add(c->out, values);
    }
    if (c->membership && c->membership->data && !c->membership->has_null) {
        cell value = v[c->member_column];
        if (!value.is_null && !contains(c->membership, c->members, value.as.i)) return AUK_OK;
    }
    if (v != c->fields) memcpy(c->fields, v, c->left * sizeof(cell));
    if (!s->right) return consume(c);
    AG_CHECK(AG_PROBE, s);
    cell key = v[s->lkey];
    /* A run of equal probes has the same immutable build row. Preserve
     * its grouping slot but repeat ON, WHERE and aggregate evaluation.
     * Invalidate before any lookup that can resize the group map. */
    if (c->group_by_build) {
        if (!key.is_null && c->matched && c->match.value == key.as.i) return joined(c, c->fields + c->left);
        c->last_group = NULL;
    }
    c->matched = false;
    if (c->on->nested) TRY(nested_probe(c));
    else if (!key.is_null && c->indexed) {
        c->match.value = key.as.i;
        if (c->match.second) {
            if (v[c->other].is_null) return AUK_OK;
            c->match.other = v[c->other].as.i;
        }
        TRY(c->indexed->scan_columns(c->indexed->store, joined, c, &c->match));
    } else if (!key.is_null) {
        size_t id = c->disk ? 0 : c->heads[bucket(c, key, c->key)];
        auk_disk_probe d = {0};
        bool first = true;
        while (c->disk || id) {
            AG_CHECK(AG_JOIN, s);
            record_row *r = NULL;
            if (c->disk) {
                int64_t pos;
                bool found, missing;
                TRY(auk_disk_match(c->disk, &d, key_value(key, c->key), first, &found, &pos, &missing));
                first = false;
                if (!found) break;
                uint64_t offset = (uint64_t)pos;
                TRY(r_read(c->payload->fd, &offset, &r));
            } else {
                r = (c->borrowed ? c->borrowed : &c->right)->list[id - 1];
                id = c->next[id - 1];
            }
            cell *right = c->fields + c->left;
            auk_status rc = r_decode(r, c->right.types, c->right.width, right);
            if (!rc && (r_integer(c->key) ? r_wide(key, c->key) == r_wide(right[s->rkey], c->right.types[s->rkey])
                                          : !r_compare(key, right[s->rkey], c->key))) {
                c->right_id = r->serial;
                rc = joined(c, right);
            }
            if (c->disk) free(r);
            if (rc) return rc;
            if (c->matched && s->outer >= R_SEMI) break;
        }
    }
    if (s->outer >= R_SEMI && c->matched != (s->outer == R_SEMI)) return AUK_OK;
    /* The right row can be borrowed from an expired spill window. Never
     * copy it into a group or projection for a left-only result. */
    if (s->outer >= R_SEMI || (!c->matched && s->outer)) {
        for (int i = c->left; i < c->width; i++) c->fields[i] = (cell){.is_null = 1};
        return consume(c);
    }
    return AUK_OK;
}
/* A reusable probe binds the outer column once. An ordinary scan
 * already has its outer row and can bind the value immediately. */
static scan_filter range_filter(context *c, int *probe_column) {
    scan_filter f = {.key = -1, .stats = &c->x->work->stats};
    if (c->s->outer == R_FULL || (c->on && c->on->predicate)) return f;
    const ins *code = c->x->p->code, *n = code + c->s->filter;
    if ((probe_column || c->outer) && c->x->allow_indexes && c->s->left) {
        /* Only a leading equality can drive the lookup without
         * changing the order of potentially fallible terms. */
        const ins *test = n;
        while (test->op == OP_AND) test = code + test->a;
        if (test->op == OP_EQ) {
            const ins *a = code + test->a, *b = code + test->b;
            if (a->op == OP_OUTER) {
                const ins *tmp = a;
                a = b;
                b = tmp;
            }
            if (a->op == OP_FIELD && b->op == OP_OUTER && a->val < c->left && range_integer(a->type) &&
                range_integer(b->type) && (probe_column || !c->outer[b->val].is_null)) {
                f.seek = c->x->seeks + (c->s - c->x->p->steps);
                f.column = (int)a->val;
                if (probe_column) *probe_column = (int)b->val;
                else f.value = c->outer[b->val].as.i;
                f.work = c->x->work;
            }
        }
    }
    if (!c->x->prune || n->op != OP_AND) return f;
    const ins *a = code + n->a, *b = code + n->b;
    if (a->op != OP_GE || b->op != OP_LT || code[a->a].op != OP_FIELD || code[b->a].op != OP_FIELD ||
        code[a->a].val != code[b->a].val || code[a->a].val >= c->left || !range_integer(code[a->a].type))
        return f;
    cell x, y;
    if (r_integer_bound(code, a->b, c->x->args, &x) && r_integer_bound(code, b->b, c->x->args, &y) && !x.is_null &&
        !y.is_null) {
        f.key = (int)code[a->a].val;
        f.low = x.as.i;
        f.high = y.as.i;
    }
    return f;
}
/* Only the comparison immediately after the leading correlation can
 * reject an index hit without bypassing an earlier fallible expression.
 * Candidates with an UNKNOWN second term still evaluate it normally. */
static void prepare_probe(context *c) {
    const auk_program *p = c->x->p;
    const stage *s = c->s;
    c->indexed = r_find(c->x->catalog, p->refs[s->left - 1].name);
    const ins *first = p->code + s->filter, *second = NULL;
    while (first->op == OP_AND) {
        second = p->code + first->b;
        first = p->code + first->a;
    }
    if (!second || (second->op != OP_EQ && second->op != OP_NE)) return;
    const ins *a = p->code + second->a, *b = p->code + second->b;
    if (a->op == OP_OUTER) {
        const ins *tmp = a;
        a = b;
        b = tmp;
    }
    if (a->op == OP_FIELD && b->op == OP_OUTER && range_integer(a->type) && range_integer(b->type)) {
        c->match.second = (int)a->val + 1;
        c->match.unequal = second->op == OP_NE;
        c->other = (int)b->val;
    }
}

/* A point lookup proves its first equality. The optional second
 * comparison is proven only for a non-NULL candidate. If the provider
 * declined the index, the callback must evaluate the entire predicate. */
typedef struct {
    context *stage;
    const scan_filter *filter;
} probe_state;

static auk_status matched_row(void *state, const cell *fields) {
    const probe_state *probe = state;
    context *c = probe->stage;
    const scan_filter *f = probe->filter;
    AG_CHECK(AG_SCAN, c->s);
    c->x->work->stats.scanned++;
    unsigned first = 0;
    if (f->seek && (f->seek->index || f->seek->data)) first = f->second && !fields[f->second - 1].is_null ? 2 : 1;
    r_release_held(c);
    bool pass;
    TRY(passes_terms(c, first, &pass));
    if (!pass) return AUK_OK;
    if (c->grouped) return collect(c, NULL);
    c->matched = true;
    return AUK_OK;
}

/* Bind a correlated point lookup once per worker. Only a scalar aggregate
 * over one integer reference can reuse values between probes. */
static auk_status prepare_match(execution *x, unsigned index, bool scalar) {
    const auk_program *p = x->p;
    const stage *s = p->steps + index;
    if (scalar ? !r_simple_scalar(x, index) : !r_simple_exists(x->catalog, p, s)) return AUK_OK;
    size_t memo = 0;
    if (scalar && !r_span(s->schema.fields[0].type)) {
        unsigned refs = 0;
        for (int j = s->lo; j < s->hi; ++j) refs += p->code[j].op == OP_OUTER;
        size_t bytes = SCALAR_SLOTS * sizeof(scalar_slot);
        if (refs == 1 && bytes <= r_available(x->work) / 16) memo = bytes;
    }
    context *c = calloc(1, sizeof(*c) + memo);
    if (!c) return AUK_NO_MEMORY;
    x->exists[index] = c;
    init_stage(c, x, index);
    c->left = c->width = (int)r_fields(p, s->left)->count;
    if (memo) {
        c->memo = (scalar_slot *)(c + 1);
        r_charge(x->work, memo);
        x->streamed = true;
    }
    filter_terms(c, s->filter);
    c->match = range_filter(c, &c->probe_column);
    c->match.target = c->fields;
    c->match.require_seek = x->partition && c->match.seek;
    if (scalar) {
        c->grouped = true;
        scan_filter unused = {0};
        project_inputs(c, &c->match, &unused);
        c->match.conditions = NULL; /* The predicate depends on the outer row. */
    } else {
        bool needed[R_NODES + 1] = {0}, used[AUK_FIELDS] = {0};
        needed[s->filter] = true;
        for (int j = s->hi - 1; j >= s->lo; --j) {
            if (!needed[j]) continue;
            const ins *n = p->code + j;
            if (n->op == OP_FIELD && !used[n->val]) {
                c->match.fields[c->match.count++] = (uint8_t)n->val;
                used[n->val] = true;
            }
            needed[n->a] = needed[n->b] = true;
        }
    }
    prepare_probe(c);
    return AUK_OK;
}

static auk_status indexed_match(context *parent, unsigned index, bool scalar, cell *out, bool *handled) {
    execution *x = parent->x;
    if (!x->exists[index]) TRY(prepare_match(x, index, scalar));
    context *c = x->exists[index];
    if (!c) return AUK_OK;
    *handled = true;
    c->parent = parent;
    c->outer = parent->fields;
    /* Keep the worker's binding intact across NULL probes. A missing
     * outer key cannot reject UNKNOWN before the residual terms run. */
    scan_filter *f = &c->match, fallback;
    if (f->seek) {
        cell key = c->outer[c->probe_column];
        if (key.is_null || (f->second && c->outer[c->other].is_null)) {
            fallback = *f;
            f = &fallback;
            if (key.is_null) {
                f->seek = NULL;
                f->require_seek = false;
            }
            f->second = 0;
        }
        if (f->seek) f->value = key.as.i;
        if (f->second) f->other = c->outer[c->other].as.i;
    }
    probe_state probe = {c, f};
    const source *src = c->indexed;
    if (scalar) {
        scalar_slot *slot = NULL;
        if (f->seek && c->memo) {
            slot = c->memo + auk_bucket(f->value, SCALAR_SLOTS - 1);
            if (slot->valid && slot->key == f->value) {
                *out = slot->value;
                return AUK_OK;
            }
        }
        if (x->partition && (!f->seek || !src->indexed_keys || !src->indexed_keys(src->store, f->column)))
            return AUK_RESOURCE_LIMIT;
        TRY(src->scan_columns(src->store, matched_row, &probe, f));
        TRY(eval(c, c->s->values[0], out));
        if (slot) *slot = (scalar_slot){f->value, *out, true};
        r_reset_totals(c);
        return AUK_OK;
    }
    const auk_program *p = x->p;
    c->matched = false;
    if (src->store && f->seek && !f->seek->attempted) {
        for (unsigned j = 0; j < p->stages; j++)
            if (x->seeks[j].table == src->store && x->seeks[j].column == f->column) {
                f->seek = x->seeks + j;
                break;
            }
    }
    /* Decline a partition if its equality index cannot fit. A serial
     * retry can use the whole budget instead of rescanning per probe. */
    f->stop = &c->matched;
    TRY(r_scan(src, matched_row, &probe, x->error, f));
    out->as.i = c->matched;
    return AUK_OK;
}
static auk_status read_bound(context *c, unsigned id, uint64_t *value) {
    cell v;
    TRY(eval(c, id, &v));
    const ins *n = c->x->p->code + id;
    if (v.is_null) return n->op == OP_SCALAR ? AUK_OK : AUK_INVALID;
    int64_t amount;
    const char *message = NULL;
    if (n->type.id == AUK_TEXT) {
        if (!auk_parse_i64(v.as.text, v.length, &amount)) message = "Could not convert string to UINT64";
    } else if (n->type.id == AUK_DECIMAL) {
        __int128 coeff = r_wide(v, n->type), unit = r_pow128(n->type.scale);
        __int128 rounded = coeff / unit, rem = coeff % unit;
        __int128 mag = rem < 0 ? -rem : rem;
        if (mag > unit - mag || (mag == unit - mag && (n->op != OP_SCALAR || rounded % 2)))
            rounded += coeff < 0 ? -1 : 1;
        if (rounded < 0 || rounded > INT64_MAX) return AUK_SQL_ARGUMENT;
        amount = (int64_t)rounded;
    } else amount = v.as.i;
    if (!message && amount < 0)
        message = n->type.id == AUK_INTEGER ? "INT32 value is out of range for UINT64"
                                             : "INT64 value is out of range for UINT64";
    if (message) {
        if (c->x->error) c->x->error->message = message;
        return AUK_SQL_ARGUMENT;
    }
    *value = (uint64_t)amount;
    return AUK_OK;
}
static auk_status batch_project(void *state) { return project(state); }
/* A completed batch already has the one count the consumer needs. */
static auk_status batch_frequency(void *state) {
    context *c = state;
    frequencies *f = c->consumer;
    return record_frequency(f, c->totals[c->s->values[f->out->s->groups[0]]].count);
}

/* A right-only ON residual is lowered to a filtered identity projection.
 * Let a batch join apply it while building its index, before NULL extension. */
static const stage *identity_filter(context *c, int ref) {
    if (!can_forward(c, ref)) return NULL;
    const auk_program *p = c->x->p;
    const stage *s = p->steps + (ref - R_SOURCE);
    if (s->right || s->left >= R_SOURCE || s->schema.count != r_fields(p, s->left)->count) return NULL;
    for (unsigned i = 0; i < s->schema.count; i++)
        if (p->code[s->values[i]].op != OP_FIELD || p->code[s->values[i]].val != i) return NULL;
    return s;
}

static auk_status try_batch(context *c, const scan_filter *filter, bool *handled) {
    const stage *s = c->s;
    execution *x = c->x;
    bool direct = !c->grouped && x->sink && x->p->stages == 1 && !s->distinct;
    if (!x->prune || x->work->spill || (!direct && (!c->grouped || c->pending.width)) || !s->left) return AUK_OK;
    const source *left;
    input_path path;
    int ref = s->right;
    bool chain = s->left >= R_SOURCE;
    if (chain) {
        if (!x->allow_indexes || c->outer || !s->ngroup || filter->seek || filter->key >= 0 ||
            !r_input_path(x->catalog, x->p, s, &path) || path.count < 3)
            return AUK_OK;
        left = path.tables[0];
        for (unsigned j = 1; j < path.count; ++j)
            if (path.tables[j]->batch != left->batch) return AUK_OK;
        ref = 0;
    } else left = r_find(x->catalog, x->p->refs[s->left - 1].name);
    if (!left->batch) return AUK_OK;
    const stage *residual = NULL;
    if (ref >= R_SOURCE) {
        residual = identity_filter(c, ref);
        if (!residual) return AUK_OK;
        ref = residual->left;
    }
    const source *right = ref ? r_find(x->catalog, x->p->refs[ref - 1].name) : NULL;
    if (right && right->batch != left->batch) return AUK_OK;
    batch_query q = {.completed = &c->completed,
                     .output = c->out,
                     .path = chain ? &path : NULL,
                     .left = left->store,
                     .right = right ? right->store : NULL,
                     .program = x->p,
                     .step = s,
                     .options = c->opt,
                     .right_filter = residual,
                     .workers = x->catalog->workers,
                     .args = x->args,
                     .filter = filter,
                     .work = x->work,
                     .fields = c->fields,
                     .sink = direct ? x->sink : NULL,
                     .limit = c->out->limit,
                     .skip = c->out->skip,
                     .totals = c->totals,
                     .project = c->forward == frequency ? batch_frequency : batch_project,
                     .context = c};
    row_store initial = *c->out;
    auk_status rc = left->batch(&q, handled);
    c->completed = (group_view){0};
    /* Streaming a partial count distribution can already have changed
     * the parent. Only a fresh execution can safely retry that scan. */
    if (rc && c->forward == frequency) return rc;
    if (rc == AUK_RESOURCE_LIMIT || rc == AUK_NO_MEMORY) {
        /* Temporary group state may compete with output. Release all rows
         * before retrying the ordinary executor under the same budget. */
        r_clean(c->out);
        *c->out = initial;
        r_reset_totals(c);
        *handled = false;
        return AUK_OK;
    }
    return rc;
}

static auk_status run_stage(context *c, const context *groups) {
    const stage *s = c->s;
    const auk_program *p = c->x->p;
    row_store *out = c->out;
    out->work = c->right.work = c->groups.work = c->x->work;
    out->limit = c->groups.limit = c->right.limit = UINT64_MAX;
    out->width = (int)s->schema.count + s->hidden;
    for (unsigned i = 0; i < s->schema.count; i++) out->types[i] = s->schema.fields[i].type;
    for (int i = 0; i < s->hidden; i++) out->types[s->schema.count + i] = p->code[s->extra[i]].type;
    for (unsigned i = 0; i < s->norder; i++) out->key[out->keys++] = s->order[i];
    if (s->limit) TRY(read_bound(c, s->limit, &out->limit));
    if (c->opt->offset) TRY(read_bound(c, c->opt->offset, &out->skip));
    /* A scalar text bound may own a copy. Only the converted integers
     * may be carried into the worker contexts. */
    r_release_held(c);
    if (s->norder && !s->distinct && c->x->allow_indexes && out->limit <= 4096 && out->skip <= 4096 - out->limit &&
        out->limit)
        out->top = out->limit + out->skip;
    if (s->distinct) {
        out->distinct = true;
        for (int i = 0; i < out->width; i++) {
            bool used = false;
            for (int j = 0; j < out->keys; j++)
                if (out->key[j].index == i) used = true;
            if (!used) out->key[out->keys++] = (sort_key){.index = (uint8_t)i};
        }
    }
    if (!s->concat && !c->opt->value_rows) r_window_init(p, s, out, &c->pending);
    if (c->opt->value_rows) {
        unsigned at = s->lo;
        for (int i = 0; i < c->opt->value_rows; i++) {
            cell values[AUK_FIELDS];
            char buffers[AUK_FIELDS][R_SCRATCH];
            for (unsigned j = 0; j < s->schema.count; j++) {
                unsigned id = p->tuples[at++];
                cell v;
                TRY(eval(c, id, &v));
                TRY(r_convert(v, p->code[id].type, s->schema.fields[j].type, values + j, buffers[j]));
            }
            TRY(r_store_add(out, values));
        }
    } else if (s->concat) {
        c->branch = r_fields(p, s->left);
        TRY(scan(c, s->left, r_probe, NULL));
        c->branch = r_fields(p, s->right);
        TRY(scan(c, s->right, r_probe, NULL));
    } else {
        const auk_schema *l = r_fields(p, s->left), *r = r_fields(p, s->right);
        c->left = l ? (int)l->count : 0;
        c->width = c->left + (r ? (int)r->count : 0);
        c->grouped = r_aggregate(p, s);
        if (groups && c->grouped &&
            r_share_totals(c->x->catalog, p, groups->s, &groups->completed, s, c->totals)) {
            TRY(project(c));
            return r_finish(out);
        }
        if (c->x->allow_indexes) filter_terms(c, s->filter);
        else if (s->filter) c->terms[c->nterms++] = s->filter;
        c->groups.width = c->width;
        for (int i = 0; i < c->width; i++)
            c->groups.types[i] = i < c->left ? l->fields[i].type : r->fields[i - c->left].type;
        for (int i = 0; i < s->ngroup; i++) {
            int col = s->groups[i];
            if (c->opt->group[i]) {
                col = c->groups.width++;
                c->groups.types[col] = p->code[c->opt->group[i]].type;
            }
            c->groups.key[c->groups.keys++] = (sort_key){.index = (uint8_t)col};
        }
        scan_filter f = range_filter(c, NULL);
        if (c->pushed) {
            f.seek = c->pushed->seek;
            f.column = (int)p->code[s->values[c->pushed->column]].val;
            f.value = c->pushed->value;
            f.work = c->x->work;
        }
        if (c->x->prune && c->grouped && !s->ngroup && !s->right && (!s->filter || f.key >= 0)) {
            f.step = s;
            f.code = p->code;
            f.totals = c->totals;
        }
        bool handled = false;
        if (s->outer < R_FULL && !c->on->nested && !c->on->predicate) TRY(try_batch(c, &f, &handled));
        if (handled) return r_finish(out);
        c->hashed = hash_groups(c);
        if (c->x->prune) project_inputs(c, &f, &c->match);
        if (r) {
            c->key = l->fields[s->lkey].type;
            c->right.width = (int)r->count;
            for (int i = 0; i < c->right.width; i++) c->right.types[i] = r->fields[i].type;
            if (c->on->nested) {
                TRY(scan(c, s->right, keep_right, NULL));
                TRY(r_finish(&c->right));
            } else TRY(build_join(c));
            if (s->outer == R_FULL) TRY(track_right(c));
            if (c->indexed && c->nterms) {
                unsigned used = 0;
                for (unsigned j = 0; !c->lookup.filtered && j < c->nterms; j++) {
                    unsigned bit = c->terms[j] - 1;
                    if (!(c->lookup.proven[bit / 64] & (UINT64_C(1) << (bit % 64))))
                        c->terms[used++] = c->terms[j];
                }
                if (used != c->nterms) {
                    c->nterms = used;
                    project_inputs(c, &f, &c->match);
                }
            }
            if (c->indexed && !s->outer && !f.seek) {
                f.required = &c->lookup;
                f.required_field = s->lkey;
            }
        }
        /* For direct grouping fields the verifier guarantees that the
         * final expressions cannot use other unaggregated fields. */
        if (c->hashed && c->groups.width == c->width && !c->pending.width) {
            dtype keys[R_KEYS];
            c->compact = true;
            c->group_by_build = c->indexed && !s->outer && c->lookup.unique && !c->match.second;
            for (int i = 0; i < s->ngroup; i++) {
                if (s->groups[i] < c->left) c->group_by_build = false;
                keys[i] = c->groups.types[s->groups[i]];
                c->groups.key[i].index = (uint8_t)i;
            }
            memcpy(c->groups.types, keys, s->ngroup * sizeof(*keys));
            c->groups.width = s->ngroup;
        }
        if (!r_parallel_scan(c, &f)) TRY(scan(c, s->left, r_probe, &f));
        if (s->outer == R_FULL) TRY(unmatched_right(c));
        drop_join(c);
        if (s->ngroup) TRY(reduce_groups(c));
        else if (c->grouped) TRY(project(c));
    }
    if (c->pending.width) {
        r_clean(&c->groups);
        r_reset_totals(c);
        TRY(r_windows(p, s, &c->pending, out));
    }
    if (c->x->work->spill && s != p->steps + p->stages - 1) TRY(r_flush(out));
    return r_finish(out);
}
static auk_status run_forward(execution *x, unsigned i, context *parent, row_store *out, visitor forward,
                               void *consumer, const scan_filter *pushed, const context *groups) {
    context *c = calloc(1, sizeof(*c));
    if (!c) return AUK_NO_MEMORY;
    init_stage(c, x, i);
    c->forward = forward;
    c->pushed = pushed;
    c->consumer = consumer;
    c->out = out;
    c->parent = parent;
    c->outer = parent ? parent->fields : NULL;
    if (forward)
        for (unsigned j = 0; j < c->s->schema.count; j++)
            c->computed |= x->p->code[c->s->values[j]].op != OP_FIELD;
    auk_status rc = run_stage(c, groups);
    r_reset_totals(c);
    drop_join(c);
    r_group_drop(&c->map, x->work);
    r_clean(&c->groups);
    r_clean(&c->pending);
    r_release_held(c);
    free(c);
    return rc;
}

#ifndef AUK_RUNTIME
/* Evaluate one row from an immutable table version. The caller consumes all
 * returned spans before projecting another row. Subqueries see the same view. */
struct r_projection {
    execution query;
    context row;
    row_store result;
    unsigned left, right;
};

auk_status r_projection_open(const auk_catalog *catalog, const auk_program *p, const cell *args,
                              workspace *work, auk_error *error, r_projection **out) {
    TRY(r_verify(catalog, p));
    for (unsigned i = 0; i < p->params; ++i) TRY(r_valid(p->args[i], args[i]));
    r_projection *v = calloc(1, sizeof(*v));
    if (!v) return AUK_NO_MEMORY;
    unsigned k = p->stages - 1;
    const stage *s = &p->steps[k];
    v->left = r_fields(p, s->left)->count;
    v->right = s->right ? r_fields(p, s->right)->count : 0;
    v->query = (execution){.catalog = catalog, .p = p, .args = args, .work = work, .error = error};
    v->result.work = work;
    context *c = &v->row;
    init_stage(c, &v->query, k);
    c->out = &v->result;
    c->left = (int)v->left;
    c->width = (int)(v->left + v->right);
    *out = v;
    return AUK_OK;
}

auk_status r_project_row(r_projection *v, const cell *left, const cell *right, bool *matched, cell *values) {
    context *c = &v->row;
    r_release_held(c);
    memcpy(c->fields, left, v->left * sizeof(cell));
    if (v->right) memcpy(c->fields + v->left, right, v->right * sizeof(cell));
    *matched = false;
    if (c->s->filter) {
        cell pass;
        TRY(eval(c, c->s->filter, &pass));
        if (pass.is_null || !pass.as.i) return AUK_OK;
    }
    *matched = true;
    for (unsigned i = 0; i < c->s->schema.count; ++i) TRY(eval(c, c->s->values[i], values + i));
    return AUK_OK;
}

void r_projection_close(r_projection *v) {
    if (!v) return;
    r_release_held(&v->row);
    r_clean(&v->result);
    r_release_execution(&v->query);
    free(v);
}
#endif
