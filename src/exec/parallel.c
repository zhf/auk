#define _POSIX_C_SOURCE 200809L
#include "exec/execution.h"
#include <pthread.h>

/* The caller takes one partition. Thread creation failure leaves that
 * partition to the caller as well, without replaying published results. */
void r_parallel(unsigned n, void *(*fn)(void *), void *jobs, size_t stride) {
    pthread_t threads[R_WORKERS];
    unsigned started = 0;
    for (unsigned i = 1; i < n; i++) {
        void *job = (char *)jobs + stride * i;
        if (!pthread_create(&threads[started], NULL, fn, job)) started++;
        else fn(job);
    }
    fn(jobs);
    while (started) pthread_join(threads[--started], NULL);
}

/* A streamed left-deep join pipeline can be partitioned after all of
 * its build sides are ready. Only the resident inputs and completed
 * lookup tables are borrowed. No callback emits a result until merge. */
typedef struct {
    execution x;
    workspace work;
    context *steps;
    const source *src;
    scan_filter filter;
    auk_status status;
} scan_job;

static void *scan_partition(void *arg) {
    scan_job *job = arg;
    job->status = r_scan(job->src, r_probe, job->steps, NULL, &job->filter);
    return NULL;
}

/* Worker maps retain insertion order. When their representatives are
 * globally ordered, only adjacent partitions can share a key. Move the
 * rows and copy contiguous totals without another hash table or sort. */
static bool ordered_parts(context *c, scan_job *jobs, unsigned n, unsigned depth, size_t groups) {
    workspace *w = c->x->work;
    row_store *out = &c->groups;
    group_map *m = &c->map;
    size_t stride = m->count * sizeof(total);
    if (!stride || groups < 256 || groups > r_available(w) / (stride + sizeof(*out->list))) return false;
    const record_row *prev = NULL;
    bool shared[R_WORKERS] = {0};
    for (unsigned i = 0; i < n; i++) {
        const row_store *part = &jobs[i].steps[depth - 1].groups;
        for (size_t j = 0; j < part->n; j++) {
            const record_row *row = part->list[j];
            if (prev) {
                int cmp = r_cmp_rows(out, prev, row);
                if (cmp > 0 || (!cmp && j)) return false;
                if (!j) shared[i] = !cmp;
            }
            prev = row;
        }
    }
    record_row **list = malloc(groups * sizeof(*list));
    total *state = malloc(groups * stride);
    if (!state || !list) {
        free(list);
        free(state);
        return false;
    }
    /* Complete every fallible merge before transferring any ownership. */
    size_t at = 0;
    for (unsigned i = 0; i < n; i++) {
        context *part = jobs[i].steps + depth - 1;
        if (!part->groups.n) continue;
        if (shared[i]) {
            for (unsigned j = 0; j < m->count; j++) {
                if (r_merge_total(state + (at - 1) * m->count + j, part->map.state + j,
                                  c->x->p->code + m->ids[j])) {
                    free(state);
                    free(list);
                    return false;
                }
            }
        }
        size_t count = part->groups.n - shared[i];
        memcpy(state + at * m->count, part->map.state + shared[i] * m->count, count * stride);
        at += count;
    }
    at = 0;
    for (unsigned i = 0; i < n; i++) {
        row_store *part = &jobs[i].steps[depth - 1].groups;
        for (size_t j = shared[i]; j < part->n; j++) {
            record_row *row = part->list[j];
            row->serial = at;
            list[at++] = row;
            part->work->used -= row->size;
        }
        part->n = shared[i];
    }
    out->list = list;
    out->capacity = groups;
    out->n = out->count = at;
    m->bytes = groups * stride;
    m->state = state;
    m->ordered = true;
    r_charge(w, m->bytes + groups * sizeof(*list));
    return true;
}

static auk_status merge_partition(context *c, const context *part, bool defer_sets) {
    const ins *code = c->x->p->code;
    if (!c->grouped) {
        if (c->out->top) {
            /* Sort each private heap first so ties keep the original
             * order within the partition as well as between partitions. */
            TRY(r_finish(part->out));
            for (size_t i = 0; i < part->out->n; i++) {
                cell row[R_WIDTH];
                for (int j = 0; j < part->out->width; j++)
                    row[j] = r_cell_at(part->out->list[i], j, part->out->types[j]);
                TRY(r_store_add(c->out, row));
            }
        } else {
            for (size_t i = 0; i < part->out->n; i++) TRY(r_store_copy(c->out, part->out->list[i]));
        }
        return AUK_OK;
    }
    if (!c->hashed) {
        for (int j = c->s->lo; j < c->s->hi; j++)
            if (r_agg_op(code[j].op)) TRY(r_merge_total(c->totals + j, part->totals + j, code + j));
        return AUK_OK;
    }
    const row_store *rows = &part->groups;
    for (size_t i = 0; i < rows->n; i++) {
        total *dst;
        TRY(r_group_merge_row(&c->map, &c->groups, rows->list[i], part->map.hashes[i], &dst));
        const total *src = part->map.state + i * part->map.count;
        if (part->map.size) part->map.hashes[i] = (uint64_t)(dst - c->map.state) / c->map.count;
        for (unsigned j = 0; j < part->map.count; j++) {
            const ins *agg = code + part->map.ids[j];
            if (!agg->val) TRY(r_merge_total(dst + j, src + j, agg));
        }
    }
    return defer_sets ? AUK_OK : r_merge_distinct(&c->map, c->x->work, &part->map);
}

bool r_simple_scalar(const execution *x, unsigned index) {
    const auk_program *p = x->p;
    const stage *s = p->steps + index;
    if (!s->left || s->left >= R_SOURCE || s->right || s->ngroup || s->having || s->distinct || s->limit ||
        s->norder || s->hidden || p->options[index].offset || !r_aggregate(p, s) ||
        r_find(x->catalog, p->refs[s->left - 1].name)->kind != R_STORED)
        return false;
    for (int i = s->lo; i < s->hi; i++) {
        const ins *n = p->code + i;
        if (n->op == OP_PARENT_AGG || (n->op >= OP_SCALAR && n->op <= OP_WINDOW) ||
            (r_agg_op(n->op) && (n->val || r_span(n->type))))
            return false;
    }
    return true;
}

/* A correlated aggregate over a chain can run inside a partition if
 * all dependencies use point probes and it cannot spawn a second scan. */
static unsigned point_depth(const execution *x, unsigned index) {
    const auk_program *p = x->p;
    const stage *s = p->steps + index;
    if (s->left < R_SOURCE || s->right >= R_SOURCE || s->ngroup || s->having || s->distinct || s->limit ||
        s->norder || s->hidden || p->options[index].offset || !r_aggregate(p, s))
        return 0;
    if (s->right) {
        const source *r = r_find(x->catalog, p->refs[s->right - 1].name);
        if (r->kind != R_STORED || r->rows > 128) return 0;
    }
    for (unsigned k = s->lo; k < s->hi; k++)
        if (p->code[k].op >= OP_SCALAR && p->code[k].op <= OP_WINDOW) return 0;
    const ins *test = p->code + s->filter;
    while (test->op == OP_AND) test = p->code + test->a;
    if (test->op != OP_EQ) return 0;
    const ins *a = p->code + test->a, *b = p->code + test->b;
    if (a->op == OP_OUTER) {
        const ins *tmp = a;
        a = b;
        b = tmp;
    }
    if (a->op != OP_FIELD || b->op != OP_OUTER || a->val >= r_fields(p, s->left)->count ||
        !range_integer(a->type) || !range_integer(b->type) || !r_indexed_chain(x, s->left, (int)a->val))
        return 0;
    unsigned depth = 1;
    while (s->left >= R_SOURCE) {
        s = p->steps + (s->left - R_SOURCE);
        depth++;
    }
    return depth;
}

bool r_parallel_scan(context *first, const scan_filter *f) {
    execution *x = first->x;
    unsigned n = x->catalog->workers;
    if (n < 2 || x->partition || !x->allow_indexes || !first->s->left || first->s->left >= R_SOURCE || f->seek)
        return false;
    const auk_program *p = x->p;
    const source *src = r_find(x->catalog, p->refs[first->s->left - 1].name);
    if (!src->parallel || (src->kind != R_STORED && src->kind != R_DUCKFILE) || src->rows < 65536) return false;
    if (n > src->rows / 32768) n = (unsigned)(src->rows / 32768);
    unsigned depth = 0, extra = 0;
    bool share[R_STAGES] = {0};
    context *last = first;
    for (;;) {
        const stage *s = last->s;
        if (last->outer || (s->right && !last->indexed) || last->pending.width) return false;
        ++depth;
        bool scan_node[R_NODES + 1] = {0};
        scan_node[s->filter] = scan_node[last->on->predicate] = true;
        for (unsigned k = 0; k < s->ngroup; k++) scan_node[last->opt->group[k]] = true;
        if (!last->grouped)
            for (unsigned k = 0; k < s->schema.count; k++) scan_node[s->values[k]] = true;
        for (int j = s->hi - 1; j >= s->lo; j--) {
            const ins *v = p->code + j;
            if (scan_node[j] || r_agg_op(v->op)) scan_node[v->a] = scan_node[v->b] = scan_node[v->c] = true;
        }
        for (int j = s->lo; j < s->hi; j++) {
            if (!scan_node[j] && !r_agg_op(p->code[j].op)) continue;
            const ins *v = p->code + j;
            if (v->op == OP_SCALAR && p->options[v->val].parent) {
                unsigned add = r_simple_scalar(x, (unsigned)v->val) ? 1 : point_depth(x, (unsigned)v->val);
                if (!add) return false;
                extra += add;
                continue;
            }
            if (v->op == OP_SCALAR || v->op == OP_IN) {
                const stage *sub = p->steps + v->val;
                if (p->options[v->val].parent || !sub->left || sub->left >= R_SOURCE || sub->right ||
                    r_find(x->catalog, p->refs[sub->left - 1].name)->kind != R_STORED)
                    return false;
                for (unsigned k = sub->lo; k < sub->hi; k++)
                    if (p->code[k].op >= OP_OUTER && p->code[k].op <= OP_WINDOW) return false;
                share[v->val] = true;
            }
            if (v->op == OP_OUTER ||
                (r_agg_op(v->op) && !r_mergeable(v, p->code) && !(last->hashed && v->op == OP_COUNT && v->val)))
                return false;
            if (v->op == OP_EXISTS) {
                if (!p->options[v->val].parent || !r_simple_exists(x->catalog, p, p->steps + v->val)) return false;
                extra++;
            }
        }
        if (!last->forward) break;
        if (last->forward != r_probe) return false;
        last = last->consumer;
    }
    if (last->s->ngroup && !last->hashed) return false;
    /* Private projections can be concatenated in partition order for
     * an independent membership set. No result escapes during a retry. */
    if (!last->grouped) {
        const stage *s = last->s;
        bool member = false;
        for (unsigned j = 1; j <= p->nodes; j++)
            if (p->code[j].op == OP_IN && p->code[j].val == s - p->steps) member = true;
        if (!s->filter || s->hidden || s->distinct) return false;
        if (!last->out->top && (!member || s->limit || last->opt->offset || s->norder || s->schema.count != 1))
            return false;
    }
    /* Finish independent resident inputs before publishing read-only
     * views to workers. A failed speculative input must remain lazy. */
    for (unsigned i = 0; i < p->stages; i++) {
        if (!share[i]) continue;
        auk_error *saved = x->error;
        x->error = NULL;
        auk_status rc = r_materialize(x, i, NULL);
        x->error = saved;
        if (rc) {
            r_clean(x->results + i);
            return false;
        }
        const row_store *input = x->results + i;
        if (range_integer(input->types[0])) r_index_rows(x->seeks + i, input, 0, true, src->rows);
        x->streamed = true;
    }
    workspace *w = x->work;
    size_t bytes = n * (sizeof(scan_job) + (depth + extra) * sizeof(context));
    if (bytes > r_available(w) / 2) return false;
    scan_job *jobs = calloc(n, sizeof(*jobs));
    context *steps = calloc(n * depth, sizeof(*steps));
    if (!jobs || !steps) {
        free(steps);
        free(jobs);
        return false;
    }
    w->used += bytes;
    size_t remaining = r_available(w);
    for (unsigned i = 0; i < n; i++) {
        scan_job *job = jobs + i;
        job->steps = steps + i * depth;
        job->src = src;
        job->work.max = remaining / (n + 1);
        job->x = (execution){.p = p,
                             .catalog = x->catalog,
                             .args = x->args,
                             .prune = true,
                             .allow_indexes = true,
                             .partition = true,
                             .work = &job->work};
        for (unsigned j = 0; j < p->stages; j++) {
            if (share[j]) {
                job->x.shared[j] = x->results + j;
                job->x.sets[j] = x->seeks + j;
            }
        }
        const context *orig = first;
        for (unsigned j = 0; j < depth; j++) {
            context *part = job->steps + j;
            *part = *orig;
            part->x = &job->x;
            part->groups.work = &job->work;
            part->match.target = part->fields + part->left;
            part->match.work = &job->work;
            part->match.stats = &job->work.stats;
            if (part->forward) part->consumer = part + 1;
            orig = orig->consumer;
        }
        /* The final union removes duplicates, including those within a
         * single partition. Stage small pairs in arrival order. */
        group_map *map = &job->steps[depth - 1].map;
        map->defer_distinct = last->hashed && map->count == 1 && p->code[map->ids[0]].val;
        if (!last->grouped) {
            context *end = job->steps + depth - 1;
            end->out = job->x.results + (last->s - p->steps);
            *end->out = *last->out;
            end->out->work = &job->work;
        }
        job->filter = *f;
        job->filter.from_row = (src->rows * i) / n;
        job->filter.until_row = (src->rows * (i + 1)) / n;
        job->filter.target = job->steps->fields;
        job->filter.work = &job->work;
        job->filter.stats = &job->work.stats;
        if (f->totals) job->filter.totals = job->steps->totals;
    }
    src->parallel(n, scan_partition, jobs, sizeof(*jobs));
    bool ok = true;
    size_t peak = w->used;
    for (unsigned i = 0; i < n; i++) {
        peak += jobs[i].work.peak;
        w->used += jobs[i].work.used;
        if (jobs[i].status) ok = false;
    }
    if (peak > w->peak) w->peak = peak;
    group_map empty = last->map;
    row_store initial = last->groups, output = *last->out;
    bool combined = false;
    if (ok && last->hashed && !initial.n && !empty.capacity) {
        size_t groups = 0, values = 0;
        for (unsigned i = 0; i < n; i++) {
            const context *part = jobs[i].steps + depth - 1;
            groups += part->groups.n;
            values += part->map.used;
        }
        combined = !values && ordered_parts(last, jobs, n, depth, groups);
        bool defer_sets = values >= 65536 && last->map.count == 1;
        if (!combined) r_group_reserve(&last->map, &last->groups, groups, defer_sets ? 0 : values);
        if (defer_sets) {
            const group_map *parts[R_WORKERS];
            size_t lengths[R_WORKERS];
            for (unsigned i = 0; i < n && ok; i++) {
                const context *part = jobs[i].steps + depth - 1;
                parts[i] = &part->map;
                lengths[i] = part->groups.n;
                ok = !merge_partition(last, part, true);
            }
            if (ok && !r_union_packed(&last->map, last->groups.n, w, parts, lengths, n, values, src->parallel)) {
                r_group_reserve(&last->map, &last->groups, 0, values);
                for (unsigned i = 0; i < n && ok; i++) ok = !r_merge_distinct(&last->map, w, parts[i]);
            }
            combined = true;
        }
    }
    for (unsigned i = 0; i < n; i++) {
        scan_job *job = jobs + i;
        context *result = job->steps + depth - 1;
        if (ok && !combined && merge_partition(last, result, false)) ok = false;
        w->used -= job->work.used;
        if (!result->grouped) r_clean(result->out);
        for (unsigned j = 0; j < depth; j++) r_release_held(job->steps + j);
        r_clean(&result->groups);
        r_group_drop(&result->map, &job->work);
        for (unsigned j = 0; j < p->stages; j++) {
            free(job->x.exists[j]);
            free(job->x.seeks[j].data);
        }
    }
    w->used -= bytes;
    if (ok) {
        for (unsigned i = 0; i < n; i++) {
            w->stats.scanned += jobs[i].work.stats.scanned;
            w->stats.skipped += jobs[i].work.stats.skipped;
        }
    } else {
        /* Replay serially for the usual error order and full workspace. */
        r_clean(&last->groups);
        r_group_drop(&last->map, w);
        if (!last->grouped) {
            r_clean(last->out);
            *last->out = output;
        }
        last->groups = initial;
        last->map = empty;
        r_reset_totals(last);
    }
    free(steps);
    free(jobs);
    return ok;
}
