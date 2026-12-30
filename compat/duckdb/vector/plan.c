#include "vector/batch.h"

/* Only conjunctions of non-throwing comparisons can be compacted in
 * succession. If coercion is inexact the scalar path decides the result. */
static bool prepare_filter(batch *b, unsigned id) {
    const batch_query *q = b->q;
    const ins *code = q->program->code, *test = code + id;
    if (test->op == OP_AND) return prepare_filter(b, test->a) && prepare_filter(b, test->b);
    if (b->ntests == R_KEYS) return false;
    const ins *field = code + test->a, *value = code + test->b;
    if (field->op != OP_FIELD) return false;
    dc_condition *pred = b->tests + b->ntests++;
    pred->test = test;
    if (test->op == OP_NULL || test->op == OP_NONNULL)
        return !r_span(field->type) || dictionary(q, (unsigned)field->val) != NULL;
    if (test->op < OP_EQ || test->op > OP_GE) return false;
    if (field->type.id == TEAL_TEXT) {
        const dc_dictionary *dict = dictionary(q, (unsigned)field->val);
        if (!dict || value->type.id != TEAL_TEXT || !dc_constant(q->program, q->args, value, &pred->bound))
            return false;
        pred->bound_code = dc_find_word(dict, pred->bound);
        return true;
    }
    if (field->type.id == TEAL_DATE || field->type.id == TEAL_TIMESTAMP)
        return r_same(field->type, value->type) && dc_constant(q->program, q->args, value, &pred->bound);
    if (field->type.id == TEAL_DECIMAL) {
        if (!integral(value->type) && value->type.id != TEAL_DECIMAL) return false;
        cell v;
        char buf[R_SCRATCH];
        return dc_constant(q->program, q->args, value, &v) &&
               !r_convert(v, value->type, field->type, &pred->bound, buf);
    }
    return integral(field->type) && r_integer_bound(code, test->b, q->args, &pred->bound);
}

/* For grouped queries the catalog still handles final expressions,
 * HAVING and hidden sort keys. Plain projections use the column sink. */
bool dc_plan_batch(batch *b) {
    const batch_query *q = b->q;
    const stage *s = q->step;
    const ins *code = q->program->code;
    if (!q->path && s->filter && q->filter->key < 0 && !prepare_filter(b, s->filter)) return false;
    if (q->right) {
        bool integers = integral(q->left->types[s->lkey]) && integral(q->right->types[s->rkey]);
        bool texts = dc_coded(q->left, s->lkey) && dc_coded(q->right, s->rkey);
        if (!integers && !texts) return false;
    }
    bool need[R_NODES + 1] = {0}, calendar[R_NODES + 1] = {0};
    const stage *projection = q->path ? q->path->projection : NULL;
    unsigned lo = projection ? projection->lo : s->lo;
    if (projection) {
        /* Even a dropped expression can raise an error. Evaluate each
         * computed projection before reducing the selected rows. */
        for (unsigned i = 0; i < projection->schema.count; i++) {
            unsigned id = projection->values[i];
            if (code[id].op != OP_FIELD) need[id] = true;
        }
    }
    b->dependent = dc_chain_dependent(q);
    if (q->sink) {
        if ((s->norder || q->program->window_count) && !b->order) return false;
        for (unsigned j = 0; j < s->hidden; ++j) need[s->extra[j]] = true;
        for (unsigned j = 0; j < s->schema.count; j++) need[s->values[j]] = true;
    }
    /* Direct group columns have no expression node. Give them synthetic
     * slots after the last possible instruction. */
    for (unsigned j = 0; j < (b->dependent ? 1 : s->ngroup); j++) {
        b->key[j] = q->options->group[j];
        if (b->key[j]) {
            if (q->path) return false;
            dtype type = code[b->key[j]].type;
            if (!integral(type) && type.id != TEAL_DECIMAL) return false;
            need[b->key[j]] = true;
        } else {
            unsigned col = s->groups[j];
            dtype type;
            if (q->path) {
                col = q->path->slots[col];
                if (col >= R_DERIVED) {
                    unsigned id = col - R_DERIVED;
                    if (!integral(code[id].type) && code[id].type.id != TEAL_DECIMAL) return false;
                    b->key[j] = (uint16_t)id;
                    continue;
                }
                b->carry |= col >= TEAL_FIELDS;
                type = q->path->tables[col / TEAL_FIELDS]->store->types[col % TEAL_FIELDS];
            } else
                type =
                    col < (unsigned)q->left->width ? q->left->types[col] : q->right->types[col - q->left->width];
            b->key_dicts[j] = dictionary(q, col);
            if (!integral(type) && type.id != TEAL_DECIMAL && !b->key_dicts[j]) return false;
            b->key[j] = (uint16_t)(R_NODES + 1 + j);
            b->ops[b->nops++] = b->key[j];
        }
    }
    for (int i = s->lo; i < s->hi; ++i) {
        const ins *n = code + i;
        if (n->op == OP_WINDOW) {
            if (!b->order || !need[i]) return false;
            const window_spec *w = q->program->windows + n->length;
            for (unsigned j = 0; j < w->keys; ++j) need[w->roots[j]] = true;
            if (n->a) need[n->a] = true;
        }
        /* An uncorrelated scalar needed only at projection or HAVING
         * stays lazy. A scan-time use fails vector planning below. */
        if ((n->op == OP_SCALAR && (!s->ngroup || q->program->options[n->val].parent)) || n->op == OP_EXISTS ||
            n->op == OP_IN || n->op == OP_OUTER || n->op == OP_PARENT_AGG)
            return false;
        if (r_agg_op(n->op)) {
            if (n->b || n->op >= OP_FIRST || (n->op == OP_AVG && n->type.id == TEAL_TIMESTAMP)) return false;
            /* The row path sorts DISTINCT values before summing. Keep
             * that order for floating-point operations. */
            if (n->val && (n->op == OP_SUM || n->op == OP_AVG) && code[n->a].type.id == TEAL_DOUBLE) return false;
            /* SUM and AVG of the same input share both the widened sum
             * and its non-NULL count. Final conversion is still per call. */
            unsigned slot = b->nagg;
            if (!n->val) {
                for (unsigned j = 0; j < b->nagg; j++) {
                    const ins *prev = code + b->aggregates[j];
                    bool mean = (n->op == OP_SUM || n->op == OP_AVG) && (prev->op == OP_SUM || prev->op == OP_AVG);
                    if (!prev->val && (mean || prev->op == n->op) && r_same_expr(q->program, n->a, prev->a)) {
                        slot = j;
                        break;
                    }
                }
            }
            if (n->a && slot == b->nagg) need[n->a] = true;
            b->accumulator[b->nagg] = (uint16_t)slot;
            b->aggregates[b->nagg++] = (uint16_t)i;
        }
    }
    for (int i = s->hi - 1; i >= (int)lo; --i) {
        if (!need[i]) continue;
        const ins *n = code + i;
        if (n->op == OP_WINDOW) {
            if (projection) return false;
            continue;
        }
        if (q->path && n->op == OP_FIELD) {
            unsigned field = q->path->field[i];
            if (field >= R_DERIVED) {
                b->reuse[i] = (uint16_t)(field - R_DERIVED);
                continue;
            }
            b->carry |= field >= TEAL_FIELDS;
        }
        if (n->type.id == TEAL_TEXT) {
            if (n->op != OP_FIELD || !dictionary(q, q->path ? q->path->field[i] : (unsigned)n->val)) return false;
        } else if (!integral(n->type) && n->type.id != TEAL_DOUBLE && n->type.id != TEAL_DECIMAL) {
            if ((!q->sink && !calendar[i]) || r_span(n->type) || n->op != OP_FIELD) return false;
        }
        switch (n->op) {
        case OP_LIT:
        case OP_PARAM:
        case OP_FIELD: break;
        case OP_YEAR:
            if (code[n->a].op != OP_FIELD ||
                (code[n->a].type.id != TEAL_DATE && code[n->a].type.id != TEAL_TIMESTAMP))
                return false;
            calendar[n->a] = need[n->a] = true;
            break;
        case OP_CAST:
        case OP_NEG:
            if (code[n->a].type.id == TEAL_TEXT) return false;
            need[n->a] = true;
            break;
        case OP_DIV:
            if (n->type.id != TEAL_DOUBLE) return false;
            need[n->a] = need[n->b] = true;
            break;
        case OP_PLUS:
        case OP_MINUS:
        case OP_MUL:
        case OP_MOD: need[n->a] = need[n->b] = true; break;
        default: return false;
        }
    }
    for (unsigned i = lo; i < s->hi; i++) {
        if (!need[i]) continue;
        /* Aggregate arguments can contain identical subexpressions even
         * when the two reductions have different return types. */
        if (!projection && !q->sink && b->nagg > 1) {
            for (unsigned j = s->lo; j < i; j++)
                if (need[j] && !b->reuse[j] && r_same_expr(q->program, i, j)) {
                    b->reuse[i] = (uint16_t)j;
                    break;
                }
        }
        if (!b->reuse[i]) b->ops[b->nops++] = (uint16_t)i;
    }
    b->vector_bytes = sizeof(dc_vector) * (b->nops + (b->ntests != 0));
    if (q->path) b->vector_bytes += q->path->count * LANES * sizeof(uint32_t);
    if (b->vector_bytes) {
        b->vectors = r_reserve(q->work, b->vector_bytes);
        if (!b->vectors) return false;
        for (unsigned i = 0; i < b->nops; i++) b->v[b->ops[i]] = b->vectors + i;
        for (unsigned i = b->q->step->lo; i < b->q->step->hi; i++)
            if (b->reuse[i]) b->v[i] = b->v[b->reuse[i]];
    }
    return true;
}

/* Planning keeps logical output IDs for the streaming paths. Only
 * allocate physical state for the distinct reductions in a batch map. */
void dc_compact_states(batch *b) {
    b->nout = b->nagg;
    b->nagg = 0;
    for (unsigned j = 0; j < b->nout; j++) {
        b->outputs[j] = b->aggregates[j];
        unsigned first = b->accumulator[j];
        if (first == j) {
            b->accumulator[j] = (uint16_t)b->nagg;
            b->aggregates[b->nagg++] = b->outputs[j];
        } else b->accumulator[j] = b->accumulator[first];
    }
}
