/* Window arguments and sort keys arrive in batches. Permute row indices
 * only. Store each answer at the original row so a different OVER clause
 * can start again from stable input order without copying the table. */
#include "order.h"

typedef struct {
    dc_order *order;
    const window_spec *spec;
    const ins *node;
    size_t key;
    unsigned col;
    dtype arg;
    int64_t *output;
    uint8_t *missing;
    uint32_t *deque;
} pass;

static bool equivalent(const teal_program *p, const window_spec *a, const window_spec *b) {
    if (!a || a->keys != b->keys) return false;
    for (unsigned i = 0; i < a->keys; i++)
        if (a->flags[i] != b->flags[i] || !r_same_expr(p, a->roots[i], b->roots[i])) return false;
    return true;
}

static bool equal_keys(const pass *v, size_t a, size_t b, unsigned from, unsigned to) {
    const dc_order *o = v->order;
    size_t x = o->rows[a], y = o->rows[b];
    for (unsigned i = from; i < to; i++) {
        size_t j = v->key + i, at = j * o->capacity;
        if (o->nulls[at + x] != o->nulls[at + y]) return false;
        if (o->nulls[at + x]) continue;
        int64_t left = o->data[at + x], right = o->data[at + y];
        if (left != right &&
            (o->q->program->code[o->roots[j]].type.id != TEAL_DOUBLE || dc_real(left) != dc_real(right)))
            return false;
    }
    return true;
}

static int compare_value(const pass *v, int64_t a, int64_t b) {
    const dc_dictionary *dict = v->order->dict[v->col];
    if (dict) return r_compare(dc_text(dict, (uint32_t)a), dc_text(dict, (uint32_t)b), v->arg);
    if (v->arg.id == TEAL_DOUBLE) return (dc_real(a) > dc_real(b)) - (dc_real(a) < dc_real(b));
    return (a > b) - (a < b);
}

/* Both ends of every supported frame advance monotonically. The deque
 * stores positions of possible extrema, retaining the earlier equal value. */
static bool partition(pass *v, size_t first, size_t end) {
    dc_order *o = v->order;
    const window_spec *w = v->spec;
    unsigned fn = (unsigned)v->node->val;
    const uint32_t *row = o->rows;
    const int64_t *data = o->data + v->col * o->capacity;
    const uint8_t *nulls = o->nulls + v->col * o->capacity;
    bool real = v->arg.id == TEAL_DOUBLE;
    bool extrema = fn == OP_MIN || fn == OP_MAX;
    int64_t count = 0;
    __int128 sum = 0;
    double floating = 0;
    size_t left = first, right = first, head = 0, tail = 0, peer = first, rank = 0, dense = 0;
    for (size_t i = first; i < end; i++) {
        size_t dst = row[i];
        if (fn == OP_ROW_NUMBER) {
            v->output[dst] = (int64_t)(i - first + 1);
            continue;
        }
        if (fn == OP_LAG || fn == OP_LEAD) {
            if (fn == OP_LAG ? w->distance > i - first : w->distance >= end - i) {
                v->missing[dst] = 1;
            } else {
                size_t src = row[fn == OP_LAG ? i - w->distance : i + w->distance];
                v->missing[dst] = nulls[src];
                v->output[dst] = data[src];
            }
            continue;
        }
        if ((fn == OP_RANK || fn == OP_DENSE_RANK || w->frame == FRAME_PEERS) && i == peer) {
            rank = i - first + 1;
            dense++;
            do { peer++; } while (peer < end && equal_keys(v, i, peer, w->partition, w->keys));
        }
        if (fn == OP_RANK || fn == OP_DENSE_RANK) {
            v->output[dst] = (int64_t)(fn == OP_RANK ? rank : dense);
            continue;
        }
        size_t lo = first, hi = end;
        if (w->frame == FRAME_PEERS) hi = peer;
        else if (w->frame == FRAME_RUNNING) hi = i + 1;
        else if (w->frame == FRAME_BOUNDED) {
            if (i - first > w->preceding) lo = i - w->preceding;
            if (end - i - 1 > w->following) hi = i + w->following + 1;
        }
        while (left < lo) {
            size_t src = row[left++];
            if (nulls[src]) continue;
            count--;
            if (fn == OP_SUM || fn == OP_AVG) sum -= data[src];
        }
        while (head < tail && v->deque[head] < lo) head++;
        while (right < hi) {
            size_t pos = right++, src = row[pos];
            if (nulls[src]) continue;
            count++;
            if (extrema) {
                while (head < tail &&
                       compare_value(v, data[src], data[row[v->deque[tail - 1]]]) == (fn == OP_MIN ? -1 : 1))
                    tail--;
                v->deque[tail++] = (uint32_t)pos;
            } else if (fn != OP_COUNT) {
                if (real) floating += dc_real(data[src]);
                else sum += data[src];
            }
        }
        if (fn == OP_COUNT) v->output[dst] = count;
        else if (!count) v->missing[dst] = 1;
        else if (extrema) v->output[dst] = data[row[v->deque[head]]];
        else if (v->node->type.id == TEAL_DOUBLE) {
            double x = real ? floating : (double)sum / r_power(v->arg.scale);
            if (fn == OP_AVG) x /= count;
            if (!isfinite(x)) return false;
            v->output[dst] = dc_bits(x);
        } else if (v->node->type.id == TEAL_HUGEINT) {
            duckdb_hugeint x = dc_pack(sum);
            v->output[dst] = (int64_t)x.lower;
            o->upper[v->col][dst] = x.upper;
        } else {
            cell value;
            char scratch[R_SCRATCH];
            if (r_narrow(sum, v->node->type, &value, scratch)) return false;
            v->output[dst] = value.as.i;
        }
    }
    return true;
}

static bool run_pass(pass *v, const window_spec *previous) {
    dc_order *o = v->order;
    workspace *work = o->q->work;
    const teal_program *p = o->q->program;
    const window_spec *w = v->spec;
    if (!equivalent(p, previous, w)) {
        sort_key keys[R_KEYS];
        for (unsigned j = 0; j < w->keys; j++)
            keys[j] = (sort_key){(uint8_t)(v->key + j), w->flags[j] & 1, (w->flags[j] >> 1) & 1};
        for (size_t i = 0; i < o->count; i++) o->rows[i] = (uint32_t)i;
        if (!dc_permute(o, keys, w->keys, true)) return false;
    }
    unsigned fn = (unsigned)v->node->val;
    if (v->arg.id == TEAL_DOUBLE && w->frame == FRAME_BOUNDED && (fn == OP_AVG || fn == OP_SUM))
        return false; /* Subtraction would change floating-point evaluation order. */
    if (v->node->type.id == TEAL_HUGEINT) {
        o->upper[v->col] = r_reserve(work, (o->count + DC_LANES) * sizeof(int64_t));
        if (!o->upper[v->col]) return false;
    }
    if ((fn == OP_MIN || fn == OP_MAX) && !v->deque) {
        v->deque = r_reserve(work, o->count * sizeof(*v->deque));
        if (!v->deque) return false;
    }
    memset(v->missing, 0, o->count);
    for (size_t first = 0; first < o->count;) {
        size_t end = first + 1;
        while (end < o->count && equal_keys(v, first, end, 0, w->partition)) end++;
        if (!partition(v, first, end)) return false;
        first = end;
    }
    size_t at = v->col * o->capacity;
    memcpy(o->data + at, v->output, o->count * sizeof(int64_t));
    memcpy(o->nulls + at, v->missing, o->count);
    if (v->node->type.id != TEAL_TEXT) o->dict[v->col] = NULL;
    return true;
}

bool dc_windows(dc_order *o) {
    const stage *s = o->q->step;
    const teal_program *p = o->q->program;
    for (unsigned i = 0; i < s->norder; i++)
        if (p->code[o->roots[s->order[i].index]].type.id == TEAL_HUGEINT)
            return false; /* the radix keys are 64 bits */
    size_t bytes = o->count * (sizeof(int64_t) + 1);
    pass v = {.order = o, .key = s->schema.count + s->hidden};
    v.output = r_reserve(o->q->work, bytes);
    if (!v.output) return false;
    v.missing = (uint8_t *)(v.output + o->count);
    bool ok = true;
    for (v.col = 0; v.col < s->schema.count; v.col++) {
        const ins *node = p->code + s->values[v.col];
        if (node->op != OP_WINDOW) continue;
        const window_spec *previous = v.spec;
        v.node = node;
        v.spec = p->windows + node->length;
        v.arg = p->code[node->a].type;
        if (!run_pass(&v, previous)) {
            ok = false;
            break;
        }
        v.key += v.spec->keys;
    }
    r_release(o->q->work, v.deque, o->count * sizeof(*v.deque));
    r_release(o->q->work, v.output, bytes);
    if (!s->norder)
        for (size_t i = 0; i < o->count; i++) o->rows[i] = (uint32_t)i;
    return ok;
}
