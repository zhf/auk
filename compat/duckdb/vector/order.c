/* Stable resident ordering. Column batches feed either an index sort or
 * a bounded max-heap. Never move a variable-width payload during a sort. */
#include "order.h"
#include "heap.h"

void dc_order_begin(dc_order *o, const batch_query *q) {
    const stage *s = q->step;
    *o = (dc_order){.q = q, .width = s->schema.count + s->hidden};
    o->keep = !q->limit ? 0 : q->limit > UINT64_MAX - q->skip ? UINT64_MAX : q->limit + q->skip;
    for (unsigned i = 0; i < s->schema.count; i++) o->roots[i] = s->values[i];
    for (unsigned i = 0; i < s->hidden; i++) o->roots[s->schema.count + i] = s->extra[i];
    for (unsigned i = 0; i < s->schema.count; i++) {
        const ins *node = q->program->code + s->values[i];
        if (node->op != OP_WINDOW) continue;
        const window_spec *w = q->program->windows + node->length;
        o->windows = true;
        o->keep = UINT64_MAX; /* LIMIT follows the last window. */
        for (unsigned j = 0; j < w->keys; j++) o->roots[o->width++] = w->roots[j];
    }
}

void dc_order_clear(dc_order *o) {
    r_release(o->q->work, o->data, o->bytes);
    if (o->windows)
        for (unsigned j = 0; j < o->q->step->schema.count; j++)
            r_release(o->q->work, o->upper[j], (o->count + DC_LANES) * sizeof(int64_t));
}

static bool reserve(dc_order *o, size_t need) {
    if (need <= o->capacity) return true;
    if (need > UINT32_MAX) return false;
    size_t cap = o->capacity ? o->capacity : DC_LANES;
    while (cap < need) cap *= 2;
    if (cap > o->keep) cap = (size_t)o->keep;
    /* At most 2^32 rows and TEAL_FIELDS + R_KEYS fixed-width vectors. */
    bool bounded = o->keep <= UINT32_MAX;
    size_t bytes = cap * (o->width * (sizeof(int64_t) + 1) + sizeof(uint32_t) + (bounded ? sizeof(uint64_t) : 0));
    int64_t *data = r_reserve(o->q->work, bytes);
    if (!data) return false;
    uint64_t *serial = (uint64_t *)(data + cap * o->width);
    uint32_t *rows = (uint32_t *)(serial + (bounded ? cap : 0));
    uint8_t *nulls = (uint8_t *)(rows + cap);
    if (o->count) {
        for (size_t j = 0; j < o->width; j++) {
            memcpy(data + j * cap, o->data + j * o->capacity, o->count * sizeof(int64_t));
            memcpy(nulls + j * cap, o->nulls + j * o->capacity, o->count);
        }
        memcpy(rows, o->rows, o->count * sizeof(uint32_t));
        if (bounded) memcpy(serial, o->serial, o->count * sizeof(uint64_t));
    }
    dc_order_clear(o);
    o->capacity = cap;
    o->bytes = bytes;
    o->data = data;
    o->serial = bounded ? serial : NULL;
    o->rows = rows;
    o->nulls = nulls;
    return true;
}

/* incoming == NULL compares two heap slots. An incoming row always loses
 * an exact tie, since every retained row arrived earlier. */
static bool earlier(const dc_order *o, dc_vector *const *incoming, size_t a, size_t b) {
    const stage *s = o->q->step;
    for (unsigned i = 0; i < s->norder; i++) {
        sort_key k = s->order[i];
        size_t j = k.index, base = j * o->capacity;
        const dc_vector *v = incoming ? incoming[o->roots[j]] : NULL;
        bool na = v ? v->nullable && v->nulls[a] : o->nulls[base + a];
        bool nb = o->nulls[base + b];
        if (na != nb) return na == k.first;
        if (na) continue;
        int64_t x = v ? v->data[a] : o->data[base + a], y = o->data[base + b];
        if (x == y) continue;
        int cmp;
        if (o->dict[j]) {
            cmp = r_compare(dc_text(o->dict[j], (uint32_t)x), dc_text(o->dict[j], (uint32_t)y), KIND(TEAL_TEXT));
        } else if (o->q->program->code[o->roots[j]].type.id == TEAL_DOUBLE) {
            double u = dc_real(x), w = dc_real(y);
            cmp = (u > w) - (u < w);
        } else cmp = x > y ? 1 : -1;
        if (cmp) return k.desc ? cmp > 0 : cmp < 0;
    }
    return !incoming && o->serial[a] < o->serial[b];
}

#define INDEX_BEFORE(o, a, b) earlier(o, NULL, a, b)
TEAL_HEAP(dc_order *, uint32_t, INDEX_BEFORE)
#undef INDEX_BEFORE

bool dc_order_append(dc_order *o, dc_vector *const *vectors, size_t n) {
    if (!o->keep) return true;
    if (n > UINT64_MAX - o->seen) return false;
    size_t take = n;
    if (take > o->keep - o->count) take = (size_t)(o->keep - o->count);
    if (!reserve(o, o->count + take)) return false;
    if (take) {
        for (size_t j = 0; j < o->width; j++) {
            const dc_vector *v = vectors[o->roots[j]];
            size_t at = j * o->capacity + o->count;
            o->dict[j] = v->dict;
            memcpy(o->data + at, v->data, take * sizeof(int64_t));
            if (v->nullable) memcpy(o->nulls + at, v->nulls, take);
        }
        for (size_t i = 0; i < take; i++) {
            size_t slot = o->count + i;
            o->rows[slot] = (uint32_t)slot;
            if (o->serial) o->serial[slot] = o->seen + i;
        }
        o->count += take;
        if (o->count == o->keep) heap_build(o, o->rows, o->count);
    }
    /* The heap threshold can only improve. Screen the first integer or
     * decimal key against one snapshot per vector before comparing ties
     * and secondary keys against the current root. */
    if (take == n) {
        o->seen += n;
        return true;
    }
    sort_key first = o->q->step->order[0];
    unsigned id = o->roots[first.index];
    const dc_vector *primary = vectors[id];
    size_t bound = first.index * o->capacity + o->rows[0];
    bool screen =
        !primary->dict && !primary->nullable && !o->nulls[bound] && o->q->program->code[id].type.id != TEAL_DOUBLE;
    int64_t cutoff = o->data[bound];
    for (size_t i = take; i < n; i++) {
        if (screen && (first.desc ? primary->data[i] < cutoff : primary->data[i] > cutoff)) continue;
        size_t slot = o->rows[0];
        if (!earlier(o, vectors, i, slot)) continue;
        for (size_t j = 0; j < o->width; j++) {
            const dc_vector *v = vectors[o->roots[j]];
            size_t at = j * o->capacity + slot;
            o->data[at] = v->data[i];
            o->nulls[at] = v->nullable && v->nulls[i];
        }
        o->serial[slot] = o->seen + i;
        heap_sift(o, o->rows, o->count, 0);
    }
    o->seen += n;
    return true;
}

typedef struct {
    cell text;
    uint32_t code;
} label;

static int compare_label(const void *a, const void *b) {
    return r_compare(((const label *)a)->text, ((const label *)b)->text, KIND(TEAL_TEXT));
}

/* Dictionary codes encode identity, not lexical order. Rank the vocabulary
 * once per sort column and do the subsequent passes on integer ranks. */
static bool rank_text(dc_order *o, size_t j, uint64_t *keys) {
    const dc_dictionary *d = o->dict[j];
    if (!d->count) return true; /* all NULL */
    size_t bytes = d->count * (sizeof(label) + sizeof(uint32_t));
    label *words = r_reserve(o->q->work, bytes);
    if (!words) return false;
    uint32_t *rank = (uint32_t *)(words + d->count);
    for (uint32_t i = 0; i < d->count; i++) words[i] = (label){dc_text(d, i + 1), i + 1};
    qsort(words, d->count, sizeof(label), compare_label);
    for (uint32_t i = 0; i < d->count; i++) rank[words[i].code - 1] = i;
    size_t at = j * o->capacity;
    for (size_t i = 0; i < o->count; i++) keys[i] = o->nulls[at + i] ? 0 : rank[o->data[at + i] - 1];
    r_release(o->q->work, words, bytes);
    return true;
}

static void prefix(size_t *counts, size_t n) {
    size_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        size_t c = counts[i];
        counts[i] = sum;
        sum += c;
    }
}

/* Least significant sort column first. Stable byte passes leave exact ties
 * in scan order. Normalize finite doubles (including signed zero), remove
 * the common range prefix and put NULLs on their requested side last. */
bool dc_permute(dc_order *o, const sort_key *order, unsigned width, bool identity) {
    if (o->count < 2 || !width) return true;
    size_t n = o->count;
    size_t bytes = n * (sizeof(uint64_t) + sizeof(uint32_t));
    workspace *w = o->q->work;
    uint64_t *keys = r_reserve(w, bytes);
    if (!keys) return false;
    uint32_t *rows = o->rows, *tmp = (uint32_t *)(keys + n);
    for (unsigned r = width; r; r--) {
        sort_key k = order[r - 1];
        size_t j = k.index, base = j * o->capacity;
        const uint8_t *nulls = o->nulls + base;
        bool text = o->dict[j] != NULL;
        bool real = o->q->program->code[o->roots[j]].type.id == TEAL_DOUBLE;
        if (text && !rank_text(o, j, keys)) {
            r_release(w, keys, bytes);
            return false;
        }
        uint64_t low = UINT64_MAX, high = 0;
        size_t missing = 0;
        bool ordered = true;
        for (size_t i = 0; i < n; i++) {
            if (nulls[i]) {
                missing++;
                continue;
            }
            int64_t raw = o->data[base + i];
            uint64_t x =
                text ? keys[i] : (uint64_t)(real ? encode_double(dc_real(raw)) : raw) ^ (UINT64_C(1) << 63);
            if (k.desc) x = ~x;
            keys[i] = x;
            if (x < low) low = x;
            if (x > high) high = x;
            if (i && x < keys[i - 1]) ordered = false;
        }
        if (missing == n) continue;
        if (identity && !missing && ordered && r == width) continue;
        if (high != low) {
            for (size_t i = 0; i < n; i++) keys[i] = nulls[i] ? 0 : keys[i] - low;
            for (unsigned shift = 0; shift < 64 && ((high - low) >> shift); shift += 8) {
                size_t counts[256] = {0};
                for (size_t i = 0; i < n; i++) counts[(keys[i] >> shift) & 255]++;
                prefix(counts, 256);
                for (size_t i = 0; i < n; i++) {
                    uint32_t id = rows[i];
                    tmp[counts[(keys[id] >> shift) & 255]++] = id;
                }
                uint32_t *swap = tmp;
                tmp = rows;
                rows = swap;
            }
        }
        if (missing) {
            size_t first = 0, second = k.first ? missing : n - missing;
            for (size_t i = 0; i < n; i++) {
                uint32_t id = rows[i];
                if (nulls[id] == k.first) tmp[first++] = id;
                else tmp[second++] = id;
            }
            uint32_t *swap = tmp;
            tmp = rows;
            rows = swap;
        }
    }
    if (rows != o->rows) memcpy(o->rows, rows, n * sizeof(*rows));
    r_release(w, keys, bytes);
    return true;
}

bool dc_order_finish(dc_order *o, dc_vector *const *vectors) {
    const batch_query *q = o->q;
    const stage *s = q->step;
    if (o->windows && o->count && !dc_windows(o)) return false;
    if (q->skip >= o->count) return true;
    if (o->count == o->keep) {
        heap_finish(o, o->rows, o->count, true);
    } else if (!dc_permute(o, s->order, s->norder, !o->windows)) return false;
    q->sink->budget = r_available(q->work);
    const dc_vector *values[TEAL_FIELDS];
    size_t end = o->count;
    if (q->limit < end - q->skip) end = (size_t)(q->skip + q->limit);
    for (size_t start = (size_t)q->skip; start < end; start += DC_LANES) {
        size_t n = end - start;
        if (n > DC_LANES) n = DC_LANES;
        for (unsigned j = 0; j < s->schema.count; j++) {
            dc_vector *v = vectors[o->roots[j]];
            size_t at = j * o->capacity;
            v->data = v->values;
            v->nullable = false;
            v->dict = o->dict[j];
            if (o->upper[j]) {
                v->upper = o->upper[j] + o->count;
                for (size_t i = 0; i < n; ++i) v->upper[i] = o->upper[j][o->rows[start + i]];
            }
            for (size_t i = 0; i < n; i++) {
                size_t row = o->rows[start + i];
                v->values[i] = o->data[at + row];
                v->nulls[i] = o->nulls[at + row];
                v->nullable |= v->nulls[i];
            }
            values[j] = v;
        }
        if (!dc_write_columns(q->sink, values, 0, n)) return false;
    }
    return true;
}
