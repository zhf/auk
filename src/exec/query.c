#define _POSIX_C_SOURCE 200809L
#include "exec/execution.h"
#include <pthread.h>

struct teal_budget {
    pthread_mutex_t lock;
    size_t available;
};
struct teal_output {
    workspace work;
    teal_schema schema;
    row_store result;
    row_iter it;
    teal_budget *budget;
};
teal_status teal_budget_create(size_t bytes, teal_budget **out) {
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!bytes) return TEAL_INVALID;
    teal_budget *b = malloc(sizeof(*b));
    if (!b) return TEAL_NO_MEMORY;
    if (pthread_mutex_init(&b->lock, NULL)) {
        free(b);
        return TEAL_NO_MEMORY;
    }
    b->available = bytes;
    *out = b;
    return TEAL_OK;
}
void teal_budget_destroy(teal_budget *b) {
    if (b) pthread_mutex_destroy(&b->lock);
    free(b);
}
static bool reserve(teal_budget *b, size_t n) {
    if (!b) return true;
    pthread_mutex_lock(&b->lock);
    bool ok = b->available >= n;
    if (ok) b->available -= n;
    pthread_mutex_unlock(&b->lock);
    return ok;
}
static void refund(teal_budget *b, size_t bytes) {
    if (!b) return;
    pthread_mutex_lock(&b->lock);
    b->available += bytes;
    pthread_mutex_unlock(&b->lock);
}
void teal_output_destroy(teal_output *o) {
    if (!o) return;
    r_end_iter(&o->it);
    r_clean(&o->result);
    refund(o->budget, o->work.max);
    free(o);
}
teal_run_stats teal_output_stats(const teal_output *o) { return o ? o->work.stats : (teal_run_stats){0}; }
const teal_schema *teal_output_schema(const teal_output *o) { return o ? &o->schema : NULL; }
teal_status teal_output_next(teal_output *o, const cell **row) {
    if (!o || !row) return TEAL_INVALID;
    return r_next(&o->it, row);
}
static teal_status explain(execution *x, teal_output *o) {
    row_store *out = &o->result;
    out->work = x->work;
    out->limit = UINT64_MAX;
    out->width = 1;
    out->types[0] = KIND(TEAL_TEXT);
    o->schema.count = 1;
    o->schema.fields[0].type = KIND(TEAL_TEXT);
    strcpy(o->schema.fields[0].name, "plan");
    for (unsigned i = 0; i < x->p->stages; i++) {
        const stage *s = x->p->steps + i;
        char text[384];
        const char *from = !s->left              ? "single row"
                           : s->left >= R_SOURCE ? "intermediate"
                                                 : x->p->refs[s->left - 1].name;
        const ins *last = x->p->code + (s->hi - 1);
        if (s->hi > s->lo && last->op == OP_SERIES) from = last->val ? "generate_series" : "range";
        bool analytic = false, sub = false, distinct = false;
        for (int j = s->lo; j < s->hi; j++) {
            const ins *n = x->p->code + j;
            analytic |= n->op == OP_WINDOW;
            sub |= n->op == OP_EXISTS || n->op == OP_SCALAR || n->op == OP_IN;
            distinct |= r_agg_op(n->op) && n->val;
        }
        const join_clause *join = x->p->joins + i;
        const char *method = !s->right || s->concat             ? ""
                             : s->outer == R_FULL               ? " FULL JOIN"
                             : s->outer == R_SEMI               ? " SEMI JOIN"
                             : s->outer == R_ANTI               ? " ANTI JOIN"
                             : join->nested && !join->predicate ? " CROSS JOIN"
                             : join->nested ? (s->outer ? " LEFT JOIN NESTED LOOP" : " INNER JOIN NESTED LOOP")
                             : s->outer     ? " LEFT JOIN"
                                            : " INNER JOIN";
        snprintf(text, sizeof(text), "%u %s %s%s%s%s%s%s%s%s%s%s%s%s%s", i + 1,
                 s->concat ? (s->distinct ? "UNION" : "UNION ALL") : "SCAN", from, method,
                 s->filter ? " FILTER" : "",
                 s->ngroup              ? " GROUP BY"
                 : r_aggregate(x->p, s) ? " AGGREGATE"
                                        : "",
                 s->having ? " HAVING" : "", s->distinct ? " DISTINCT" : "", s->norder ? " SORT" : "",
                 s->limit ? " LIMIT" : "", x->p->options[i].offset ? " OFFSET" : "", sub ? " SUBQUERY" : "",
                 x->p->options[i].parent ? " CORRELATED" : "", distinct ? " DISTINCT AGGREGATE" : "",
                 analytic ? " WINDOW" : "");
        cell v = {.as.text = text, .length = (uint32_t)strlen(text)};
        TRY(r_store_add(out, &v));
    }
    return r_finish(out);
}
teal_status teal_run(const teal_catalog *cat, const teal_program *p, const cell *args, size_t n,
                     const teal_run_options *options, teal_output **out, teal_error *e) {
    return r_run_into(cat, p, args, n, options, out, e, NULL);
}

bool r_release_execution(execution *x) {
    bool indexed = x->streamed;
    for (unsigned i = 0; i < x->p->stages; ++i) {
        if (x->exists[i] && x->exists[i]->memo) x->work->used -= SCALAR_SLOTS * sizeof(scalar_slot);
        free(x->exists[i]);
        r_clean(x->results + i);
        indexed |= x->seeks[i].data != NULL;
        r_release(x->work, x->seeks[i].data, x->seeks[i].bytes);
    }
    return indexed;
}

static teal_status run_query(const teal_catalog *cat, const teal_program *p, const cell *args, size_t n,
                             const teal_run_options *options, teal_output **out, teal_error *e,
                             struct column_sink *sink, bool allow_indexes) {
    if (e) *e = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!cat || !p || (n && !args)) return TEAL_INVALID;
    if (n != p->params) return TEAL_ARGUMENT_COUNT;
    TRY(r_verify(cat, p));
    for (size_t i = 0; i < n; i++) TRY(r_valid(p->args[i], args[i]));
    teal_run_options opt = options ? *options : (teal_run_options){0};
    if (!opt.max_bytes) opt.max_bytes = TEAL_DEFAULT_QUERY_BYTES;
    if (!reserve(opt.shared, opt.max_bytes)) return TEAL_RESOURCE_LIMIT;
    teal_output *o = calloc(1, sizeof(*o));
    if (!o) {
        refund(opt.shared, opt.max_bytes);
        return TEAL_NO_MEMORY;
    }
    o->budget = opt.shared;
    o->work.max = opt.max_bytes;
    o->work.spill = opt.spill;
    execution x = {.catalog = cat,
                   .p = p,
                   .work = &o->work,
                   .args = args,
                   .error = e,
                   .prune = !opt.no_prune,
                   .allow_indexes = allow_indexes && !opt.spill && !opt.no_prune,
                   .sink = sink};
    teal_status rc = TEAL_OK;
    if (p->explain) rc = explain(&x, o);
    else {
        unsigned last = p->stages - 1;
        rc = r_run_once(&x, last, NULL, &o->result);
        if (!rc) o->schema = p->steps[last].schema;
    }
    bool indexed = r_release_execution(&x);
    if (rc) {
        teal_output_destroy(o);
        if (indexed && (rc == TEAL_RESOURCE_LIMIT || rc == TEAL_NO_MEMORY))
            return run_query(cat, p, args, n, options, out, e, sink, false);
        return rc;
    }
    o->it.store = &o->result;
    o->work.stats.peak_bytes = o->work.peak;
    *out = o;
    return TEAL_OK;
}

teal_status r_run_into(const teal_catalog *cat, const teal_program *p, const cell *args, size_t n,
                       const teal_run_options *options, teal_output **out, teal_error *e,
                       struct column_sink *sink) {
    return run_query(cat, p, args, n, options, out, e, sink, true);
}
