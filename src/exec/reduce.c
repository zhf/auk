#include "catalog.h"
#include <math.h>

/* Grouped, distinct and analytic aggregates have the same widening,
 * NULL and final conversion semantics. */
teal_status r_answer(const total *v, const ins *n, dtype arg, cell *out, char *scratch) {
    *out = (cell){0};
    if (n->op == OP_COUNT) out->as.i = v->count;
    else if (!v->count || (n->op == OP_STDDEV_SAMP && v->count == 1)) out->is_null = 1;
    else if (n->op == OP_MIN || n->op == OP_MAX || n->op == OP_FIRST || n->op == OP_LAST) *out = v->best;
    else if (n->op == OP_STDDEV_SAMP || n->op == OP_STDDEV_POP)
        out->as.real = sqrt(v->best.as.real / (v->count - (n->op == OP_STDDEV_SAMP)));
    else if (n->op == OP_AVG &&
             (r_timestamp(n->type) || n->type.id == TEAL_TIME || n->type.id == TEAL_TIMESTAMP_NS)) {
        __int128 avg = v->sum / v->count;
        if (avg < INT64_MIN || avg > INT64_MAX) return TEAL_OVERFLOW;
        out->as.i = (int64_t)avg;
    } else if (n->type.id == TEAL_DOUBLE) {
        dtype t = arg;
        double sum = r_real(t) ? v->real : (double)v->sum / (double)r_pow128(t.scale);
        out->as.real = n->op == OP_SUM ? sum : sum / v->count;
    } else {
        return r_narrow(v->sum, n->type, out, scratch);
    }
    return r_valid_span(n->type, *out);
}
teal_status r_accumulate(workspace *work, total *t, const ins *n, dtype arg, cell x) {
    if (x.is_null && n->op != OP_FIRST && n->op != OP_LAST) return TEAL_OK;
    if (t->count == INT64_MAX) return TEAL_OVERFLOW;
    if (n->op == OP_STDDEV_SAMP || n->op == OP_STDDEV_POP) {
        /* Welford's update uses the real slot for the mean and the otherwise
         * unused extremum for the sum of squared deviations. */
        double value = r_real(arg) ? x.as.real : (double)r_wide(x, arg) / (double)r_pow128(arg.scale);
        double delta = value - t->real;
        t->real += delta / (t->count + 1);
        t->best.as.real += delta * (value - t->real);
    } else if (n->op == OP_SUM || n->op == OP_AVG) {
        if (arg.id == TEAL_DATE)
            t->sum += (__int128)x.as.i *
                      (n->type.id == TEAL_TIMESTAMP_NS ? INT64_C(86400000000000) : INT64_C(86400000000));
        else if (r_real(arg)) t->real += x.as.real;
        else if (__builtin_add_overflow(t->sum, r_wide(x, arg), &t->sum)) return TEAL_OVERFLOW;
    } else if (n->op == OP_MIN || n->op == OP_MAX || n->op == OP_FIRST || n->op == OP_LAST) {
        if (!t->count || n->op == OP_LAST ||
            (n->op != OP_FIRST && r_compare(x, t->best, n->type) == (n->op == OP_MIN ? -1 : 1))) {
            if (x.is_null && t->text) {
                work->used -= t->best.length + 1;
                free(t->text);
                t->text = NULL;
            } else if (!x.is_null && r_span(n->type)) {
                workspace *w = work;
                size_t old = t->text ? t->best.length + 1 : 0;
                if (x.length + 1 > r_available(w) + old) return TEAL_RESOURCE_LIMIT;
                char *text = realloc(t->text, x.length + 1);
                if (!text) return TEAL_NO_MEMORY;
                memcpy(text, x.as.text, x.length);
                text[x.length] = 0;
                x.as.text = t->text = text;
                w->used = w->used - old + x.length + 1;
                r_peak(w, 0);
            }
            t->best = x;
        }
    }
    t->count++;
    return TEAL_OK;
}
