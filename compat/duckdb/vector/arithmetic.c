/* Vector arithmetic uses the catalog's inferred types. If any lane needs
 * an error, discard the speculative batch and let scalar execution report
 * the original status and position in SQL evaluation order. */
#include "adapter.h"

static inline double as_real(int64_t bits, dtype type, double divisor) {
    return type.id == TEAL_DOUBLE ? dc_real(bits) : (double)bits / divisor;
}

static void unpack(double *dst, const int64_t *src, dtype type, size_t n) {
    if (type.id == TEAL_DOUBLE) {
        memcpy(dst, src, n * sizeof(double));
    } else if (!type.scale) {
        for (size_t i = 0; i < n; i++) dst[i] = (double)src[i];
    } else {
        double scale = (double)r_power(type.scale);
        for (size_t i = 0; i < n; i++) dst[i] = (double)src[i] / scale;
    }
}

/* Dispatch once per non-null vector. Store the rounded value of each SQL
 * operation before the next one consumes it. */
static bool floating_dense(unsigned op, dtype a, dtype b, const dc_vector *left, const dc_vector *right,
                           dc_vector *out, size_t n) {
    double x[DC_LANES], y[DC_LANES];
    unpack(x, left->data, a, n);
    if (right) unpack(y, right->data, b, n);
    switch (op) {
    case OP_CAST: break;
    case OP_NEG:
        for (size_t i = 0; i < n; i++) x[i] = -x[i];
        break;
    case OP_PLUS:
        for (size_t i = 0; i < n; i++) x[i] += y[i];
        break;
    case OP_MINUS:
        for (size_t i = 0; i < n; i++) x[i] -= y[i];
        break;
    case OP_MUL:
        for (size_t i = 0; i < n; i++) x[i] *= y[i];
        break;
    case OP_DIV:
        for (size_t i = 0; i < n; i++) {
            if (y[i] == 0) return false;
            x[i] /= y[i];
        }
        break;
    default: return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (!isfinite(x[i])) return false;
        out->values[i] = dc_bits(x[i]);
    }
    return true;
}

static bool floating(const ins *n, dtype a, dtype b, const dc_vector *left, const dc_vector *right, dc_vector *out,
                     size_t count) {
    if (!out->nullable) return floating_dense(n->op, a, b, left, right, out, count);
    double da = (double)r_power(a.scale), db = (double)r_power(b.scale);
    for (size_t i = 0; i < count; i++) {
        if (out->nulls[i]) continue;
        double x = as_real(left->data[i], a, da);
        double y = right ? as_real(right->data[i], b, db) : 0;
        double z;
        switch (n->op) {
        case OP_CAST: z = x; break;
        case OP_NEG: z = -x; break;
        case OP_PLUS: z = x + y; break;
        case OP_MINUS: z = x - y; break;
        case OP_MUL: z = x * y; break;
        case OP_DIV:
            if (y == 0) return false;
            z = x / y;
            break;
        default: return false;
        }
        if (!isfinite(z)) return false;
        out->values[i] = dc_bits(z);
    }
    return true;
}

static bool decimal(const ins *n, dtype a, dtype b, const dc_vector *left, const dc_vector *right, dc_vector *out,
                    size_t count) {
    /* A product already has the sum of the input scales. For addition and
     * subtraction align coefficients before checking the result precision.
     * Each 64-bit input times at most 10^18 fits a signed 128-bit value. */
    int64_t limit = r_power(n->type.precision);
    int64_t fa = r_power(n->type.scale - a.scale);
    int64_t fb = r_power(n->type.scale - b.scale);
    for (size_t i = 0; i < count; i++) {
        if (out->nullable && out->nulls[i]) continue;
        __int128 x = left->data[i], y = right ? right->data[i] : 0, z;
        switch (n->op) {
        case OP_NEG: z = -x; break;
        case OP_PLUS: z = x * fa + y * fb; break;
        case OP_MINUS: z = x * fa - y * fb; break;
        case OP_MUL: z = x * y; break;
        default: return false;
        }
        if (z <= -limit || z >= limit) return false;
        out->values[i] = (int64_t)z;
    }
    return true;
}

bool dc_arithmetic(const teal_program *p, const ins *n, const dc_vector *left, const dc_vector *right,
                   dc_vector *out, size_t count) {
    dtype a = p->code[n->a].type, b = p->code[n->b].type;
    if (out->nullable) {
        for (size_t i = 0; i < count; i++)
            out->nulls[i] = (left->nullable && left->nulls[i]) || (right && right->nullable && right->nulls[i]);
    }
    if (n->type.id == TEAL_DOUBLE) return floating(n, a, b, left, right, out, count);
    if (n->op != OP_CAST) return decimal(n, a, b, left, right, out, count);

    /* Share the catalog's dialect-specific rounding and exact-cast rules. */
    for (size_t i = 0; i < count; i++) {
        if (out->nullable && out->nulls[i]) continue;
        cell x = {.as.i = left->data[i]}, value;
        char scratch[R_SCRATCH];
        if (r_cast(x, a, n->type, &value, scratch, (p->features & R_DUCK) != 0)) return false;
        out->values[i] = value.as.i;
    }
    return true;
}
