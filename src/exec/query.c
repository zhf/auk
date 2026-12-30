#define _POSIX_C_SOURCE 200809L
#include "exec/execution.h"
#include <pthread.h>

struct auk_budget {
    pthread_mutex_t lock;
    size_t available;
};
struct auk_output {
    workspace work;
    auk_schema schema;
    row_store result;
    row_iter it;
    auk_budget *budget;
#ifdef AUK_AGENT
    struct ag_reader *kept;
#endif
};
#ifdef AUK_AGENT
auk_status ag_reader_output(struct ag_reader *reader, const auk_schema *schema, auk_output **out) {
    auk_output *o = calloc(1, sizeof(*o));
    if (!o) return AUK_NO_MEMORY;
    o->kept = reader;
    o->schema = *schema;
    *out = o;
    return AUK_OK;
}
#endif
auk_status auk_budget_create(size_t bytes, auk_budget **out) {
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!bytes) return AUK_INVALID;
    auk_budget *b = malloc(sizeof(*b));
    if (!b) return AUK_NO_MEMORY;
    if (pthread_mutex_init(&b->lock, NULL)) {
        free(b);
        return AUK_NO_MEMORY;
    }
    b->available = bytes;
    *out = b;
    return AUK_OK;
}
void auk_budget_destroy(auk_budget *b) {
    if (b) pthread_mutex_destroy(&b->lock);
    free(b);
}
static bool reserve(auk_budget *b, size_t n) {
    if (!b) return true;
    pthread_mutex_lock(&b->lock);
    bool ok = b->available >= n;
    if (ok) b->available -= n;
    pthread_mutex_unlock(&b->lock);
    return ok;
}
static void refund(auk_budget *b, size_t bytes) {
    if (!b) return;
    pthread_mutex_lock(&b->lock);
    b->available += bytes;
    pthread_mutex_unlock(&b->lock);
}
void auk_output_destroy(auk_output *o) {
    if (!o) return;
#ifdef AUK_AGENT
    if (o->kept) ag_reader_free(o->kept);
#endif
    r_end_iter(&o->it);
    r_clean(&o->result);
    refund(o->budget, o->work.max);
    free(o);
}
auk_run_stats auk_output_stats(const auk_output *o) { return o ? o->work.stats : (auk_run_stats){0}; }
const auk_schema *auk_output_schema(const auk_output *o) { return o ? &o->schema : NULL; }
auk_status auk_output_next(auk_output *o, const cell **row) {
    if (!o || !row) return AUK_INVALID;
#ifdef AUK_AGENT
    if (o->kept) return ag_reader_next(o->kept, row);
#endif
    return r_next(&o->it, row);
}
static auk_status explain(execution *x, auk_output *o) {
    row_store *out = &o->result;
    out->work = x->work;
    out->limit = UINT64_MAX;
    out->width = 1;
    out->types[0] = KIND(AUK_TEXT);
    o->schema.count = 1;
    o->schema.fields[0].type = KIND(AUK_TEXT);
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
auk_status auk_run(const auk_catalog *cat, const auk_program *p, const cell *args, size_t n,
                   const auk_run_options *options, auk_output **out, auk_error *e) {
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

static auk_status run_query(const auk_catalog *cat, const auk_program *p, const cell *args, size_t n,
                            const auk_run_options *options, auk_output **out, auk_error *e,
                            struct column_sink *sink, bool allow_indexes) {
    if (e) *e = (auk_error){0};
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!cat || !p || (n && !args)) return AUK_INVALID;
    if (n != p->params) return AUK_ARGUMENT_COUNT;
    TRY(r_verify(cat, p));
    for (size_t i = 0; i < n; i++) TRY(r_valid(p->args[i], args[i]));
    auk_run_options opt = options ? *options : (auk_run_options){0};
    if (!opt.max_bytes) opt.max_bytes = AUK_DEFAULT_QUERY_BYTES;
    if (!reserve(opt.shared, opt.max_bytes)) return AUK_RESOURCE_LIMIT;
    auk_output *o = calloc(1, sizeof(*o));
    if (!o) {
        refund(opt.shared, opt.max_bytes);
        return AUK_NO_MEMORY;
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
    auk_status rc = AUK_OK;
    if (p->explain) rc = explain(&x, o);
    else {
        unsigned last = p->stages - 1;
        rc = r_run_once(&x, last, NULL, &o->result);
        if (!rc) o->schema = p->steps[last].schema;
    }
    bool indexed = r_release_execution(&x);
    if (rc) {
        auk_output_destroy(o);
        if (indexed && (rc == AUK_RESOURCE_LIMIT || rc == AUK_NO_MEMORY))
            return run_query(cat, p, args, n, options, out, e, sink, false);
        return rc;
    }
    o->it.store = &o->result;
    o->work.stats.peak_bytes = o->work.peak;
    *out = o;
    return AUK_OK;
}

auk_status r_run_into(const auk_catalog *cat, const auk_program *p, const cell *args, size_t n,
                      const auk_run_options *options, auk_output **out, auk_error *e, struct column_sink *sink) {
    return run_query(cat, p, args, n, options, out, e, sink, true);
}
