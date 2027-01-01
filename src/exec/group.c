/* Hash reduction for streamed inputs. Keep one owned representative per
 * group in the normal row store. Its serial indexes the accumulators even
 * after the representatives have been sorted for final projection. */
#include "catalog.h"

static uint64_t hash_key(const row_store *s, const cell *row) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (int i = 0; i < s->keys; i++) {
        int j = s->key[i].index;
        dtype t = s->types[j];
        cell v = row[j];
        uint64_t bits;
        if (v.is_null) bits = UINT64_MAX;
        else if (r_span(t)) {
            size_t k = 0;
            for (; k + 8 <= v.length; k += 8) {
                uint64_t word;
                memcpy(&word, v.as.text + k, sizeof(word));
                h = (h ^ word) * UINT64_C(1099511628211);
            }
            bits = 0;
            if (k < v.length) memcpy(&bits, v.as.text + k, v.length - k);
            bits ^= (uint64_t)v.length << 48;
        } else bits = r_real(t) && v.as.real == 0 ? 0 : (uint64_t)v.as.i;
        h = (h ^ bits) * UINT64_C(1099511628211);
    }
    return auk_hash(h);
}

static bool same_key(const row_store *s, const cell *row, const record_row *stored) {
    for (int i = 0; i < s->keys; i++) {
        int j = s->key[i].index;
        dtype t = s->types[j];
        if (r_compare(row[j], r_cell_at(stored, j, t), t)) return false;
    }
    return true;
}

static void drop_states(group_map *m, workspace *w) {
    if (m->state) {
        w->used -= m->bytes;
        free(m->state);
        m->state = NULL;
    }
}

static auk_status resize_groups(group_map *m, row_store *s, size_t cap) {
    workspace *w = s->work;
    if (cap > UINT32_MAX / 2 + 1u) return AUK_RESOURCE_LIMIT;
    size_t stride = m->count * sizeof(total) + sizeof(uint64_t) + 2 * sizeof(uint32_t);
    if (cap > r_available(w) / stride) return AUK_RESOURCE_LIMIT;
    total *state = r_reserve(w, cap * stride);
    if (!state) return AUK_NO_MEMORY;
    if (m->count && m->state) memcpy(state, m->state, s->n * m->count * sizeof(total));
    uint64_t *hashes = (uint64_t *)(state + cap * m->count);
    if (s->n) memcpy(hashes, m->hashes, s->n * sizeof(*hashes));
    drop_states(m, w);
    m->state = state;
    m->hashes = hashes;
    m->slots = (uint32_t *)(hashes + cap);
    m->capacity = cap;
    m->bytes = cap * stride;
    size_t mask = 2 * cap - 1;
    for (size_t i = 0; i < s->n; i++) {
        size_t slot = m->hashes[i] & mask;
        while (m->slots[slot]) slot = (slot + 1) & mask;
        m->slots[slot] = (uint32_t)i + 1;
    }
    return AUK_OK;
}

static auk_status find_group(group_map *m, row_store *s, const cell *row, const record_row *encoded, uint64_t h,
                              total **dst) {
    if (!m->capacity) TRY(resize_groups(m, s, 16));
    size_t mask = 2 * m->capacity - 1, slot = h & mask;
    while (m->slots[slot]) {
        size_t id = m->slots[slot] - 1;
        if (m->hashes[id] == h &&
            (encoded ? !r_cmp_rows(s, encoded, s->list[id]) : same_key(s, row, s->list[id]))) {
            *dst = m->state + id * m->count;
            return AUK_OK;
        }
        slot = (slot + 1) & mask;
    }
    if (s->n == m->capacity) {
        TRY(resize_groups(m, s, m->capacity ? 2 * m->capacity : 16));
        mask = 2 * m->capacity - 1;
        slot = h & mask;
        while (m->slots[slot]) slot = (slot + 1) & mask;
    }
    TRY(encoded ? r_store_copy(s, encoded) : r_store_add(s, row));
    m->hashes[s->n - 1] = h;
    m->slots[slot] = (uint32_t)s->n;
    *dst = m->state + (s->n - 1) * m->count;
    return AUK_OK;
}

auk_status r_group_find(group_map *m, row_store *s, const cell *row, total **dst) {
    return find_group(m, s, row, NULL, hash_key(s, row), dst);
}

auk_status r_group_merge_row(group_map *m, row_store *s, const record_row *row, uint64_t hash, total **dst) {
    return find_group(m, s, NULL, row, hash, dst);
}

/* Only order-independent, fixed-width aggregate states may cross a
 * partition boundary. The sum of INT64_MAX 64-bit terms fits INT128. */
bool r_mergeable(const ins *n, const ins *code) {
    if (n->val) return false;
    if (n->op == OP_MIN || n->op == OP_MAX) return !r_span(n->type);
    if (n->op == OP_SUM || n->op == OP_AVG) {
        dtype arg = code[n->a].type;
        return !r_real(arg) && arg.id != AUK_HUGEINT && !r_wide_decimal(arg);
    }
    return n->op == OP_COUNT;
}

auk_status r_merge_total(total *dst, const total *part, const ins *n) {
    if (!part->count) return AUK_OK;
    if (dst->count > INT64_MAX - part->count) return AUK_OVERFLOW;
    if (n->op == OP_MIN || n->op == OP_MAX) {
        if (!dst->count || r_compare(part->best, dst->best, n->type) == (n->op == OP_MIN ? -1 : 1))
            dst->best = part->best;
    } else if (__builtin_add_overflow(dst->sum, part->sum, &dst->sum)) return AUK_OVERFLOW;
    dst->count += part->count;
    return AUK_OK;
}

/* A slot identifies one aggregate in one group. Use offsets, since a
 * growing group map can move the underlying totals. Zero means empty. */
typedef struct distinct_key {
    size_t owner;
    int64_t value;
} distinct_key;

static distinct_key *distinct_probe(distinct_key *table, size_t cap, size_t owner, int64_t v) {
    uint64_t hash = (uint64_t)v + UINT64_C(0x9e3779b97f4a7c15) * owner;
    size_t at = auk_hash(hash) & (cap - 1);
    while (table[at].owner && (table[at].owner != owner || table[at].value != v)) at = (at + 1) & (cap - 1);
    return table + at;
}

/* For small nonnegative domains, one word holds both the one-based
 * aggregate owner and its value. Zero is never a valid packed key.
 * A single out-of-domain item widens the whole set without loss. */
static uint32_t *packed_probe(uint32_t *table, size_t cap, uint32_t key) {
    uint32_t h = key * UINT32_C(0x9e3779b1);
    size_t at = (h ^ (h >> 16)) & (cap - 1);
    while (table[at] && table[at] != key) at = (at + 1) & (cap - 1);
    return table + at;
}

static distinct_key distinct_at(const group_map *m, size_t i) {
    if (!m->packed) return m->distinct[i];
    uint32_t key = m->packed[i];
    return (distinct_key){key >> 16, key & UINT16_MAX};
}

static void drop_distinct(group_map *m, workspace *w) {
    w->used -= m->size * (m->packed ? sizeof(uint32_t) : sizeof(distinct_key));
    free(m->packed);
    free(m->distinct);
    m->packed = NULL;
    m->distinct = NULL;
}

static auk_status resize_distinct(group_map *m, workspace *w, size_t cap, bool packed) {
    size_t stride = packed ? sizeof(uint32_t) : sizeof(distinct_key);
    if (cap < m->size || cap > r_available(w) / stride) return AUK_RESOURCE_LIMIT;
    void *table = r_reserve(w, cap * stride);
    if (!table) return AUK_NO_MEMORY;
    /* A long stream of duplicates should not grow a partition in
     * proportion to the input. Switch to local deduplication after
     * 1 MiB, or earlier if the next buffer needs much of the workspace. */
    bool defer = packed && m->defer_distinct && cap <= (1024 * 1024) / stride &&
                 cap <= r_available(w) / stride / 4;
    if (defer) {
        if (m->used) memcpy(table, m->packed, m->used * sizeof(uint32_t));
    } else {
        size_t length = m->defer_distinct ? m->used : m->size;
        for (size_t i = 0; i < length; i++) {
            distinct_key k = distinct_at(m, i);
            if (!k.owner) continue;
            if (packed) {
                uint32_t *slot = packed_probe(table, cap, m->packed[i]);
                if (!*slot) {
                    *slot = m->packed[i];
                    continue;
                }
            } else {
                distinct_key *slot = distinct_probe(table, cap, k.owner, k.value);
                if (!slot->owner) {
                    *slot = k;
                    continue;
                }
            }
            /* Staged duplicates coalesce both on widening and on growth. */
            m->used--;
            m->state[k.owner - 1].count--;
        }
    }
    drop_distinct(m, w);
    m->defer_distinct = defer;
    if (packed) m->packed = table;
    else m->distinct = table;
    m->size = cap;
    return AUK_OK;
}

/* A merge can size its first allocations from completed partitions.
 * Keep room for output, and allow normal growth when estimates overlap. */
void r_group_reserve(group_map *m, row_store *s, size_t groups, size_t values) {
    workspace *w = s->work;
    size_t spare = r_available(w) / 4;
    if (groups >= 256 && !m->capacity) {
        size_t cap = 256;
        while (cap < groups && cap < (UINT32_MAX >> 2)) cap *= 2;
        if (cap <= spare / (m->count * sizeof(total) + 16)) (void)resize_groups(m, s, cap);
    }
    if (values < 256 || m->size) return;
    size_t cap = 512;
    while (cap / 2 < values && cap <= spare / sizeof(distinct_key) / 2) cap *= 2;
    if (cap > spare / sizeof(distinct_key)) return;
    (void)resize_distinct(m, w, cap, true);
}

auk_status r_count_distinct(group_map *m, workspace *w, total *dst, int64_t value) {
    size_t owner = (size_t)(dst - m->state) + 1;
    bool small = !m->distinct && owner <= UINT16_MAX && (uint64_t)value <= UINT16_MAX;
    if (m->used == m->size / 2 || (m->packed && !small)) {
        size_t cap = m->size ? m->size : 64;
        if (m->used == cap / 2) cap *= 2;
        TRY(resize_distinct(m, w, cap, small));
    }
    if (m->packed) {
        uint32_t key = ((uint32_t)owner << 16) | (uint32_t)value;
        if (m->defer_distinct) {
            m->packed[m->used++] = key;
            dst->count++;
            return AUK_OK;
        }
        uint32_t *slot = packed_probe(m->packed, m->size, key);
        if (!*slot) {
            *slot = key;
            m->used++;
            dst->count++;
        }
        return AUK_OK;
    }
    distinct_key *slot = distinct_probe(m->distinct, m->size, owner, value);
    if (!slot->owner) {
        *slot = (distinct_key){owner, value};
        m->used++;
        dst->count++;
    }
    return AUK_OK;
}

/* The group merge has assigned final group numbers. Partition each
 * local set into contiguous slices by final group. Workers only write
 * their own offsets and values, even if the same pair occurs in every
 * partition. */
typedef struct {
    const group_map *part;
    size_t local, groups;
    uint32_t *offsets;
    uint16_t *values;
} union_job;

static void *group_values(void *state) {
    union_job *job = state;
    const group_map *part = job->part;
    uint32_t *offsets = job->offsets;
    /* The local count already gives each slice length. Groups that
     * had no non-null inputs have no value or mapping to read. */
    for (size_t i = 0; i < job->local; i++) {
        if (part->state[i].count) offsets[part->hashes[i]] += (uint32_t)part->state[i].count;
    }
    uint32_t end = 0;
    for (size_t i = 0; i < job->groups; i++) {
        end += offsets[i];
        offsets[i] = end;
    }
    offsets[job->groups] = end;
    size_t length = part->defer_distinct ? part->used : part->size;
    for (size_t i = 0; i < length; i++) {
        uint32_t key = part->packed[i];
        if (key) {
            size_t group = part->hashes[(key >> 16) - 1];
            job->values[--offsets[group]] = (uint16_t)key;
        }
    }
    return NULL;
}

typedef struct {
    const union_job *jobs;
    unsigned n;
    size_t begin, end;
    total *state;
    uint16_t *seen;
} count_job;
static void *count_union(void *ctx) {
    const count_job *p = ctx;
    uint16_t *seen = p->seen;
    /* Tag by one-based group number. There is no per-group clearing
     * and zero remains a valid distinct value. */
    for (size_t i = p->begin; i < p->end; i++) {
        uint16_t tag = (uint16_t)(i + 1);
        unsigned count = 0;
        for (unsigned j = 0; j < p->n; j++) {
            const union_job *job = p->jobs + j;
            for (size_t k = job->offsets[i]; k < job->offsets[i + 1]; k++) {
                uint16_t v = job->values[k];
                count += seen[v] != tag;
                seen[v] = tag;
            }
        }
        p->state[i].count = count;
    }
    return NULL;
}

bool r_union_packed(group_map *m, size_t groups, workspace *w, const group_map *const *parts,
                    const size_t *lengths, unsigned n, size_t values,
                    void (*parallel)(unsigned, void *(*)(void *), void *, size_t)) {
    if (!groups || groups > UINT16_MAX || m->count != 1 || values > UINT32_MAX / 4) return false;
    for (unsigned j = 0; j < n; j++)
        if (parts[j]->size && !parts[j]->packed) return false;
    size_t entries = n * (groups + 1);
    /* Split the final count by disjoint group ranges. Only large
     * reductions justify a private 16-bit tag table for each worker. */
    const size_t tags = UINT16_MAX + 1u;
    size_t bytes = entries * sizeof(uint32_t) + values * sizeof(uint16_t);
    unsigned workers =
        groups >= n * 256 && values >= n * 8192 && bytes + n * tags * sizeof(uint16_t) <= r_available(w) ? n : 1;
    bytes += workers * tags * sizeof(uint16_t);
    if (bytes > r_available(w)) return false;
    uint32_t *offsets = r_reserve(w, bytes);
    if (!offsets) return false;
    uint16_t *seen = (uint16_t *)(offsets + entries);
    uint16_t *dst = seen + workers * tags;
    union_job jobs[R_WORKERS];
    for (unsigned j = 0; j < n; j++) {
        jobs[j] = (union_job){parts[j], lengths[j], groups, offsets + j * (groups + 1), dst};
        dst += parts[j]->used;
    }
    parallel(n, group_values, jobs, sizeof(*jobs));
    count_job counts[R_WORKERS];
    for (unsigned j = 0; j < workers; j++)
        counts[j] =
            (count_job){jobs, n, groups * j / workers, groups * (j + 1) / workers, m->state, seen + j * tags};
    if (workers > 1) parallel(workers, count_union, counts, sizeof(*counts));
    else count_union(counts);
    w->used -= bytes;
    free(offsets);
    return true;
}

/* Merged partitions reuse their private hashes for the new group numbers.
 * Distinct sets must be unioned across partitions before projection. */
auk_status r_merge_distinct(group_map *m, workspace *w, const group_map *part) {
    for (size_t i = 0; i < part->size; i++) {
        distinct_key k = distinct_at(part, i);
        if (k.owner) {
            size_t offset = k.owner - 1;
            size_t id = part->hashes[offset / m->count];
            size_t owner = id * m->count + offset % m->count;
            total *dst = m->state + owner;
            TRY(r_count_distinct(m, w, dst, k.value));
        }
    }
    return AUK_OK;
}

void r_group_drop(group_map *m, workspace *w) {
    drop_states(m, w);
    drop_distinct(m, w);
    *m = (group_map){0};
}
