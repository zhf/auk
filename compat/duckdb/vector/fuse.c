/* Block-local reduction for small, direct GROUP BY domains. A failed
 * range proof leaves the entire block for the normal checked evaluator. */
#include "fuse.h"
#include <limits.h>

static bool fixed_type(dtype t) { return integral(t) || t.id == TEAL_DECIMAL; }

static uint16_t canonical(const uint16_t *reuse, unsigned id) { return reuse[id] ? reuse[id] : (uint16_t)id; }

bool dc_plan_fold(dc_fold *f, const batch_query *q, const uint16_t *ops, unsigned nops, const uint16_t *aggs,
                  unsigned nagg, const uint16_t *reuse, const dc_condition *tests, unsigned ntests) {
    const stage *s = q->step;
    const ins *code = q->program->code;
    if (q->right || q->path || q->sink || q->filter->key >= 0 || !s->ngroup || s->ngroup > 2 ||
        nops > DC_FOLD_OPS || nagg < 2 || nagg > DC_FOLD_VALUES + 1 || q->left->n > INT64_MAX)
        return false;
    f->nops = f->nsums = 0;
    for (unsigned j = 0; j < s->ngroup; j++) {
        if (q->options->group[j]) return false;
        unsigned col = s->groups[j];
        f->coded[j] = dc_coded(q->left, col);
        if (!f->coded[j] && !fixed_type(q->left->types[col])) return false;
    }
    for (unsigned j = 0; j < ntests; j++) {
        const ins *n = tests[j].test;
        dtype t = code[n->a].type;
        if (n->op < OP_EQ || n->op > OP_GE || tests[j].bound.is_null ||
            (!fixed_type(t) && t.id != TEAL_DATE && t.id != TEAL_TIMESTAMP))
            return false;
        /* Use a single unsigned distance test for every comparison.
         * NE accepts the circular interval starting just after the bound. */
        int64_t value = tests[j].bound.as.i;
        uint64_t low = (uint64_t)INT64_MIN, high = INT64_MAX;
        switch (n->op) {
        case OP_LT:
            if (value == INT64_MIN) return false;
            high = (uint64_t)value - 1;
            break;
        case OP_LE: high = (uint64_t)value; break;
        case OP_GT:
            if (value == INT64_MAX) return false;
            low = (uint64_t)value + 1;
            break;
        case OP_GE: low = (uint64_t)value; break;
        case OP_EQ: low = high = (uint64_t)value; break;
        case OP_NE:
            low = (uint64_t)value + 1;
            high = (uint64_t)value - 1;
            break;
        }
        f->tests[j].low = low;
        f->tests[j].span = high - low;
        f->tests[j].column = (unsigned)code[n->a].val;
    }
    f->ntests = ntests;
    for (unsigned j = 0; j < nagg; j++) {
        const ins *n = code + aggs[j];
        if (n->val || n->b || (n->op != OP_SUM && n->op != OP_AVG && n->op != OP_COUNT)) return false;
        if (n->op == OP_COUNT) {
            f->slot[j] = 0;
        } else {
            if (f->nsums == DC_FOLD_VALUES) return false;
            f->values[f->nsums++] = canonical(reuse, n->a);
            f->slot[j] = (uint8_t)f->nsums;
        }
    }
    for (unsigned j = 0; j < nops; j++) {
        unsigned id = ops[j];
        if (id > R_NODES) continue; /* direct grouping key */
        const ins *n = code + id;
        if (!fixed_type(n->type)) return false;
        dc_operation *op = f->ops + f->nops++;
        *op = (dc_operation){.id = (uint16_t)id, .op = n->op};
        if (n->op == OP_FIELD || n->op == OP_LIT || n->op == OP_PARAM) continue;
        if (n->op != OP_PLUS && n->op != OP_MINUS && n->op != OP_MUL) return false;
        op->a = canonical(reuse, n->a);
        op->b = canonical(reuse, n->b);
        op->factor_a = op->factor_b = 1;
        if (n->op != OP_MUL) {
            op->factor_a = r_power(n->type.scale - code[n->a].type.scale);
            op->factor_b = r_power(n->type.scale - code[n->b].type.scale);
        }
        op->limit = n->type.id == TEAL_DECIMAL   ? (uint64_t)r_power(n->type.precision) - 1
                    : n->type.id == TEAL_INTEGER ? INT32_MAX
                                                 : INT64_MAX;
    }
    return f->nsums != 0;
}

static uint64_t magnitude(int64_t x) { return x < 0 ? 0 - (uint64_t)x : (uint64_t)x; }

/* Prove each intermediate fits its declared SQL type, including scale
 * alignment, and that every partial sum fits a signed 64-bit lane.
 * This bound includes even rows rejected by WHERE. No arithmetic error
 * can be introduced by evaluating a complete vector before selection. */
static bool safe_values(const dc_fold *f, const batch_query *q, const dc_block *block, bool *narrow) {
    uint64_t bound[R_NODES + 1];
    for (unsigned j = 0; j < f->nops; j++) {
        const dc_operation *op = f->ops + j;
        unsigned id = op->id;
        const ins *n = q->program->code + id;
        if (op->op == OP_FIELD) {
            const teal_block *r = &block->columns[n->val].index;
            if (r->has_null || !r->has_key) return false;
            uint64_t a = magnitude(r->min), b = magnitude(r->max);
            bound[id] = a > b ? a : b;
        } else if (op->op == OP_PARAM || op->op == OP_LIT) {
            cell v = op->op == OP_PARAM ? q->args[n->val] : (cell){.as.i = n->val, .is_null = n->missing};
            if (v.is_null) return false;
            bound[id] = magnitude(v.as.i);
        } else {
            unsigned __int128 a = bound[op->a], b = bound[op->b];
            narrow[j] = a <= INT32_MAX && b <= INT32_MAX;
            unsigned __int128 max = op->op == OP_MUL ? a * b : a * op->factor_a + b * op->factor_b;
            if (max > op->limit) return false;
            bound[id] = (uint64_t)max;
        }
    }
    for (unsigned j = 0; j < f->nsums; j++)
        if (bound[f->values[j]] > INT64_MAX / block->count) return false;
    return true;
}

static void calculate(const dc_operation *op, int64_t *restrict out, const int64_t *x, const int64_t *y,
                      size_t count, bool narrow, bool constant_x) {
    int64_t a = op->factor_a, b = op->factor_b;
    if (op->op == OP_MUL) {
        if (narrow) {
            for (size_t i = 0; i < count; i++) out[i] = (int64_t)(int32_t)x[i] * (int32_t)y[i];
        } else {
            for (size_t i = 0; i < count; i++) out[i] = x[i] * y[i];
        }
    } else if (b == 1 && constant_x) {
        int64_t aligned = x[0] * a;
        if (op->op == OP_PLUS) {
            for (size_t i = 0; i < count; i++) out[i] = aligned + y[i];
        } else {
            for (size_t i = 0; i < count; i++) out[i] = aligned - y[i];
        }
    } else if (op->op == OP_PLUS) {
        for (size_t i = 0; i < count; i++) out[i] = x[i] * a + y[i] * b;
    } else {
        for (size_t i = 0; i < count; i++) out[i] = x[i] * a - y[i] * b;
    }
}

/* Adjacent lanes from the same row share a scattered destination. */
static inline void add_pair(int64_t *dst, int64_t x, int64_t y) {
    dst[0] += x;
    dst[1] += y;
}

/* One row count suffices for all non-null SUM, AVG and COUNT inputs.
 * Keep the lane width constant inside each hot loop. */
static void add_rows(dc_partials *partial, const uint32_t *groups, const int64_t *const *src, unsigned width,
                     size_t base, size_t n) {
    const int64_t *a = src[0], *b = src[1], *c = src[2], *d = src[3], *e = src[4], *f = src[5], *g = src[6];
#define ADD_ROWS(WIDTH)                                    \
    do {                                                   \
        for (size_t i = 0; i < n; i++) {                   \
            unsigned k = groups[i];                        \
            int64_t *dst = partial->groups[k].lanes;       \
            partial->row[k] = (uint16_t)(base + i);        \
            add_pair(dst, 1, a[i]);                        \
            if (WIDTH >= 3) add_pair(dst + 2, b[i], c[i]); \
            if (WIDTH >= 5) add_pair(dst + 4, d[i], e[i]); \
            if (WIDTH >= 7) add_pair(dst + 6, f[i], g[i]); \
        }                                                  \
    } while (0)
    if (width == 1) ADD_ROWS(1);
    else if (width <= 3) ADD_ROWS(3);
    else if (width <= 5) ADD_ROWS(5);
    else ADD_ROWS(7);
#undef ADD_ROWS
}

static void group_ids(const dc_column *column, bool coded, uint32_t *restrict groups, size_t base, size_t n,
                      unsigned stride) {
    uint64_t low = (uint64_t)column->index.min;
    if (column->tiny) {
        const uint8_t *keys = (const uint8_t *)column->data + base;
        for (size_t i = 0; i < n; i++) groups[i] = groups[i] * stride + (keys[i] - (uint32_t)low);
    } else if (coded || column->narrow) {
        const uint32_t *keys = (const uint32_t *)column->data + base;
        for (size_t i = 0; i < n; i++) groups[i] = groups[i] * stride + (keys[i] - (uint32_t)low);
    } else {
        const int64_t *keys = (const int64_t *)column->data + base;
        for (size_t i = 0; i < n; i++) groups[i] = groups[i] * stride + (uint32_t)((uint64_t)keys[i] - low);
    }
}

unsigned dc_fold_block(const dc_fold *f, const batch_query *q, const dc_block *block, dc_vector *const *vectors,
                       dc_partials *partial) {
    const stage *s = q->step;
    unsigned span[2], slots = 1;
    if (!block->count) return 0;
    for (unsigned j = 0; j < s->ngroup; j++) {
        const teal_block *r = &block->columns[s->groups[j]].index;
        uint64_t delta = (uint64_t)r->max - (uint64_t)r->min;
        if (!r->has_key || r->has_null || delta >= DC_FOLD_GROUPS / slots) return 0;
        span[j] = (unsigned)delta + 1;
        slots *= span[j];
    }
    for (unsigned j = 0; j < f->ntests; j++) {
        if (block->columns[f->tests[j].column].index.has_null) return 0;
    }
    bool narrow[DC_FOLD_OPS];
    if (!safe_values(f, q, block, narrow)) return 0;
    /* The final slot absorbs rejected rows and is never merged. */
    memset(partial->groups, 0, (slots + 1) * sizeof(dc_partial));
    static const int64_t zeros[DC_LANES] = {0};
    const int64_t *src[DC_FOLD_VALUES] = {zeros, zeros, zeros, zeros, zeros, zeros, zeros};
    for (size_t base = 0; base < block->count; base += DC_LANES) {
        size_t n = block->count - base;
        if (n > DC_LANES) n = DC_LANES;
        uint32_t groups[DC_LANES] = {0};
        for (unsigned j = 0; j < s->ngroup; j++)
            group_ids(block->columns + s->groups[j], f->coded[j], groups, base, n, span[j]);
        for (unsigned j = 0; j < f->ntests; j++) {
            unsigned column = f->tests[j].column;
            const dc_column *data = block->columns + column;
            uint64_t low = f->tests[j].low, limit = f->tests[j].span;
            for (size_t i = 0; i < n; i++)
                groups[i] = (uint64_t)dc_number(data, base + i) - low <= limit ? groups[i] : slots;
        }
        for (unsigned j = 0; j < f->nops; j++) {
            const dc_operation *op = f->ops + j;
            const ins *node = q->program->code + op->id;
            dc_vector *v = vectors[op->id];
            if (op->op == OP_FIELD) {
                const dc_column *col = block->columns + node->val;
                if (col->narrow) {
                    const int32_t *data = col->data;
                    for (size_t i = 0; i < n; i++) v->values[i] = data[base + i];
                    v->data = v->values;
                } else v->data = (const int64_t *)col->data + base;
            } else {
                v->data = v->values;
                if (op->op == OP_PARAM || op->op == OP_LIT) {
                    int64_t value = op->op == OP_PARAM ? q->args[node->val].as.i : node->val;
                    for (size_t i = 0; i < n; i++) v->values[i] = value;
                } else
                    calculate(op, v->values, vectors[op->a]->data, vectors[op->b]->data, n, narrow[j],
                              q->program->code[op->a].op == OP_LIT || q->program->code[op->a].op == OP_PARAM);
            }
        }
        for (unsigned j = 0; j < f->nsums; j++) src[j] = vectors[f->values[j]]->data;
        add_rows(partial, groups, src, f->nsums, base, n);
    }
    return slots;
}
