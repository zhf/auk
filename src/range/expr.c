#include "expr.h"

#include <math.h>
#include <string.h>

_Static_assert(sizeof(double) == sizeof(int64_t), "DOUBLE requires 64-bit storage");

static bool boolean(const teal_node *n) { return n->op == EX_NULL || n->type == TEAL_BOOLEAN; }

static bool common(const teal_node *a, const teal_node *b, teal_type *type) {
    if (a->op == EX_NULL) *type = b->type;
    else if (b->op == EX_NULL || a->type == b->type) *type = a->type;
    else if (a->type >= TEAL_BOOLEAN || b->type >= TEAL_BOOLEAN) return false;
    else *type = TEAL_DOUBLE;
    return true;
}

bool teal_infer(teal_node *nodes, size_t i, teal_dialect dialect) {
    teal_node *n = &nodes[i];
    const teal_node *a = &nodes[n->a], *b = &nodes[n->b];
    teal_type type;
    switch (n->op) {
    case EX_TEXT: n->type = TEAL_TEXT; return true;
    case EX_DATE: n->type = TEAL_DATE; return true;
    case EX_TIMESTAMP: n->type = TEAL_TIMESTAMP; return true;
    case EX_FIELD: return true;
    case EX_NULL:
    case EX_INTEGER: n->type = TEAL_BIGINT; return true;
    case EX_REAL:
    case EX_DOUBLE: n->type = TEAL_DOUBLE; return n->op == EX_REAL || a->type < TEAL_BOOLEAN;
    case EX_BIGINT: n->type = TEAL_BIGINT; return a->type == TEAL_BOOLEAN || a->type == TEAL_BIGINT;
    case EX_BOOLEAN: n->type = TEAL_BOOLEAN; return a->type <= TEAL_BOOLEAN;
    case EX_BOOL:
    case EX_IS_NULL:
    case EX_IS_NOT_NULL: n->type = TEAL_BOOLEAN; return true;
    case EX_AND:
    case EX_OR:
    case EX_NOT: n->type = TEAL_BOOLEAN; return boolean(a) && (n->op == EX_NOT || boolean(b));
    case EX_CASE: return boolean(a) && common(b, &nodes[n->c], &n->type);
    case EX_COALESCE: return common(a, b, &n->type);
    case EX_EQ:
    case EX_NE:
    case EX_GT:
    case EX_GE:
    case EX_LT:
    case EX_LE: n->type = TEAL_BOOLEAN; return common(a, b, &type);
    case EX_NEG: n->type = a->type; return n->type < TEAL_BOOLEAN;
    default:
        if (!common(a, b, &n->type) || n->type >= TEAL_BOOLEAN) return false;
        if (n->op == EX_MOD && n->type != TEAL_BIGINT) return false;
        if (n->op == EX_DIV) {
            if (n->type == TEAL_BIGINT && dialect == TEAL_POSTGRES_18) n->op = EX_IDIV;
            else n->type = TEAL_DOUBLE;
        }
        return true;
    }
}

static double real_value(teal_value v) { return v.type == TEAL_DOUBLE ? v.as.real : (double)v.as.bigint; }

static void select_value(teal_value *out, teal_value v) {
    out->is_null = v.is_null;
    if (v.is_null) return;
    if (out->type == TEAL_DOUBLE) out->as.real = real_value(v);
    else out->as = v.as;
}

static teal_status checked_int(__int128 n, teal_value *out) {
    if (n < INT64_MIN || n > INT64_MAX) return TEAL_OVERFLOW;
    out->as.bigint = (int64_t)n;
    return TEAL_OK;
}

static int ordering(teal_value a, teal_value b) {
    if (a.type == TEAL_DOUBLE || b.type == TEAL_DOUBLE) {
        double x = real_value(a), y = real_value(b);
        return (x > y) - (x < y);
    }
    if (a.type == TEAL_TEXT) return strcmp(a.as.text, b.as.text);
    if (a.type == TEAL_DATE) return (a.as.days > b.as.days) - (a.as.days < b.as.days);
    if (a.type == TEAL_TIMESTAMP) return (a.as.micros > b.as.micros) - (a.as.micros < b.as.micros);
    if (a.type == TEAL_BOOLEAN) return (int)a.as.boolean - (int)b.as.boolean;
    return (a.as.bigint > b.as.bigint) - (a.as.bigint < b.as.bigint);
}

/* CASE, COALESCE and decisive boolean operands skip unused subtrees. */
static teal_status evaluate(const teal_node *nodes, uint8_t id, const teal_fields *fields, teal_value *out) {
    const teal_node *n = &nodes[id];
    *out = (teal_value){.type = n->type};
    switch (n->op) {
    case EX_FIELD:
        out->is_null = fields->nulls[n->integer];
        if (!out->is_null) *out = teal_decode_slot(n->type, fields->values[n->integer]);
        return TEAL_OK;
    case EX_TEXT:
    case EX_DATE:
    case EX_TIMESTAMP:
    case EX_INTEGER:
    case EX_BOOL: *out = teal_decode_slot(n->type, n->integer); return TEAL_OK;
    case EX_REAL: out->as.real = n->real; return TEAL_OK;
    case EX_NULL: out->is_null = true; return TEAL_OK;
    default: break;
    }

    teal_value a, b;
    teal_status rc = evaluate(nodes, n->a, fields, &a);
    if (rc != TEAL_OK) return rc;
    if (n->op == EX_IS_NULL || n->op == EX_IS_NOT_NULL) {
        out->as.boolean = n->op == EX_IS_NULL ? a.is_null : !a.is_null;
        return TEAL_OK;
    }
    if (n->op == EX_CASE || n->op == EX_COALESCE) {
        if (n->op == EX_COALESCE && !a.is_null) {
            select_value(out, a);
            return TEAL_OK;
        }
        uint8_t child = n->op == EX_CASE && (a.is_null || !a.as.boolean) ? n->c : n->b;
        rc = evaluate(nodes, child, fields, &b);
        if (rc == TEAL_OK) select_value(out, b);
        return rc;
    }
    if (n->op == EX_AND || n->op == EX_OR) {
        bool decisive = n->op == EX_OR;
        if (!a.is_null && a.as.boolean == decisive) {
            out->as.boolean = decisive;
            return TEAL_OK;
        }
        rc = evaluate(nodes, n->b, fields, &b);
        if (rc != TEAL_OK) return rc;
        if (!b.is_null && b.as.boolean == decisive) out->as.boolean = decisive;
        else if (a.is_null || b.is_null) out->is_null = true;
        else out->as.boolean = !decisive;
        return TEAL_OK;
    }
    if (a.is_null) {
        out->is_null = true;
        return TEAL_OK;
    }
    switch (n->op) {
    case EX_DOUBLE: out->as.real = real_value(a); return TEAL_OK;
    case EX_BOOLEAN:
        out->as.boolean = a.type == TEAL_BOOLEAN  ? a.as.boolean
                          : a.type == TEAL_DOUBLE ? a.as.real != 0
                                                  : a.as.bigint != 0;
        return TEAL_OK;
    case EX_BIGINT: out->as.bigint = a.type == TEAL_BOOLEAN ? a.as.boolean : a.as.bigint; return TEAL_OK;
    case EX_NOT: out->as.boolean = !a.as.boolean; return TEAL_OK;
    case EX_NEG:
        if (a.type == TEAL_BIGINT) return checked_int(-(__int128)a.as.bigint, out);
        out->as.real = -a.as.real;
        return TEAL_OK;
    default: break;
    }
    rc = evaluate(nodes, n->b, fields, &b);
    if (rc != TEAL_OK) return rc;
    if (b.is_null) {
        out->is_null = true;
        return TEAL_OK;
    }
    if (n->type == TEAL_BOOLEAN) {
        if (n->op < EX_EQ || n->op > EX_GE) return TEAL_INVALID;
        out->as.boolean = teal_compare((teal_comparison)(n->op - EX_EQ + CMP_EQ), ordering(a, b), 0);
        return TEAL_OK;
    }
    if (n->type == TEAL_DOUBLE) {
        double x = real_value(a), y = real_value(b);
        switch (n->op) {
        case EX_ADD: out->as.real = x + y; break;
        case EX_SUB: out->as.real = x - y; break;
        case EX_MUL: out->as.real = x * y; break;
        case EX_DIV:
            if (y == 0) return TEAL_DIVIDE_BY_ZERO;
            out->as.real = x / y;
            break;
        default: return TEAL_INVALID;
        }
        return isfinite(out->as.real) ? TEAL_OK : TEAL_NUMERIC_RANGE;
    }
    __int128 x = a.as.bigint, y = b.as.bigint;
    switch (n->op) {
    case EX_ADD: return checked_int(x + y, out);
    case EX_SUB: return checked_int(x - y, out);
    case EX_MUL: return checked_int(x * y, out);
    case EX_MOD:
        if (!y) return TEAL_DIVIDE_BY_ZERO;
        out->as.bigint = a.as.bigint == INT64_MIN && b.as.bigint == -1 ? 0 : a.as.bigint % b.as.bigint;
        return TEAL_OK;
    case EX_IDIV:
        if (!y) return TEAL_DIVIDE_BY_ZERO;
        if (a.as.bigint == INT64_MIN && b.as.bigint == -1) return TEAL_OVERFLOW;
        out->as.bigint = a.as.bigint / b.as.bigint;
        return TEAL_OK;
    default: return TEAL_INVALID;
    }
}

teal_status teal_predicate(const teal_statement *s, const teal_fields *fields, bool *match) {
    *match = true;
    if (!s->expr || !s->expr->predicate) return TEAL_OK;
    teal_value v;
    teal_status rc = evaluate(s->expr->nodes, s->expr->predicate, fields, &v);
    if (rc == TEAL_OK) *match = !v.is_null && v.as.boolean;
    return rc;
}

teal_status teal_project(const teal_statement *s, const teal_fields *fields, teal_row *out) {
    *out = (teal_row){0};
    for (size_t i = 0; i < s->projection_count; ++i) {
        teal_value v;
        TRY(evaluate(s->expr->nodes, s->expr->columns[i], fields, &v));
        if (v.is_null) out->nulls |= (uint8_t)(1u << i);
        else if (v.type == TEAL_DOUBLE) out->values[i] = encode_double(v.as.real);
        else if (v.type == TEAL_BOOLEAN) out->values[i] = v.as.boolean;
        else if (v.type == TEAL_TEXT) out->values[i] = (int64_t)(intptr_t)v.as.text;
        else if (v.type == TEAL_DATE) out->values[i] = v.as.days;
        else if (v.type == TEAL_TIMESTAMP) out->values[i] = v.as.micros;
        else out->values[i] = v.as.bigint;
    }
    return TEAL_OK;
}

teal_status teal_expression_total(const teal_statement *s, const teal_table *t, const int64_t *bounds, bool prune,
                                  teal_total *total, teal_result *metrics) {
    metrics->blocks_total = t->blocks;
    uint64_t width = range_width(bounds[0], bounds[1]);
    for (size_t b = 0; b < t->blocks; ++b) {
        if (prune && s->filtered && outside_range(&t->index[b], bounds[0], bounds[1])) {
            ++metrics->blocks_skipped;
            continue;
        }
        teal_view v = scan_block(t, b);
        metrics->rows_scanned += v.end - v.start;
        bool test = s->filtered && !teal_block_range(&v, t->index + b, bounds, prune);
        for (size_t i = v.start; i < v.end; ++i) {
            if (test) {
                i = next_match(v.keys, i, v.end, (uint64_t)bounds[0], width);
                if (i == v.end) break;
            }
            bool key_null = !valid_at(v.keys, i), missing = !valid_at(v.amounts, i);
            teal_fields fields = {{key_null ? 0 : v.keys.values[i], missing ? 0 : v.amounts.values[i]},
                                  {key_null, missing}};
            bool match;
            TRY(teal_predicate(s, &fields, &match));
            if (!match) continue;
            ++metrics->rows_matched;
            total_add(total, fields.values[1], missing, s->aggregate_mask);
        }
    }
    return TEAL_OK;
}
