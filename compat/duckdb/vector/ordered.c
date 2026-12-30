/* Parallel reduction over a sorted integer grouping column with a selective
 * HAVING predicate. Only whole runs can be discarded before the merge. */
#include "adapter.h"

typedef struct {
    __int128 sum;
    int64_t key, count;
} run_sum;

typedef struct {
    __int128 threshold, limit;
    const column_store *table;
    run_sum *rows;
    size_t first, end, capacity, used;
    int key, value, op;
    bool retry;
} run_job;

static bool retain(run_job *job, run_sum v, bool boundary) {
    if (!boundary) {
        if (v.sum <= -job->limit || v.sum >= job->limit)
            return false; /* serial evaluation supplies the range error */
        if (!v.count || !r_compare_int(job->op, v.sum, job->threshold)) return true;
    }
    if (job->used == job->capacity) return false;
    job->rows[job->used++] = v;
    return true;
}

static inline bool begin_run(run_job *job, run_sum *v, int64_t key, bool *started) {
    if (*started && v->key == key) return true;
    if (*started && !retain(job, *v, !job->used)) {
        job->retry = true;
        return false;
    }
    *v = (run_sum){.key = key};
    *started = true;
    return true;
}

static void *reduce_runs(void *state) {
    run_job *job = state;
    run_sum v = {0};
    bool started = false;
    size_t pos = 0;
    for (const dc_block *b = job->table->first; b && pos < job->end; b = b->next) {
        size_t base = pos;
        pos += b->count;
        if (base < job->first) continue;
        const dc_column *keys = b->columns + job->key;
        const dc_column *col = b->columns + job->value;
        /* A full block of signed 32-bit amounts fits in a signed 64-bit
         * partial. Add the partial to the wide total at each run boundary. */
        if (keys->narrow && col->narrow && !col->index.has_null) {
            const int32_t *k = keys->data, *values = col->data;
            size_t i = 0;
            while (i < b->count) {
                int32_t key = k[i];
                if (!begin_run(job, &v, key, &started)) return NULL;
                size_t first = i;
                int64_t sum = 0;
                do { sum += values[i++]; } while (i < b->count && k[i] == key);
                v.sum += sum;
                v.count += (int64_t)(i - first);
            }
            continue;
        }
        for (size_t i = 0; i < b->count; i++) {
            int64_t key = dc_number(keys, i);
            if (!begin_run(job, &v, key, &started)) return NULL;
            if (!col->index.has_null || present(col, i)) {
                v.sum += dc_number(col, i);
                v.count++;
            }
        }
    }
    if (started && !retain(job, v, true)) job->retry = true;
    return NULL;
}

static teal_status emit_run(const batch_query *q, unsigned id, run_sum row) {
    q->fields[q->step->groups[0]] = (cell){.as.i = row.key};
    q->totals[id] = (total){.count = row.count, .sum = row.sum};
    return q->project(q->context);
}

/* ordered_key() has already proved ascending order and non-NULL keys.
 * The sum of at most INT64_MAX signed 64-bit terms fits a signed 128-bit
 * accumulator. Bound storage by worker count and fall back before output. */
teal_status dc_run_sums(const batch_query *q, unsigned id, bool *handled) {
    const ins *code = q->program->code, *agg = code + id, *test = code + q->step->having;
    const column_store *table = q->left;
    if (agg->op != OP_SUM || agg->val || agg->b || test->op < OP_EQ || test->op > OP_GE || test->a != id ||
        table->n < 65536 || table->n > INT64_MAX)
        return TEAL_OK;
    const ins *arg = code + agg->a, *bound = code + test->b;
    if (arg->op != OP_FIELD || (!integral(arg->type) && arg->type.id != TEAL_DECIMAL) ||
        (!integral(bound->type) && bound->type.id != TEAL_DECIMAL) ||
        (bound->op != OP_LIT && bound->op != OP_PARAM))
        return TEAL_OK;
    cell x = bound->op == OP_PARAM ? q->args[bound->val] : (cell){.as.i = bound->val, .is_null = bound->missing};
    if (x.is_null || bound->type.scale > arg->type.scale) return TEAL_OK;
    __int128 threshold = (__int128)x.as.i * r_power(arg->type.scale - bound->type.scale);
    __int128 limit = agg->type.id == TEAL_DECIMAL   ? r_power(agg->type.precision)
                     : agg->type.id == TEAL_HUGEINT ? ((__int128)1 << 126)
                                                    : 0;
    if (!limit) return TEAL_OK;
    unsigned n = q->workers ? q->workers : 1;
    if (n > table->n / 32768) n = (unsigned)(table->n / 32768);
    size_t capacity = r_available(q->work) / (2 * n * sizeof(run_sum));
    if (capacity > 4096) capacity = 4096;
    if (capacity < 2) return TEAL_OK;
    size_t bytes = capacity * n * sizeof(run_sum);
    run_sum *rows = r_reserve(q->work, bytes);
    if (!rows) return TEAL_OK;
    run_job jobs[R_WORKERS];
    for (unsigned i = 0; i < n; i++) {
        jobs[i] = (run_job){.table = table,
                            .rows = rows + i * capacity,
                            .capacity = capacity,
                            .first = table->n * i / n,
                            .end = table->n * (i + 1) / n,
                            .key = q->step->groups[0],
                            .value = (int)arg->val,
                            .op = test->op,
                            .threshold = threshold,
                            .limit = limit};
    }
    dc_parallel(n, reduce_runs, jobs, sizeof(*jobs));
    for (unsigned j = 0; j < n; j++) {
        if (jobs[j].retry) {
            r_release(q->work, rows, bytes);
            return TEAL_OK;
        }
    }
    bool active = false;
    run_sum carry = {0};
    teal_status rc = TEAL_OK;
    for (unsigned j = 0; j < n && !rc; j++) {
        for (size_t i = 0; i < jobs[j].used; i++) {
            run_sum row = jobs[j].rows[i];
            if (active && carry.key == row.key) {
                carry.sum += row.sum;
                carry.count += row.count;
                continue;
            }
            if (active && (rc = emit_run(q, id, carry))) break;
            active = true;
            carry = row;
        }
    }
    if (active && !rc) rc = emit_run(q, id, carry);
    r_release(q->work, rows, bytes);
    *handled = true;
    return rc;
}
