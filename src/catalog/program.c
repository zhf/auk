#include "catalog.h"
#include <math.h>
#include <limits.h>

const auk_schema *r_fields(const auk_program *p, int ref) {
    if (!ref) return NULL;
    return ref >= R_SOURCE ? &p->steps[ref - R_SOURCE].schema : &p->refs[ref - 1].schema;
}
static bool numeric(dtype t) { return r_integer(t) || t.id == AUK_DECIMAL || r_real(t); }
static bool fixed(dtype t) { return r_integer(t) || t.id == AUK_DECIMAL; }
static bool null_literal(const ins *n) { return n->op == OP_LIT && n->missing; }
static auk_status common(const ins *a, const ins *b, dtype *out) {
    if (null_literal(a) || r_same(a->type, b->type)) *out = b->type;
    else if (null_literal(b)) *out = a->type;
    else if (r_integer(a->type) && r_integer(b->type))
        *out = KIND(a->type.id == AUK_HUGEINT || b->type.id == AUK_HUGEINT ? AUK_HUGEINT : AUK_BIGINT);
    else if (numeric(a->type) && numeric(b->type)) {
        if ((a->type.id == AUK_HUGEINT && b->type.id == AUK_DECIMAL) ||
            (b->type.id == AUK_HUGEINT && a->type.id == AUK_DECIMAL))
            return AUK_BINDING;
        if (r_real(a->type) || r_real(b->type)) {
            if ((a->type.id == AUK_DOUBLE && b->type.id == AUK_DECIMAL) ||
                (b->type.id == AUK_DOUBLE && a->type.id == AUK_DECIMAL))
                return AUK_BINDING;
            *out = KIND(a->type.id == AUK_DOUBLE || b->type.id == AUK_DOUBLE ? AUK_DOUBLE : AUK_FLOAT);
        } else
            *out = (dtype){AUK_DECIMAL, r_wide_decimal(a->type) || r_wide_decimal(b->type) ? 38 : 18,
                           a->type.scale > b->type.scale ? a->type.scale : b->type.scale};
    } else return AUK_BINDING;
    return AUK_OK;
}
/* Derive a VALUES column from all its rows. NULL literals alone do
 * not decide the type. The loader repeats the compiler's checks. */
auk_status r_values_type(const auk_program *p, const stage *s, unsigned col, dtype *type, bool *untyped) {
    unsigned rows = p->options[s - p->steps].value_rows;
    unsigned width = s->schema.count;
    if (!width || width > AUK_FIELDS || col >= width || rows * width > (unsigned)(s->hi - s->lo))
        return AUK_BINDING;
    *type = KIND(AUK_BIGINT);
    *untyped = true;
    for (unsigned i = 0; i < rows; i++) {
        unsigned id = p->tuples[s->lo + i * width + col];
        if (id < s->lo || id >= s->hi) return AUK_BINDING;
        const ins *v = p->code + id;
        if (null_literal(v)) continue;
        if (*untyped) *type = v->type;
        else {
            ins left = {.op = OP_FIELD, .type = *type};
            TRY(common(&left, v, type));
        }
        *untyped = false;
    }
    return AUK_OK;
}
/* A UNION can widen integer branches without converting either input in
 * place. Only a literal untyped NULL can adopt an unrelated column type. */
static bool untyped_column(const auk_program *p, int ref, unsigned col) {
    if (ref < R_SOURCE) return false;
    const stage *s = &p->steps[ref - R_SOURCE];
    if (p->options[ref - R_SOURCE].value_rows) {
        bool untyped;
        dtype type;
        return !r_values_type(p, s, col, &type, &untyped) && untyped;
    }
    if (s->concat) return false;
    const ins *value = p->code + s->values[col];
    if ((p->features & R_DUCK) &&
        (value->op == OP_MIN || value->op == OP_MAX || value->op == OP_FIRST || value->op == OP_LAST))
        value = p->code + value->a;
    return null_literal(value);
}
auk_status r_union_schema(const auk_program *p, const stage *s, auk_schema *schema) {
    const auk_schema *l = r_fields(p, s->left), *r = r_fields(p, s->right);
    if (!l || !r || l->count != r->count) return AUK_BINDING;
    *schema = *l;
    for (unsigned i = 0; i < l->count; ++i) {
        dtype a = l->fields[i].type, b = r->fields[i].type;
        if (r_same(a, b)) continue;
        if (untyped_column(p, s->left, i)) schema->fields[i].type = b;
        else if (untyped_column(p, s->right, i)) continue;
        else if ((p->features & R_DUCK) &&
                 ((a.id == AUK_TEXT && r_integer(b)) || (b.id == AUK_TEXT && r_integer(a))))
            schema->fields[i].type = KIND(AUK_TEXT);
        else if ((a.id == AUK_FLOAT || b.id == AUK_FLOAT) && numeric(a) && numeric(b))
            schema->fields[i].type = KIND(a.id == AUK_DOUBLE || b.id == AUK_DOUBLE ? AUK_DOUBLE : AUK_FLOAT);
        else if ((p->features & R_WIDE_DECIMAL) &&
                 ((a.id == AUK_DECIMAL && fixed(b)) || (b.id == AUK_DECIMAL && fixed(a)))) {
            int scale = a.scale > b.scale ? a.scale : b.scale;
            int left = a.id == AUK_DECIMAL ? a.precision - a.scale : a.id == AUK_INTEGER ? 10 : 19;
            int right = b.id == AUK_DECIMAL ? b.precision - b.scale : b.id == AUK_INTEGER ? 10 : 19;
            int width = (left > right ? left : right) + scale;
            schema->fields[i].type = (dtype){AUK_DECIMAL, (uint8_t)(width > 38 ? 38 : width), (uint8_t)scale};
        } else if (r_integer(a) && r_integer(b))
            schema->fields[i].type = KIND(a.id == AUK_HUGEINT || b.id == AUK_HUGEINT ? AUK_HUGEINT : AUK_BIGINT);
        else return AUK_BINDING;
    }
    return AUK_OK;
}
/* Both the SQL compiler and loader derive expression types from operands. */
auk_status r_infer(const auk_program *p, const stage *s, ins *n) {
    const ins *a = p->code + n->a, *b = p->code + n->b, *c = p->code + n->c;
    dtype t = KIND(AUK_BIGINT);
    int arity = 2;
    switch (n->op) {
    case OP_SERIES:
        if (s->left || n->val < 0 || n->val > 1 || !r_integer(a->type) || (n->b && !r_integer(b->type)) ||
            (n->c && !r_integer(c->type)))
            return AUK_BINDING;
        arity = n->c ? 3 : n->b ? 2 : 1;
        break;
    case OP_FIELD: {
        const auk_schema *l = r_fields(p, s->left), *r = r_fields(p, s->right);
        if (!l || n->val < 0 || n->val >= l->count + (r ? r->count : 0)) return AUK_BINDING;
        t = n->val < l->count ? l->fields[n->val].type : r->fields[n->val - l->count].type;
        arity = 0;
        break;
    }
    case OP_PARENT_AGG:
        if (n->val < 1 || n->val > p->nodes || !r_type(n->type)) return AUK_BINDING;
        t = n->type;
        arity = 0;
        break;
    case OP_OUTER:
        if (n->val < 0 || n->val >= 2 * AUK_FIELDS || !r_type(n->type)) return AUK_BINDING;
        t = n->type;
        arity = 0;
        break;
    case OP_SCALAR:
    case OP_EXISTS:
    case OP_IN: {
        if (n->val < 0 || n->val >= s - p->steps) return AUK_BINDING;
        const auk_schema *schema = &p->steps[n->val].schema;
        if (n->op != OP_EXISTS && schema->count != 1) return AUK_BINDING;
        t = n->op == OP_SCALAR ? schema->fields[0].type : KIND(AUK_BOOLEAN);
        if (n->op == OP_IN) {
            dtype btype = schema->fields[0].type;
            if (!null_literal(a) && !untyped_column(p, R_SOURCE + (int)n->val, 0) && !r_same(a->type, btype) &&
                !(r_integer(a->type) && r_integer(btype)))
                return AUK_BINDING;
        }
        arity = n->op == OP_IN;
        break;
    }
    case OP_WINDOW: {
        if (n->length >= p->window_count || n->c || n->b) return AUK_BINDING;
        if (n->val >= OP_COUNT && n->val <= OP_AVG) {
            ins agg = {.op = (uint16_t)n->val, .a = n->a};
            TRY(r_infer(p, s, &agg));
            t = agg.type;
            arity = n->a != 0;
        } else if (n->val == OP_LAG || n->val == OP_LEAD) {
            t = a->type;
            arity = 1;
        } else if (n->val == OP_ROW_NUMBER || n->val == OP_RANK || n->val == OP_DENSE_RANK) arity = 0;
        else return AUK_BINDING;
        break;
    }
    case OP_PARAM:
        if (n->val < 0 || n->val >= p->params) return AUK_ARGUMENT_COUNT;
        t = p->args[n->val];
        arity = 0;
        break;
    case OP_LIT: {
        t = n->type;
        if (!r_type(t) || n->missing > 1) return AUK_BINDING;
        cell v = {.as.i = n->val, .is_null = n->missing};
        if (r_span(t)) {
            if (n->val < 0 || n->val > p->bytes || n->length > p->bytes - n->val) return AUK_BINDING;
            v.as.text = p->literals + n->val;
            v.length = n->length;
        }
        TRY((p->features & R_DUCK) && r_timestamp(t) ? r_valid_span(t, v) : r_valid(t, v));
        arity = 0;
        break;
    }
    case OP_CAST:
        t = n->type;
        if (!r_type(t)) return AUK_BINDING;
        if (!null_literal(a) && !r_same(a->type, t) && t.id != AUK_TEXT && a->type.id != AUK_TEXT &&
            !(a->type.id == AUK_DATE && r_timestamp(t)) &&
            !(r_timestamp(a->type) && (t.id == AUK_DATE || t.id == AUK_TIME || r_timestamp(t))) &&
            !(r_real(a->type) && r_real(t)) && !(numeric(t) && numeric(a->type) && a->type.id != AUK_DOUBLE))
            return AUK_BINDING;
        arity = 1;
        break;
    case OP_LIKE:
        if ((a->type.id != AUK_TEXT && !null_literal(a)) || (b->type.id != AUK_TEXT && !null_literal(b)))
            return AUK_BINDING;
        t = KIND(AUK_BOOLEAN);
        break;
    case OP_SUBSTRING:
        if ((a->type.id != AUK_TEXT && !null_literal(a)) || n->val < 1 || n->val > UINT32_MAX) return AUK_BINDING;
        t = KIND(AUK_TEXT);
        arity = 1;
        break;
    case OP_YEAR:
        if (a->type.id != AUK_DATE && !r_timestamp(a->type)) return AUK_BINDING;
        arity = 1;
        break;
    case OP_FIRST:
    case OP_LAST:
        if (n->val) return AUK_BINDING;
        t = a->type;
        arity = 1;
        break;
    case OP_STDDEV_SAMP:
    case OP_STDDEV_POP:
        if (!numeric(a->type)) return AUK_BINDING;
        arity = 1;
        t = KIND(AUK_DOUBLE);
        break;
#ifdef AUK_AGENT
    case OP_ROUND:
        if (!numeric(a->type) || n->val < 0 || n->val > 38) return AUK_BINDING;
        arity = 1;
        t = a->type;
        if (t.id == AUK_DECIMAL && n->val < t.scale) t.scale = (uint8_t)n->val;
        break;
#endif
    case OP_ABS:
    case OP_NEG:
    case OP_SUM:
    case OP_AVG:
    case OP_MIN:
    case OP_MAX:
        t = a->type;
        arity = 1;
        if (n->op == OP_AVG && (t.id == AUK_DATE || r_timestamp(t) || t.id == AUK_TIME)) {
            if (t.id == AUK_DATE) t = KIND(p->features & R_DUCK_TYPES ? AUK_TIMESTAMP_NS : AUK_TIMESTAMP);
            break;
        }
        if (n->op != OP_MIN && n->op != OP_MAX && !numeric(t)) return AUK_BINDING;
        if (n->op == OP_AVG || (n->op == OP_SUM && t.id == AUK_FLOAT)) t = KIND(AUK_DOUBLE);
        if (n->op == OP_SUM && r_integer(t))
            t = KIND((p->features & R_DUCK) || t.id == AUK_HUGEINT ? AUK_HUGEINT : AUK_BIGINT);
        if (n->op == OP_SUM && t.id == AUK_DECIMAL)
            t.precision = (p->features & R_WIDE_DECIMAL) || r_wide_decimal(t) ? 38 : 18;
        break;
    case OP_COUNT: arity = n->a ? 1 : 0; break;
    case OP_NULL:
    case OP_NONNULL:
        t = KIND(AUK_BOOLEAN);
        arity = 1;
        break;
    case OP_AND:
    case OP_OR:
    case OP_NOT:
        if ((a->type.id != AUK_BOOLEAN && !null_literal(a) && !((p->features & R_DUCK) && r_integer(a->type))) ||
            (n->op != OP_NOT && b->type.id != AUK_BOOLEAN && !null_literal(b) &&
             !((p->features & R_DUCK) && r_integer(b->type))))
            return AUK_BINDING;
        arity = n->op == OP_NOT ? 1 : 2;
        t = KIND(AUK_BOOLEAN);
        break;
    case OP_CASE:
        if (a->type.id != AUK_BOOLEAN && !null_literal(a)) return AUK_BINDING;
        TRY(common(b, c, &t));
        arity = 3;
        break;
    case OP_COALESCE: TRY(common(a, b, &t)); break;
    case OP_DISTINCT:
    case OP_NOT_DISTINCT:
    case OP_EQ:
    case OP_NE:
    case OP_LT:
    case OP_LE:
    case OP_GT:
    case OP_GE:
        if (!((p->features & R_DUCK) && numeric(a->type) && numeric(b->type) &&
              (r_real(a->type) || r_real(b->type))))
            TRY(common(a, b, &t));
        t = KIND(AUK_BOOLEAN);
        break;
    case OP_PLUS:
    case OP_MINUS:
    case OP_MUL:
    case OP_DIV:
    case OP_IDIV:
    case OP_MOD:
        if ((p->features & R_DUCK) && (n->op == OP_PLUS || n->op == OP_MINUS) &&
            (a->type.id == AUK_DATE || b->type.id == AUK_DATE)) {
            if (n->op == OP_MINUS && a->type.id == AUK_DATE && b->type.id == AUK_DATE) t = KIND(AUK_BIGINT);
            else if ((a->type.id == AUK_DATE && b->type.id == AUK_INTEGER) ||
                     (n->op == OP_PLUS && a->type.id == AUK_INTEGER && b->type.id == AUK_DATE))
                t = KIND(AUK_DATE);
            else return AUK_BINDING;
            break;
        }
        if ((p->features & R_DUCK) && numeric(a->type) && numeric(b->type) && (r_real(a->type) || r_real(b->type)))
            t = KIND(a->type.id == AUK_DOUBLE || b->type.id == AUK_DOUBLE ? AUK_DOUBLE : AUK_FLOAT);
        else TRY(common(a, b, &t));
        if (!numeric(t) || ((n->op == OP_MOD || n->op == OP_IDIV) && !r_integer(t))) return AUK_BINDING;
        if (t.id == AUK_DECIMAL) {
            t.precision = 18;
            if (n->op == OP_MUL) t.scale = a->type.scale + b->type.scale;
            if ((p->features & R_WIDE_DECIMAL) || r_wide_decimal(a->type) || r_wide_decimal(b->type)) {
                int left = a->type.id == AUK_SMALLINT  ? 5
                           : a->type.id == AUK_INTEGER ? 10
                           : a->type.id == AUK_BIGINT  ? 19
                                                       : a->type.precision;
                int right = b->type.id == AUK_SMALLINT  ? 5
                            : b->type.id == AUK_INTEGER ? 10
                            : b->type.id == AUK_BIGINT  ? 19
                                                        : b->type.precision;
                int width;
                if (n->op == OP_MUL) {
                    width = left + right;
                    if (left <= 18 && right <= 18 && width > 18 && t.scale <= 18) width = 18;
                } else {
                    left -= a->type.scale;
                    right -= b->type.scale;
                    width = (left > right ? left : right) + t.scale + 1;
                }
                t.precision = (uint8_t)(width > 38 ? 38 : width);
            }
            if (t.scale > t.precision) return AUK_BINDING;
        }
        if (n->op == OP_DIV && t.id != AUK_FLOAT && (t.id != AUK_DECIMAL || (p->features & R_DUCK)))
            t = KIND(AUK_DOUBLE);
        break;
    default: return AUK_BINDING;
    }
    if (r_agg_op(n->op) && n->b) {
        if (b->type.id != AUK_BOOLEAN && !null_literal(b)) return AUK_BINDING;
        arity = 2;
    }
    if ((n->a != 0) != (arity >= 1) || (n->b != 0) != (arity >= 2) || (n->c != 0) != (arity >= 3))
        return AUK_BINDING;
    n->type = t;
    return AUK_OK;
}
static bool scaled(cell v, dtype t, int scale, __int128 *out) {
    __int128 x = r_wide(v, t);
    if (t.scale == scale) {
        *out = x;
        return true;
    }
    return scale >= t.scale && !__builtin_mul_overflow(x, r_pow128(scale - t.scale), out);
}
static double real(cell v, dtype t) {
    return r_real(t) ? v.as.real : (double)r_wide(v, t) / (double)r_pow128(t.scale);
}
/* Text was validated on ingestion. Walk complete UTF-8 scalar values for
 * SQL character offsets and the single-character wildcard. */
static size_t advance(cell text, size_t pos) {
    ++pos;
    while (pos < text.length && ((unsigned char)text.as.text[pos] & 0xc0) == 0x80) ++pos;
    return pos;
}
/* Look for a required literal pair eight bytes at a time. A hit is
 * only a candidate and is checked by the full UTF-8 matcher below. */
static bool literal_pair(const char *text, size_t n, const char *pair) {
    const uint64_t unit = UINT64_C(0x0101010101010101), high = unit * 128;
    uint64_t a = unit * (unsigned char)pair[0], b = unit * (unsigned char)pair[1];
    while (n >= 9) {
        uint64_t x, y;
        memcpy(&x, text, 8);
        memcpy(&y, text + 1, 8);
        x ^= a;
        y ^= b;
        if (((x - unit) & ~x) & ((y - unit) & ~y) & high) return true;
        text += 8;
        n -= 8;
    }
    for (size_t i = 1; i < n; i++)
        if (text[i - 1] == pair[0] && text[i] == pair[1]) return true;
    return false;
}
static bool like(cell text, cell pattern) {
    const char *s = pattern.as.text;
    if (pattern.length >= 3 && s[0] == '%' && s[1] != '%' && s[1] != '_' && s[2] != '%' && s[2] != '_' &&
        !literal_pair(text.as.text, text.length, s + 1))
        return false;
    size_t i = 0, j = 0, retry = SIZE_MAX, matched = 0;
    while (i < text.length) {
        if (j < pattern.length && pattern.as.text[j] == '%') {
            while (j < pattern.length && pattern.as.text[j] == '%') ++j;
            if (j == pattern.length) return true;
            retry = j;
            matched = i;
        } else if (j < pattern.length && pattern.as.text[j] == '_') {
            ++j;
            i = advance(text, i);
        } else if (j < pattern.length && text.as.text[i] == pattern.as.text[j]) {
            ++i;
            ++j;
        } else if (retry != SIZE_MAX) {
            matched = advance(text, matched);
            /* A literal always begins on a character boundary. Its first
             * byte cannot be a UTF-8 continuation byte. */
            if (pattern.as.text[retry] != '_') {
                const char *p =
                    memchr(text.as.text + matched, (unsigned char)pattern.as.text[retry], text.length - matched);
                if (!p) return false;
                matched = (size_t)(p - text.as.text);
            }
            i = matched;
            j = retry;
        } else return false;
    }
    while (j < pattern.length && pattern.as.text[j] == '%') ++j;
    return j == pattern.length;
}

auk_status r_eval_op(const auk_program *p, const ins *n, cell x, cell y, cell *out, char *buf) {
    dtype a = p->code[n->a].type, b = p->code[n->b].type, t = n->type;
    *out = (cell){0};
    if (n->op == OP_NULL || n->op == OP_NONNULL) {
        out->as.i = (n->op == OP_NULL) == (x.is_null != 0);
        return AUK_OK;
    }
    if (n->op == OP_AND || n->op == OP_OR) {
        if (!x.is_null) x.as.i = r_wide(x, a) != 0;
        if (!y.is_null) y.as.i = r_wide(y, b) != 0;
        int want = n->op == OP_OR;
        if ((!x.is_null && x.as.i == want) || (!y.is_null && y.as.i == want)) out->as.i = want;
        else if (x.is_null || y.is_null) out->is_null = 1;
        else out->as.i = !want;
        return AUK_OK;
    }
    bool distinct = n->op == OP_DISTINCT || n->op == OP_NOT_DISTINCT;
    if (distinct && (x.is_null || y.is_null)) {
        out->as.i = (x.is_null != y.is_null) == (n->op == OP_DISTINCT);
        return AUK_OK;
    }
    if (x.is_null || (n->b && y.is_null)) {
        out->is_null = 1;
        return AUK_OK;
    }
    if (n->op == OP_NOT) {
        out->as.i = !r_wide(x, a);
        return AUK_OK;
    }
#ifdef AUK_AGENT
    if (n->op == OP_ROUND) {
        if (r_real(a)) {
            double scale = (double)r_pow128((int)n->val);
            double v = x.as.real * scale;
            if (isfinite(v)) v = round(v) / scale;
            else v = x.as.real;
            if (a.id == AUK_FLOAT) return r_float(v, out);
            out->as.real = v;
            return AUK_OK;
        }
        if (a.id == AUK_DECIMAL && t.scale < a.scale) {
            __int128 v = r_wide(x, a), unit = r_pow128(a.scale - t.scale);
            __int128 rem = v % unit;
            return r_narrow(v / unit + (rem >= unit / 2) - (rem <= -unit / 2), t, out, buf);
        }
        *out = x;
        return AUK_OK;
    }
#endif
    if (n->op == OP_ABS) {
        if (r_real(a)) {
            out->as.real = fabs(x.as.real);
            return AUK_OK;
        }
        __int128 value = r_wide(x, a);
        if (value < 0 && __builtin_sub_overflow((__int128)0, value, &value)) return AUK_OVERFLOW;
        return r_narrow(value, t, out, buf);
    }
    if (n->op == OP_CAST) return r_cast(x, a, t, out, buf, (p->features & R_DUCK) != 0);
    if (n->op == OP_LIKE) {
        out->as.i = like(x, y);
        return AUK_OK;
    }
    if (n->op == OP_SUBSTRING) {
        size_t first = 0;
        for (int64_t i = 1; i < n->val && first < x.length; i++) first = advance(x, first);
        size_t end = first;
        for (uint32_t i = 0; i < n->length && end < x.length; i++) end = advance(x, end);
        out->as.text = x.as.text + first;
        out->length = (uint32_t)(end - first);
        return AUK_OK;
    }
    if (n->op == OP_YEAR) {
        out->as.i = auk_calendar_year((auk_type)a.id, x.as.i);
        return AUK_OK;
    }
    if (distinct || (n->op >= OP_EQ && n->op <= OP_GE)) {
        int cmp;
        if (fixed(a) && fixed(b)) {
            int sc = a.scale > b.scale ? a.scale : b.scale;
            __int128 u, v;
            if (!scaled(x, a, sc, &u)) cmp = r_wide(x, a) < 0 ? -1 : 1;
            else if (!scaled(y, b, sc, &v)) cmp = r_wide(y, b) < 0 ? 1 : -1;
            else cmp = (u > v) - (u < v);
        } else if (r_real(a) || r_real(b)) {
            double u = real(x, a), v = real(y, b);
            /* DuckDB promotes the fixed operand to the real operand's
             * width before comparing, including at a binary32 tie. */
            if (a.id != AUK_DOUBLE && b.id != AUK_DOUBLE) {
                u = (float)u;
                v = (float)v;
            }
            cmp = (u > v) - (u < v);
        } else cmp = r_compare(x, y, a);
        out->as.i = distinct ? ((cmp != 0) == (n->op == OP_DISTINCT)) : r_compare_int(n->op, cmp, 0);
        return AUK_OK;
    }
    if (r_real(t)) {
        double u = real(x, a), v = real(y, b);
        if (t.id == AUK_FLOAT) {
            u = (float)u;
            v = (float)v;
        }
        if (n->op == OP_DIV && v == 0) {
            if (p->features & R_NULL_DIV) {
                out->is_null = 1;
                return AUK_OK;
            }
            return AUK_DIVIDE_BY_ZERO;
        }
        out->as.real = n->op == OP_NEG     ? -u
                       : n->op == OP_PLUS  ? u + v
                       : n->op == OP_MINUS ? u - v
                       : n->op == OP_MUL   ? u * v
                                           : u / v;
        return t.id == AUK_FLOAT ? r_float(out->as.real, out) : r_valid(t, *out);
    }
    if (n->op == OP_MUL) {
        __int128 z;
        if (__builtin_mul_overflow(r_wide(x, a), r_wide(y, b), &z)) return AUK_OVERFLOW;
        return r_narrow(z, t, out, buf);
    }
    __int128 u, v;
    if (!scaled(x, a, t.scale, &u) || !scaled(y, b, t.scale, &v)) return AUK_OVERFLOW;
    if (n->op == OP_DIV || n->op == OP_MOD || n->op == OP_IDIV) {
        if (!v) {
            if (p->features & R_NULL_DIV) {
                out->is_null = 1;
                return AUK_OK;
            }
            return AUK_DIVIDE_BY_ZERO;
        }
        if (n->op == OP_IDIV) {
            if (v == -1 && __builtin_sub_overflow((__int128)0, u, &u)) return AUK_OVERFLOW;
            return r_narrow(v == -1 ? u : u / v, t, out, buf);
        }
        if (n->op == OP_MOD) return r_narrow(v == -1 ? 0 : u % v, t, out, buf);
        /* Cancel equal powers before multiplying to avoid a widened overflow. */
        if (r_wide_decimal(a) || r_wide_decimal(b)) return AUK_INCOMPATIBLE;
        __int128 quotient = u / y.as.i, rem = u % y.as.i;
        if (quotient > INT64_MAX || quotient < INT64_MIN) return AUK_OVERFLOW;
        __int128 mul = r_power(b.scale);
        if ((rem * mul) % y.as.i) return AUK_NUMERIC_RANGE;
        return r_narrow(quotient * mul + (rem * mul) / y.as.i, t, out, buf);
    }
    __int128 z;
    if (n->op == OP_NEG) {
        v = u;
        u = 0;
    }
    if (n->op == OP_PLUS ? __builtin_add_overflow(u, v, &z) : __builtin_sub_overflow(u, v, &z))
        return AUK_OVERFLOW;
    return r_narrow(z, t, out, buf);
}

/* EXISTS may stop on its first hit only if the skipped expressions and
 * projections cannot raise an error and the input supports probes. */
bool r_simple_exists(const auk_catalog *cat, const auk_program *p, const stage *s) {
    if (!cat || !s->left || s->left >= R_SOURCE || s->right || s->limit || p->options[s - p->steps].offset ||
        s->ngroup || s->having || s->distinct || s->norder)
        return false;
    const source *src = r_find(cat, p->refs[s->left - 1].name);
    if (!src || (src->kind != R_STORED && src->kind != R_DUCKFILE)) return false;
    for (int i = s->lo; i < s->hi; i++) {
        int op = p->code[i].op;
        if (op != OP_FIELD && op != OP_OUTER && op != OP_LIT && (op < OP_EQ || op > OP_OR)) return false;
    }
    return true;
}

bool r_aggregate(const auk_program *p, const stage *s) {
    for (int i = s->lo; i < s->hi; i++)
        if (r_agg_op(p->code[i].op)) return true;
    return s->ngroup != 0;
}
static bool valid_ref(const auk_program *p, unsigned ref, unsigned i) {
    return (ref > 0 && ref <= p->tables) || (ref >= R_SOURCE && ref < R_SOURCE + i);
}
/* Compare already verified expression trees. Identical literals may live
 * at different offsets in the program's owned string buffer. */
static bool same_tree(const auk_program *p, unsigned i, unsigned j, bool outer) {
    if (i == j) return true;
    if (!i || !j) return false;
    const ins *x = p->code + i, *y = p->code + j;
    if (outer && (x->op == OP_FIELD || x->op == OP_OUTER))
        return x->op == OP_OUTER && y->op == OP_FIELD && x->val == y->val && r_same(x->type, y->type);
    if (x->op != y->op || x->missing != y->missing || !r_same(x->type, y->type) || x->length != y->length)
        return false;
    if (x->op == OP_LIT && r_span(x->type)) {
        if (memcmp(p->literals + x->val, p->literals + y->val, x->length)) return false;
    } else if (x->val != y->val) return false;
    return same_tree(p, x->a, y->a, outer) && same_tree(p, x->b, y->b, outer) && same_tree(p, x->c, y->c, outer);
}

bool r_same_expr(const auk_program *p, unsigned i, unsigned j) { return same_tree(p, i, j, false); }

/* Grouping by a computed expression allows the whole expression inside a
 * correlated child. Only clear references covered by an identical subtree.
 * Each input tree and every grouping root has already been validated. */
static uint64_t uncovered(const auk_program *p, const stage *s, const stage *child) {
    const stage_options *opt = &p->options[s - p->steps];
    uint64_t refs[R_NODES + 1] = {0};
    bool consumed[R_NODES + 1] = {false};
    for (unsigned k = child->lo; k < child->hi; ++k) {
        const ins *n = p->code + k;
        consumed[n->a] = consumed[n->b] = consumed[n->c] = true;
        refs[k] = n->op == OP_OUTER ? UINT64_C(1) << n->val : refs[n->a] | refs[n->b] | refs[n->c];
        for (unsigned i = 0; refs[k] && i < s->ngroup; ++i)
            if (opt->group[i] && same_tree(p, k, opt->group[i], true)) refs[k] = 0;
    }
    uint64_t result = refs[child->filter] | refs[child->having] | refs[p->joins[child - p->steps].predicate];
    if (!child->concat && !p->options[child - p->steps].value_rows)
        for (unsigned i = 0; i < child->schema.count; ++i) result |= refs[child->values[i]];
    for (unsigned k = child->lo; k < child->hi; ++k)
        if (!consumed[k]) result |= refs[k];
    return result;
}

static bool root(const stage *s, int i) { return i >= s->lo && i < s->hi; }
static bool integer_bound(const auk_program *p, const stage *s, unsigned id) {
    if (!id) return true;
    if (!root(s, id)) return false;
    const ins *n = p->code + id;
    if ((p->features & R_DUCK) && (n->op == OP_PLUS || n->op == OP_MINUS || n->op == OP_MUL))
        return integer_bound(p, s, n->a) && integer_bound(p, s, n->b);
    return (n->op == OP_LIT || n->op == OP_PARAM || n->op == OP_SCALAR) &&
           (n->type.id == AUK_BIGINT || n->type.id == AUK_INTEGER ||
            ((p->features & R_DUCK) && n->type.id == AUK_DECIMAL) ||
            (n->op == OP_SCALAR && (n->type.id == AUK_TEXT || n->type.id == AUK_SQLNULL))) &&
           (n->op != OP_SCALAR || !p->options[n->val].parent);
}

static auk_status verify_stage(const auk_program *p, const stage *s, unsigned index, const char **reason) {
    const stage_options *opt = p->options + index;
    const join_clause *join = p->joins + index;
    if (join->nested > 1 || ((join->predicate || join->nested) && (!s->right || s->concat))) return AUK_BINDING;
    if ((!s->left && (s->right || s->concat)) || (s->left && !valid_ref(p, s->left, index)) ||
        (s->right && !valid_ref(p, s->right, index)) || !r_schema(&s->schema, false) || s->outer > R_ANTI ||
        s->distinct > 1 || s->concat > 1 || s->hidden > R_KEYS || (s->hidden && (s->distinct || s->concat)) ||
        s->ngroup > R_KEYS || s->norder > R_KEYS ||
        (opt->parent && (opt->parent <= index + 1 || opt->parent > p->stages || s->concat)))
        return AUK_BINDING;
    if ((s->left >= R_SOURCE && p->options[s->left - R_SOURCE].parent) ||
        (s->right >= R_SOURCE && p->options[s->right - R_SOURCE].parent))
        return AUK_BINDING;
    const auk_schema *l = r_fields(p, s->left), *r = r_fields(p, s->right);
    unsigned width = (l ? l->count : 0) + (r ? r->count : 0);
    if (s->concat) {
        auk_schema schema;
        if (!r || s->filter || s->having || s->ngroup || s->outer || r_union_schema(p, s, &schema) ||
            !r_equal_schema(&schema, &s->schema))
            return AUK_BINDING;
    } else if (r) {
        if (s->lkey >= l->count || s->rkey >= r->count) return AUK_BINDING;
        dtype a = l->fields[s->lkey].type, b = r->fields[s->rkey].type;
        if (!join->nested && !r_same(a, b) && !(r_integer(a) && r_integer(b))) return AUK_BINDING;
    } else if (s->outer) return AUK_BINDING;
    bool used[R_NODES + 1] = {false}, agg[R_NODES + 1] = {false};
    uint8_t depth[R_NODES + 1] = {0};
    uint64_t refs[R_NODES + 1] = {0}, allowed = 0;
    /* Right-side references of a semi/anti join may appear in ON only.
     * Keep this independent of refs, which aggregates and grouping clear. */
    bool hidden[R_NODES + 1] = {false};
    unsigned visible = s->outer >= R_SEMI ? l->count : width;
    for (unsigned i = s->lo; i < s->hi; i++) {
        ins n = p->code[i];
        uint16_t args[] = {n.a, n.b, n.c};
        for (int j = 0; j < 3; j++)
            if (args[j]) {
                unsigned k = args[j];
                if (k < s->lo || k >= i || used[k] || p->code[k].op == OP_WINDOW) return AUK_BINDING;
                used[k] = true;
                if (depth[k] > depth[i]) depth[i] = depth[k];
                agg[i] |= agg[k];
            }
        if (++depth[i] > R_DEPTH) return AUK_RESOURCE_LIMIT;
        if (n.op == OP_SERIES) {
            if (i + 1 != s->hi || s->schema.count != 1 || s->values[0] != i || opt->value_rows || opt->parent ||
                opt->offset || s->hidden || s->ngroup || s->norder || s->filter || s->having || s->limit ||
                s->distinct || index + 1 == p->stages)
                return AUK_BINDING;
            for (unsigned k = s->lo; k < i; k++) {
                int op = p->code[k].op;
                if (r_agg_op(op) || op == OP_WINDOW || (op >= OP_OUTER && op <= OP_IN)) return AUK_BINDING;
            }
        }
        TRY(r_infer(p, s, &n));
        if (s->outer >= R_SEMI)
            hidden[i] = (n.op == OP_FIELD && n.val >= visible) || hidden[n.a] || hidden[n.b] || hidden[n.c];
        if (!r_same(n.type, p->code[i].type)) return AUK_BINDING;
        if (opt->value_rows && (r_agg_op(n.op) || n.op == OP_WINDOW)) return AUK_BINDING;
        if (s->concat && n.op != OP_LIT && n.op != OP_PARAM && n.op != OP_SCALAR) return AUK_BINDING;
        if ((n.op == OP_OUTER || n.op == OP_PARENT_AGG) && !opt->parent) return AUK_BINDING;
        if (n.op == OP_PARENT_AGG) {
            const stage *parent = p->steps + (opt->parent - 1);
            if (!root(parent, (int)n.val) || !r_agg_op(p->code[n.val].op) || !r_same(n.type, p->code[n.val].type))
                return AUK_BINDING;
        }
        if (r_agg_op(n.op)) {
            if (agg[i] || n.val < 0 || n.val > 1 || (n.val && !n.a)) return AUK_BINDING;
            agg[i] = true;
        }
        if (n.op == OP_SCALAR || n.op == OP_EXISTS || n.op == OP_IN) {
            unsigned parent = p->options[n.val].parent;
            if (parent && parent != index + 1) return AUK_BINDING;
            if (parent) {
                const stage *inner = p->steps + n.val;
                for (int k = inner->lo; k < inner->hi; k++) {
                    const ins *col = p->code + k;
                    if (col->op == OP_PARENT_AGG) {
                        if (col->val >= i) return AUK_BINDING;
                        agg[i] = true;
                        continue;
                    }
                    if (col->op != OP_OUTER) continue;
                    if (!l || col->val < 0 || col->val >= visible) return AUK_BINDING;
                    dtype type =
                        col->val < l->count ? l->fields[col->val].type : r->fields[col->val - l->count].type;
                    if (!r_same(type, col->type)) return AUK_BINDING;
                    refs[i] |= UINT64_C(1) << col->val;
                }
            }
        }
    }
    for (unsigned j = 0; j < s->ngroup; j++) {
        unsigned id = opt->group[j];
        if (id) {
            if (!root(s, id) || hidden[id] || agg[id] || p->code[id].op == OP_WINDOW) return AUK_BINDING;
            if (p->code[id].op == OP_FIELD) allowed |= UINT64_C(1) << p->code[id].val;
        } else {
            if (s->groups[j] >= visible) return AUK_BINDING;
            allowed |= UINT64_C(1) << s->groups[j];
        }
    }
    /* Check grouped expressions only after validating every child and its
     * depth. A matched key covers its subtree, never its free columns. */
    if (opt->value_rows) {
        if (s->left || s->right || s->ngroup || s->distinct || s->filter || s->having || s->limit || opt->offset ||
            s->norder || s->hidden)
            return AUK_BINDING;
        for (unsigned j = 0; j < s->schema.count; j++) {
            bool untyped;
            dtype t;
            TRY(r_values_type(p, s, j, &t, &untyped));
            if (!r_same(t, s->schema.fields[j].type)) return AUK_BINDING;
        }
        return AUK_OK;
    }
    bool grouped = r_aggregate(p, s);
    for (unsigned i = s->lo; i < s->hi; i++) {
        const ins *n = p->code + i;
        if (n->op == OP_FIELD) refs[i] = UINT64_C(1) << n->val;
        if (refs[i] && s->ngroup && (p->features & R_DUCK) &&
            (n->op == OP_IN || n->op == OP_EXISTS || n->op == OP_SCALAR))
            refs[i] = uncovered(p, s, p->steps + n->val);
        if (!r_agg_op(n->op)) refs[i] |= refs[n->a] | refs[n->b] | refs[n->c];
        if (n->op == OP_WINDOW) {
            const window_spec *w = p->windows + n->length;
            if (w->partition > w->keys || w->keys > R_KEYS || w->frame > FRAME_BOUNDED) return AUK_BINDING;
            for (unsigned j = 0; j < w->keys; j++) {
                unsigned k = w->roots[j];
                if (k < s->lo || k >= i || p->code[k].op == OP_WINDOW || w->flags[j] > 3) return AUK_BINDING;
                if (hidden[k]) return AUK_BINDING;
                refs[i] |= refs[k];
            }
        }
        for (unsigned j = 0; j < s->ngroup; j++)
            if (r_same_expr(p, i, opt->group[j])) {
                refs[i] = 0;
                break;
            }
    }
    unsigned on = join->predicate;
    if (on && (!root(s, on) || agg[on] || p->code[on].op == OP_WINDOW ||
               (p->code[on].type.id != AUK_BOOLEAN && !null_literal(p->code + on))))
        return AUK_BINDING;
    if (s->filter &&
        (!root(s, s->filter) || hidden[s->filter] || agg[s->filter] || p->code[s->filter].op == OP_WINDOW ||
         (p->code[s->filter].type.id != AUK_BOOLEAN && !null_literal(p->code + s->filter))))
        return AUK_BINDING;
    if (s->having && (!grouped || !root(s, s->having) || hidden[s->having] || (refs[s->having] & ~allowed) ||
                      p->code[s->having].op == OP_WINDOW ||
                      (p->code[s->having].type.id != AUK_BOOLEAN && !null_literal(p->code + s->having))))
        return AUK_BINDING;
    if (!integer_bound(p, s, s->limit) || !integer_bound(p, s, opt->offset)) return AUK_BINDING;
    unsigned working = s->schema.count + s->hidden + 1;
    if (!s->concat)
        for (unsigned i = 0; i < s->schema.count; i++) {
            unsigned id = s->values[i];
            if (!root(s, id) || hidden[id] || !r_same(s->schema.fields[i].type, p->code[id].type))
                return AUK_BINDING;
            if (grouped && (refs[id] & ~allowed)) {
                if (reason && l) {
                    unsigned col = 0;
                    while (!((refs[id] & ~allowed) >> col & 1)) ++col;
                    const char *name = col < l->count ? l->fields[col].name : r->fields[col - l->count].name;
                    *reason = r_detail("column \"%s\" must appear in the GROUP BY clause or must be part of an "
                                       "aggregate function.",
                                       name);
                }
                return AUK_BINDING;
            }
            if (p->code[id].op == OP_WINDOW) working += p->windows[p->code[id].length].keys;
        }
    if (working > R_WIDTH) return AUK_RESOURCE_LIMIT;
    for (unsigned i = 0; i < s->hidden; i++)
        if (!root(s, s->extra[i]) || hidden[s->extra[i]] || p->code[s->extra[i]].op == OP_WINDOW ||
            (grouped && (refs[s->extra[i]] & ~allowed)))
            return AUK_BINDING;
    for (unsigned i = 0; i < s->norder; i++)
        if (s->order[i].index >= s->schema.count + s->hidden || s->order[i].desc > 1 || s->order[i].first > 1)
            return AUK_BINDING;
    return AUK_OK;
}
auk_status r_verify(const auk_catalog *c, const auk_program *p) { return r_check_program(c, p, NULL); }
auk_status r_check_program(const auk_catalog *c, const auk_program *p, const char **reason) {
    if (p->code[0].op || !r_same(p->code[0].type, KIND(AUK_BIGINT)) ||
        (p->features & ~(uint64_t)(R_DUCK | R_NULL_DIV | R_WIDE_DECIMAL | R_SCALAR_FIRST | R_DUCK_TYPES)) ||
        p->tables > R_TABLES || p->params > R_PARAMS || !p->stages || p->stages > R_STAGES || p->nodes > R_NODES ||
        p->bytes > R_BYTES || p->explain > 1 || p->window_count > R_WINDOWS)
        return AUK_INCOMPATIBLE;
    for (unsigned i = 0; i < p->params; i++)
        if (!r_type(p->args[i])) return AUK_INCOMPATIBLE;
    for (unsigned i = 0; i < p->tables; i++) {
        const relation *r = p->refs + i;
        if (!memchr(r->name, 0, AUK_NAME) || !r->name[0] || !r_schema(&r->schema, true)) return AUK_INCOMPATIBLE;
        source *s = r_find(c, r->name);
        if (!s) {
            if (reason) *reason = r_detail("PLAN_INCOMPATIBLE missing table %s", r->name);
            return AUK_INCOMPATIBLE;
        }
        if (!r_equal_schema(&s->spec.schema, &r->schema)) {
            if (reason) {
                const auk_schema *have = &s->spec.schema;
                unsigned j = 0;
                while (j < r->schema.count && j < have->count &&
                       !strcmp(r->schema.fields[j].name, have->fields[j].name) &&
                       r_same(r->schema.fields[j].type, have->fields[j].type))
                    j++;
                *reason = r_detail("PLAN_INCOMPATIBLE schema changed at %s.%s (column %u)", r->name,
                                   j < r->schema.count ? r->schema.fields[j].name : have->fields[j].name, j + 1);
            }
            return AUK_INCOMPATIBLE;
        }
    }
    unsigned pos = 1;
    for (unsigned i = 0; i < p->stages; i++) {
        const stage *s = p->steps + i;
        if (s->lo != pos || s->hi < s->lo || s->hi > p->nodes + 1) return AUK_INCOMPATIBLE;
        TRY(verify_stage(p, s, i, reason));
        pos = s->hi;
    }
    return pos == p->nodes + 1 ? AUK_OK : AUK_INCOMPATIBLE;
}
void auk_program_destroy(auk_program *p) { free(p); }

typedef struct {
    char magic[8];
    uint32_t version, length, crc, layout;
} plan_header;
/* Fill unused plan slots with zeros on load. The on-disk image encodes
 * alternating zero and literal runs of up to 128 bytes. Lengths are checked
 * before advancing either cursor. The CRC covers the decoded program. */
static auk_status unpack(FILE *f, auk_program *p, size_t left) {
    unsigned char *d = (unsigned char *)p;
    while (left) {
        int tag = fgetc(f);
        if (tag == EOF) return AUK_CORRUPT;
        size_t n = (tag & 127) + 1;
        if (n > left) return AUK_CORRUPT;
        if (tag & 128) memset(d, 0, n);
        else if (fread(d, 1, n, f) != n) return AUK_CORRUPT;
        d += n;
        left -= n;
    }
    return fgetc(f) == EOF && !ferror(f) ? AUK_OK : AUK_CORRUPT;
}
static auk_status save(FILE *f, void *arg) {
    auk_program *p = arg;
    bool named = p->params && p->param_names[0][0];
    uint32_t size = named ? sizeof(*p) : offsetof(auk_program, param_names);
    plan_header h = {{0}, named ? 5u : 4u, size, auk_crc32((uint8_t *)p, size), sizeof(ins)};
    memcpy(h.magic, "AUK_PLAN", sizeof(h.magic));
    if (fwrite(&h, 1, sizeof(h), f) != sizeof(h)) return AUK_IO;
    const uint8_t *src = (const uint8_t *)p;
    for (size_t i = 0; i < size;) {
        size_t n = 1;
        bool zero = !src[i];
        while (n < 128 && n < size - i && (!src[i + n]) == zero) n++;
        if (fputc((int)(n - 1) + (zero ? 128 : 0), f) == EOF || (!zero && fwrite(src + i, 1, n, f) != n))
            return AUK_IO;
        i += n;
    }
    return AUK_OK;
}
auk_status auk_program_save(const auk_program *p, const char *path) {
    if (!p) return AUK_INVALID;
    return r_publish(path, save, (void *)p);
}
bool r_param_name(const char *s) {
    if (!*s || !memchr(s, 0, AUK_NAME)) return false;
    for (unsigned j = 0; s[j]; j++) {
        unsigned char ch = s[j];
        if (ch != '_' && (ch < 'a' || ch > 'z') && (ch < 'A' || ch > 'Z') && (!j || ch < '0' || ch > '9'))
            return false;
    }
    return true;
}
static bool names_valid(const auk_program *p) {
    if (!p->params || p->params > R_PARAMS) return false;
    for (unsigned i = 0; i < p->params; i++) {
        if (!r_param_name(p->param_names[i])) return false;
        for (unsigned j = 0; j < i; j++)
            if (!strcasecmp(p->param_names[i], p->param_names[j])) return false;
    }
    return true;
}
auk_status auk_program_load(const auk_catalog *c, const char *path, auk_program **out) {
    return r_load_plan(c, path, out, NULL);
}
auk_status r_load_plan(const auk_catalog *c, const char *path, auk_program **out, const char **reason) {
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!c || !path) return AUK_INVALID;
    FILE *f = fopen(path, "rb");
    if (!f) return AUK_IO;
    plan_header h;
    auk_status rc = AUK_INCOMPATIBLE;
    auk_program *p = NULL;
    if (fread(&h, 1, sizeof(h), f) == sizeof(h) && !memcmp(h.magic, "AUK_PLAN", 8) &&
        ((h.version == 1 && h.length == offsetof(auk_program, features)) ||
         (h.version == 2 && h.length == offsetof(auk_program, options)) ||
         (h.version == 3 && h.length == offsetof(auk_program, joins)) ||
         (h.version == 4 && h.length == offsetof(auk_program, param_names)) ||
         (h.version == 5 && h.length == sizeof(*p))) &&
        h.layout == sizeof(ins)) {
        p = calloc(1, sizeof(*p));
        if (!p) rc = AUK_NO_MEMORY;
        else if (unpack(f, p, h.length) || auk_crc32((uint8_t *)p, h.length) != h.crc) rc = AUK_CORRUPT;
        else if (h.version == 5 && !names_valid(p)) rc = AUK_CORRUPT;
        else if (!r_check_program(c, p, reason)) rc = AUK_OK;
    }
    fclose(f);
    if (rc) free(p);
    else *out = p;
    return rc;
}
