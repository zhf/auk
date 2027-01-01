/* Fixed-width vectors over immutable resident columns. A speculative
 * failure discards the private result and retries the ordinary executor
 * to preserve SQL error order and diagnostics. */
#include "vector/batch.h"

static bool missing(const dc_vector *, size_t);

static distinct_slot *find_slot(distinct_slot *slots, size_t capacity, uint64_t owner, uint64_t block) {
    size_t i = (auk_hash((int64_t)owner) + auk_hash((int64_t)block)) & (capacity - 1);
    while (slots[i].bits && (slots[i].owner != owner || slots[i].block != block)) i = (i + 1) & (capacity - 1);
    return slots + i;
}

static bool distinct_grow(batch *b) {
    if (b->slot_capacity > SIZE_MAX / sizeof(distinct_slot) / 2) return false;
    size_t cap = b->slot_capacity ? 2 * b->slot_capacity : 64;
    distinct_slot *next = r_reserve(b->q->work, cap * sizeof(*next));
    if (!next) return false;
    for (size_t i = 0; i < b->slot_capacity; i++) {
        distinct_slot v = b->distinct[i];
        if (v.bits) *find_slot(next, cap, v.owner, v.block) = v;
    }
    r_release(b->q->work, b->distinct, b->slot_capacity * sizeof(*next));
    b->distinct = next;
    b->slot_capacity = cap;
    return true;
}

static bool collect_distinct(batch *b, unsigned j, const ins *n, const dc_vector *v, bool grouped) {
    bool real = b->q->program->code[n->a].type.id == AUK_DOUBLE;
    for (size_t i = 0; i < b->n; i++) {
        if (missing(v, i)) continue;
        size_t g = grouped ? b->ids[i] : 0;
        uint64_t owner = ((uint64_t)g << 16) | j;
        int64_t value = v->data[i];
        if (real && dc_real(value) == 0) value = 0; /* +0 and -0 group together */
        uint64_t block = (uint64_t)value >> 6;
        uint64_t bit = UINT64_C(1) << ((uint64_t)value & 63);
        if (!b->slot_capacity && !distinct_grow(b)) return false;
        distinct_slot *slot = find_slot(b->distinct, b->slot_capacity, owner, block);
        if (slot->bits & bit) continue;
        if (!slot->bits) {
            if (b->used_slots >= b->slot_capacity * 3 / 4) {
                if (!distinct_grow(b)) return false;
                slot = find_slot(b->distinct, b->slot_capacity, owner, block);
            }
            slot->owner = owner;
            slot->block = block;
            b->used_slots++;
        }
        slot->bits |= bit;
        total *t = b->map.states + g * b->nagg + j;
        if (t->count == INT64_MAX) return false;
        t->count++;
        if (n->op != OP_COUNT) t->sum += value;
    }
    return true;
}

static size_t bucket(const lookup *h, int64_t key) {
    if (!h->dense) return auk_hash(key) & (h->slots - 1);
    uint64_t offset = (uint64_t)key - h->base;
    return offset < h->slots ? (size_t)offset : h->slots;
}

static bool build_lookup(batch *b) {
    const column_store *right = b->q->right;
    if (!right) return true;
    if (right->n >= UINT32_MAX) return false;
    dc_guard guard;
    guard.root = 0;
    if (b->q->right_filter) {
        input_filter conditions = {b->q->program, NULL, b->q->args, b->q->right_filter, NULL};
        dc_prepare_guard(&guard, &conditions, 0, right);
        if (!guard.exact) return false;
    }
    unsigned k = b->q->step->rkey;
    bool text = dc_coded(right, k);
    auk_block range = {0};
    if (text) {
        /* Translate the build side once. Every probe then uses the left
         * table's codes, even for independently populated dictionaries. */
        index_key(&range, 0);
        index_key(&range, (int64_t)b->q->left->dict.count);
    }
    for (const dc_block *block = right->first; !text && block; block = block->next) {
        const auk_block *index = &block->columns[k].index;
        if (index->has_key) {
            index_key(&range, index->min);
            index_key(&range, index->max);
        }
    }
    lookup *h = &b->join;
    h->base = (uint64_t)range.min;
    uint64_t distance = (uint64_t)range.max - h->base;
    h->dense = distance <= right->n * 3;
    h->unique = h->dense;
    h->slots = 1;
    if (h->dense) h->slots = (size_t)distance + 1;
    else
        while (h->slots < right->n) h->slots *= 2;

    /* 64-bit host, bounded by the 32-bit chain indices above. Entry zero
     * represents the NULL-extended row of a left join. */
    h->bytes = (right->n + 1) * sizeof(entry) + h->slots * sizeof(uint32_t);
    h->entries = r_reserve(b->q->work, h->bytes);
    if (!h->entries) return false;
    h->heads = (uint32_t *)(h->entries + right->n + 1);
    uint32_t n = 0;
    for (const dc_block *block = right->first; block; block = block->next) {
        const dc_column *col = block->columns + k;
        for (size_t i = 0; i < block->count; i++) {
            if (col->index.has_null && !present(col, i)) continue;
            if (guard.root && !dc_accept(&guard, guard.root, right, block->columns, i)) continue;
            int64_t key;
            if (text) {
                uint32_t code = dc_code(col, i);
                key = dc_translate_word(&right->dict, &b->q->left->dict, code);
                if (!key) continue;
            } else {
                key = dc_number(col, i);
            }
            h->entries[++n] = (entry){block, key, (uint32_t)i, 0};
        }
    }
    /* Duplicate matches must follow input order for projections and
     * non-associative floating-point sums. */
    while (n) {
        entry *e = h->entries + n;
        size_t slot = bucket(h, e->key);
        e->next = h->heads[slot];
        if (e->next) h->unique = false;
        h->heads[slot] = n--;
    }
    b->scanned += right->n;
    return true;
}

static int compare_keys(const cell *a, const cell *b, unsigned width) {
    for (unsigned j = 0; j < width; ++j) {
        if (a[j].is_null != b[j].is_null) return a[j].is_null ? 1 : -1;
        if (a[j].as.i != b[j].as.i) return a[j].as.i < b[j].as.i ? -1 : 1;
    }
    return 0;
}

static size_t group_slot(const grouping *m, const cell *key) {
    size_t mask = 2 * m->capacity - 1;
    size_t h = 0;
    for (unsigned j = 0; j < m->width; j++)
        h = h * 1000003u + (key[j].is_null ? SIZE_MAX : auk_hash(key[j].as.i));
    size_t at = h & mask;
    while (m->slots[at]) {
        const cell *k = m->groups[m->slots[at] - 1].key;
        if (compare_keys(k, key, m->width) == 0) break;
        at = (at + 1) & mask;
    }
    return at;
}

/* For a small, proven non-null integer domain, address totals by key.
 * An occupancy word distinguishes an absent key from an all-NULL group.
 * The domain is shared by all workers, so merging needs no hashing. */
static void choose_domain(batch *b) {
    const batch_query *q = b->q;
    const stage *s = q->step;
    if (q->sink || q->right || (!b->dependent && s->ngroup != 1) || q->options->group[0] || !q->left->n) return;
    unsigned col = q->path ? q->path->slots[s->groups[0]] : s->groups[0];
    if (col >= R_DERIVED) return;
    const column_store *source = q->path ? q->path->tables[col / AUK_FIELDS]->store : q->left;
    col %= AUK_FIELDS;
    if (!integral(source->types[col])) return;
    auk_block bounds = {0};
    for (const dc_block *block = source->first; block; block = block->next) {
        const auk_block *idx = &block->columns[col].index;
        if (idx->has_null || !idx->has_key) return;
        index_key(&bounds, idx->min);
        index_key(&bounds, idx->max);
    }
    uint64_t span = (uint64_t)bounds.max - (uint64_t)bounds.min;
    size_t stride = b->nagg * sizeof(total) + sizeof(uint32_t);
    size_t budget = r_available(q->work) / (q->workers + 1);
    /* Very sparse survivors favor a growing map over clearing an
     * entire direct-address domain. An estimate is never a row limit. */
    size_t estimate = b->chain ? dc_estimated_rows(b->chain) : q->left->n;
    /* For functionally dependent keys, only the final merge uses a
     * large dense map. Partitions keep sparse groups above 64K keys. */
    if (span < (b->dependent ? 1048576u : 65536u) && span < q->left->n / 4 && span / 4 < estimate &&
        span < budget / stride / 2) {
        b->first_key = (uint64_t)bounds.min;
        b->domain = (size_t)span + 1;
    } else if (b->nagg && (!q->path || q->path->slots[s->groups[0]] < AUK_FIELDS) &&
               dc_sorted_blocks(q->left, (int)col))
        b->runs = true;
}

/* A selection preserves input order. Store just keys and contiguous
 * states for a sorted integer column, with no hash slots or row locators. */
static bool reserve_runs(batch *b, size_t cap) {
    grouping *m = &b->map;
    size_t stride = b->nagg * sizeof(total);
    workspace *w = b->q->work;
    if (cap >= UINT32_MAX || cap > r_available(w) / (stride + sizeof(cell))) return false;
    size_t bytes = cap * (stride + sizeof(cell));
    total *states = r_reserve(w, bytes);
    if (!states) return false;
    cell *keys = (cell *)(states + cap * b->nagg);
    if (m->count) {
        memcpy(keys, m->keys, m->count * sizeof(cell));
        memcpy(states, m->states, m->count * stride);
    }
    r_release(w, m->states, m->bytes);
    *m =
        (grouping){.states = states, .keys = keys, .count = m->count, .capacity = cap, .bytes = bytes, .width = 1};
    return true;
}

static bool grow(batch *b) {
    grouping *m = &b->map;
    if (b->runs) return reserve_runs(b, m->capacity ? 2 * m->capacity : 128);
    if (b->domain) {
        m->bytes = b->domain * (b->nagg * sizeof(total) + sizeof(uint32_t));
        m->states = r_reserve(b->q->work, m->bytes);
        if (!m->states) return false;
        m->slots = (uint32_t *)(m->states + b->domain * b->nagg);
        m->count = b->domain;
        m->width = 1;
        return true;
    }
    if (m->capacity >= UINT32_MAX / 2) return false;
    size_t cap = b->q->step->ngroup ? (m->capacity ? 2 * m->capacity : 64) : 1;
    size_t state = b->nagg * sizeof(total);
    unsigned width = b->dependent ? 1 : b->q->step->ngroup;
    size_t bytes = cap * (state + sizeof(group) + width * sizeof(cell) + 2 * sizeof(uint32_t));
    grouping next = {.capacity = cap, .count = m->count, .bytes = bytes};
    next.states = r_reserve(b->q->work, bytes);
    if (!next.states) return false;
    next.groups = (group *)(next.states + cap * b->nagg);
    next.keys = (cell *)(next.groups + cap);
    next.width = width;
    next.slots = (uint32_t *)(next.keys + cap * width);
    if (m->count) {
        memcpy(next.states, m->states, m->count * state);
        memcpy(next.groups, m->groups, m->count * sizeof(group));
        memcpy(next.keys, m->keys, m->count * width * sizeof(cell));
        for (size_t i = 0; i < m->count; i++) {
            next.groups[i].key = next.keys + i * width;
            next.slots[group_slot(&next, next.groups[i].key)] = (uint32_t)i + 1;
        }
    }
    r_release(b->q->work, m->states, m->bytes);
    *m = next;
    return true;
}

static uint32_t *positions(const batch *b) { return (uint32_t *)(b->vectors + b->nops); }

static void gather(const batch *b, dc_vector *v, unsigned column) {
    v->data = v->values;
    v->nullable = false;
    v->dict = dictionary(b->q, column);
    if (b->chain && column >= AUK_FIELDS) {
        dc_chain_gather(b->chain, positions(b), column, v, b->n);
        return;
    }
    if (column < (unsigned)b->q->left->width) {
        const dc_column *col = b->block->columns + column;
        const int64_t *data = col->data;
        if (!col->narrow && !v->dict && !b->q->right && !col->index.has_null &&
            b->rows[0] + b->n - 1 == b->rows[b->n - 1]) {
            v->data = data + b->rows[0];
            return;
        }
        v->nullable = col->index.has_null;
        if (col->narrow && !v->dict && !v->nullable) {
            const int32_t *small = col->data;
            for (size_t i = 0; i < b->n; i++) v->values[i] = small[b->rows[i]];
            return;
        }
        if (!col->narrow && !v->dict && !v->nullable) {
            for (size_t i = 0; i < b->n; i++) v->values[i] = data[b->rows[i]];
            return;
        }
        for (size_t i = 0; i < b->n; i++) {
            size_t row = b->rows[i];
            v->values[i] = v->dict ? dc_code(col, row) : dc_number(col, row);
            if (v->nullable) v->nulls[i] = !present(col, row);
        }
    } else {
        column -= b->q->left->width;
        /* Inner matches always have a build row. In a single non-null
         * block the column pointer is invariant, even for duplicate keys. */
        const dc_block *block = b->q->right->first;
        if (!b->q->step->outer && block && !block->next && !v->dict && !block->columns[column].index.has_null) {
            const dc_column *values = block->columns + column;
            for (size_t i = 0; i < b->n; i++)
                v->values[i] = dc_number(values, b->join.entries[b->matches[i]].offset);
            return;
        }
        for (size_t i = 0; i < b->n; i++) {
            const entry *e = b->join.entries + b->matches[i];
            const dc_column *col = e->block ? e->block->columns + column : NULL;
            bool missing = !col || (col->index.has_null && !present(col, e->offset));
            v->nullable |= missing;
            v->nulls[i] = missing;
            v->values[i] = missing ? 0 : v->dict ? dc_code(col, e->offset) : dc_number(col, e->offset);
        }
    }
}

static bool missing(const dc_vector *v, size_t i) { return v->nullable && v->nulls[i]; }

/* Compute each operation across the current selection. All child slots
 * precede their parent, including shared inputs to multiple aggregates. */
static bool evaluate(batch *b, unsigned id) {
    const batch_query *q = b->q;
    dc_vector *v = b->v[id];
    if (id > R_NODES) {
        unsigned col = q->step->groups[id - R_NODES - 1];
        gather(b, v, q->path ? q->path->slots[col] : col);
        return true;
    }
    const ins *n = q->program->code + id;
    if (n->op == OP_WINDOW) {
        /* Stage the argument in its eventual output column. */
        const dc_vector *arg = n->a ? b->v[n->a] : NULL;
        v->data = arg ? arg->data : v->values;
        v->dict = arg ? arg->dict : NULL;
        v->nullable = arg && arg->nullable;
        if (v->nullable) memcpy(v->nulls, arg->nulls, b->n);
        return true;
    }
    if (n->op == OP_FIELD) {
        gather(b, v, q->path ? q->path->field[id] : (unsigned)n->val);
        return true;
    }
    v->data = v->values;
    if (n->op == OP_PARAM || n->op == OP_LIT) {
        cell x = r_value(q->program, q->args, n);
        v->nullable = x.is_null;
        if (x.is_null) memset(v->nulls, 1, b->n);
        for (size_t i = 0; i < b->n; i++) v->values[i] = x.is_null ? 0 : x.as.i;
        return true;
    }
    const dc_vector *l = b->v[n->a], *r = n->b ? b->v[n->b] : NULL;
    v->nullable = l->nullable || (r && r->nullable);
    if (n->op == OP_YEAR) {
        auk_type type = (auk_type)q->program->code[n->a].type.id;
        for (size_t i = 0; i < b->n; i++) {
            v->nulls[i] = missing(l, i);
            v->values[i] = v->nulls[i] ? 0 : auk_calendar_year(type, l->data[i]);
        }
        return true;
    }
    if (n->op == OP_CAST && r_same(n->type, q->program->code[n->a].type)) {
        v->data = l->data;
        if (v->nullable) memcpy(v->nulls, l->nulls, b->n);
        return true;
    }
    if (n->type.id == AUK_DOUBLE || n->type.id == AUK_DECIMAL ||
        (n->op == OP_CAST && q->program->code[n->a].type.id == AUK_DECIMAL))
        return dc_arithmetic(q->program, n, l, r, v, b->n);
    /* Dispatch the common non-NULL operations once per vector. The checked
     * widening and missing-value path below handles the remaining cases. */
    if (!v->nullable && n->type.id == AUK_BIGINT) {
        switch (n->op) {
        case OP_PLUS:
            for (size_t i = 0; i < b->n; i++)
                if (__builtin_add_overflow(l->data[i], r->data[i], v->values + i)) return false;
            return true;
        case OP_MINUS:
            for (size_t i = 0; i < b->n; i++)
                if (__builtin_sub_overflow(l->data[i], r->data[i], v->values + i)) return false;
            return true;
        case OP_MUL:
            for (size_t i = 0; i < b->n; i++)
                if (__builtin_mul_overflow(l->data[i], r->data[i], v->values + i)) return false;
            return true;
        }
    }
    for (size_t i = 0; i < b->n; i++) {
        if (v->nullable) {
            v->nulls[i] = missing(l, i) || (r && missing(r, i));
            if (v->nulls[i]) continue;
        }
        int64_t a = l->data[i], y = r ? r->data[i] : 0, z;
        switch (n->op) {
        case OP_PLUS:
            if (__builtin_add_overflow(a, y, &z)) return false;
            break;
        case OP_MINUS:
            if (__builtin_sub_overflow(a, y, &z)) return false;
            break;
        case OP_NEG:
            if (__builtin_sub_overflow((int64_t)0, a, &z)) return false;
            break;
        case OP_MUL:
            if (__builtin_mul_overflow(a, y, &z)) return false;
            break;
        case OP_MOD:
            if (!y) return false;
            z = y == -1 ? 0 : a % y;
            break;
        case OP_CAST: z = a; break;
        default: return false;
        }
        if (n->type.id == AUK_INTEGER && (z < INT32_MIN || z > INT32_MAX)) return false;
        v->values[i] = z;
    }
    return true;
}

/* The common case is a hit. Only insertion needs a representative row
 * location and can invalidate an earlier bucket by growing the map. */
static bool add_group(batch *b, size_t slot, const cell *key, const dc_block *block, uint32_t left, uint32_t right,
                      uint32_t *id) {
    grouping *m = &b->map;
    if (m->count == m->capacity) {
        if (!grow(b)) return false;
        slot = group_slot(m, key);
    }
    uint32_t k = (uint32_t)m->count++;
    cell *copy = m->keys + (size_t)k * m->width;
    memcpy(copy, key, m->width * sizeof(cell));
    m->groups[k] = (group){copy, block, b->key_dicts, left, right, k, m->width};
    m->slots[slot] = k + 1;
    *id = k;
    return true;
}

static bool assign_groups(batch *b) {
    grouping *m = &b->map;
    if (b->runs) {
        const int64_t *values = b->v[b->key[0]]->data;
        for (size_t i = 0; i < b->n; i++) {
            if (!m->count || m->keys[m->count - 1].as.i != values[i]) {
                if (m->count == m->capacity && !grow(b)) return false;
                m->keys[m->count++] = (cell){.as.i = values[i]};
            }
            b->ids[i] = (uint32_t)m->count - 1;
        }
        return true;
    }
    if (b->domain) {
        const int64_t *values = b->v[b->key[0]]->data;
        for (size_t i = 0; i < b->n; i++) {
            uint32_t id = (uint32_t)((uint64_t)values[i] - b->first_key);
            m->slots[id] = 1;
            b->ids[i] = id;
        }
        return true;
    }
    if (m->width == 1 && !b->v[b->key[0]]->nullable) {
        const int64_t *values = b->v[b->key[0]]->data;
        for (size_t i = 0; i < b->n; i++) {
            size_t mask = 2 * m->capacity - 1;
            size_t slot = auk_hash(values[i]) & mask;
            while (m->slots[slot]) {
                const cell *v = m->groups[m->slots[slot] - 1].key;
                if (!v->is_null && v->as.i == values[i]) break;
                slot = (slot + 1) & mask;
            }
            if (m->slots[slot]) b->ids[i] = m->slots[slot] - 1;
            else {
                cell key = {.as.i = values[i]};
                if (!add_group(b, slot, &key, b->block, b->rows[i], b->matches[i], b->ids + i)) return false;
            }
        }
        return true;
    }
    if (m->width == 2 && !b->v[b->key[0]]->nullable && !b->v[b->key[1]]->nullable) {
        const int64_t *a = b->v[b->key[0]]->data, *d = b->v[b->key[1]]->data;
        for (size_t i = 0; i < b->n; i++) {
            size_t mask = 2 * m->capacity - 1;
            size_t slot = (auk_hash(a[i]) * 1000003u + auk_hash(d[i])) & mask;
            while (m->slots[slot]) {
                const cell *v = m->groups[m->slots[slot] - 1].key;
                if (!v[0].is_null && !v[1].is_null && v[0].as.i == a[i] && v[1].as.i == d[i]) break;
                slot = (slot + 1) & mask;
            }
            if (m->slots[slot]) b->ids[i] = m->slots[slot] - 1;
            else {
                cell pair[] = {{.as.i = a[i]}, {.as.i = d[i]}};
                if (!add_group(b, slot, pair, b->block, b->rows[i], b->matches[i], b->ids + i)) return false;
            }
        }
        return true;
    }
    cell key[R_KEYS];
    for (size_t i = 0; i < b->n; i++) {
        for (unsigned j = 0; j < m->width; j++) {
            const dc_vector *v = b->v[b->key[j]];
            key[j] = missing(v, i) ? (cell){.is_null = 1} : (cell){.as.i = v->data[i]};
        }
        size_t slot = group_slot(m, key);
        if (m->slots[slot]) b->ids[i] = m->slots[slot] - 1;
        else if (!add_group(b, slot, key, b->block, b->rows[i], b->matches[i], b->ids + i)) return false;
    }
    return true;
}

/* WHERE follows join expansion, including the single NULL-extended row.
 * Compact offsets before arithmetic, so rejected lanes cannot raise errors. */
static void select_rows(batch *b, const dc_condition *pred) {
    const ins *test = pred->test;
    unsigned column = (unsigned)b->q->program->code[test->a].val;
    size_t n = 0;
    /* A dictionary equality needs only the selected codes and validity.
     * Code zero also denotes an absent probe, so never match a NULL slot. */
    if (!b->q->right && (test->op == OP_EQ || test->op == OP_NE) && dc_coded(b->q->left, column)) {
        const dc_column *col = b->block->columns + column;
        if (!pred->bound.is_null) {
            for (size_t i = 0; i < b->n; i++) {
                uint16_t row = b->rows[i];
                bool same = dc_code(col, row) == pred->bound_code;
                b->rows[n] = row;
                n += (!col->index.has_null || present(col, row)) && same == (test->op == OP_EQ);
            }
        }
        b->n = n;
        return;
    }
    /* Without a join, the offsets alone identify each input row. Read
     * fixed-width comparisons in place, even after a sparse selection. */
    if (!b->q->right && test->op >= OP_EQ && test->op <= OP_GE && !dc_coded(b->q->left, column) &&
        !b->block->columns[column].index.has_null) {
        const dc_column *data = b->block->columns + column;
        int64_t y = pred->bound.as.i;
        if (!pred->bound.is_null) {
            for (size_t i = 0; i < b->n; i++) {
                uint16_t row = b->rows[i];
                int64_t x = dc_number(data, row);
                b->rows[n] = row;
                n += dc_compare_i64(test->op, x, y);
            }
        }
        b->n = n;
        return;
    }
    dc_vector *v = b->vectors + b->nops;
    gather(b, v, column);
    for (size_t i = 0; i < b->n; i++) {
        bool null_value = missing(v, i);
        bool take;
        if (test->op == OP_NULL || test->op == OP_NONNULL) {
            take = (test->op == OP_NULL) == null_value;
        } else {
            if (null_value || pred->bound.is_null) continue;
            int64_t x = v->data[i], y;
            if (v->dict) {
                if (test->op == OP_EQ || test->op == OP_NE) {
                    y = pred->bound_code;
                } else {
                    x = r_compare(dc_text(v->dict, (uint32_t)x), pred->bound, KIND(AUK_TEXT));
                    y = 0;
                }
            } else y = pred->bound.as.i;
            take = dc_compare_i64(test->op, x, y);
        }
        if (take) {
            b->rows[n] = b->rows[i];
            b->matches[n++] = b->matches[i];
        }
    }
    b->n = n;
}

static bool project(batch *b) {
    const stage *s = b->q->step;
    const dc_vector *values[AUK_FIELDS];
    for (unsigned j = 0; j < s->schema.count; ++j) values[j] = b->v[s->values[j]];
    size_t first = b->offset < b->n ? (size_t)b->offset : b->n;
    b->offset -= first;
    size_t count = b->n - first;
    b->remaining -= count;
    b->n = 0;
    return !count || dc_write_columns(b->q->sink, values, first, count);
}

static bool reduce_real(batch *b, total *base, const dc_vector *v, unsigned op, bool grouped) {
    if (!grouped && !v->nullable && (op == OP_SUM || op == OP_AVG)) {
        if (base->count > INT64_MAX - (int64_t)b->n) return false;
        /* Start with the previous accumulator, preserving row order across batches. */
        double sum = base->real;
        for (size_t i = 0; i < b->n; i++) sum += dc_real(v->data[i]);
        base->real = sum;
        base->count += (int64_t)b->n;
        return true;
    }
    for (size_t i = 0; i < b->n; i++) {
        if (missing(v, i)) continue;
        total *t = grouped ? base + (size_t)b->ids[i] * b->nagg : base;
        if (t->count == INT64_MAX) return false;
        double x = dc_real(v->data[i]);
        if (op == OP_SUM || op == OP_AVG) t->real += x;
        else if (!t->count || (op == OP_MIN ? x < t->best.as.real : x > t->best.as.real)) t->best.as.real = x;
        t->count++;
    }
    return true;
}

static bool flush(batch *b) {
    for (unsigned j = b->prefix; j < b->ntests && b->n; j++) {
        const dc_condition *a = b->tests + j;
        if (!b->q->right && j + 1 < b->ntests && a->test->op == OP_GE && a[1].test->op == OP_LT &&
            !a->bound.is_null && !a[1].bound.is_null) {
            const ins *code = b->q->program->code;
            int col = (int)code[a->test->a].val;
            const dc_column *column = b->block->columns + col;
            if (code[a[1].test->a].val == col && !column->index.has_null && !dc_coded(b->q->left, col)) {
                uint64_t low = (uint64_t)a->bound.as.i;
                uint64_t width = range_width(a->bound.as.i, a[1].bound.as.i);
                size_t count = 0;
                for (size_t i = 0; i < b->n; i++) {
                    uint16_t row = b->rows[i];
                    b->rows[count] = row;
                    count += (uint64_t)dc_number(column, row) - low < width;
                }
                b->n = count;
                ++j;
                continue;
            }
        }
        select_rows(b, a);
    }
    /* Offset rows are evaluated, but expressions after LIMIT are not. */
    if (b->q->sink && !b->order && b->n > b->offset && b->n - b->offset > b->remaining)
        b->n = (size_t)b->offset + (size_t)b->remaining;
    if (!b->n) return true;
    for (unsigned j = 0; j < b->nops; j++)
        if (!evaluate(b, b->ops[j])) return false;
    if (b->order) {
        bool ok = dc_order_append(b->order, b->v, b->n);
        b->n = 0;
        return ok;
    }
    if (b->q->sink) return project(b);
    bool grouped = b->q->step->ngroup != 0;
    if (grouped && !assign_groups(b)) return false;
    for (unsigned j = 0; j < b->nagg; j++) {
        const ins *n = b->q->program->code + b->aggregates[j];
        const dc_vector *v = n->a ? b->v[n->a] : NULL;
        total *base = b->map.states + j;
        if (n->val && n->op != OP_MIN && n->op != OP_MAX) {
            if (!collect_distinct(b, j, n, v, grouped)) return false;
            continue;
        }
        if (n->op != OP_COUNT && b->q->program->code[n->a].type.id == AUK_DOUBLE) {
            if (!reduce_real(b, base, v, n->op, grouped)) return false;
            continue;
        }
        if (grouped && v && !v->nullable && (n->op == OP_SUM || n->op == OP_AVG)) {
            for (size_t i = 0; i < b->n; i++) {
                total *t = base + (size_t)b->ids[i] * b->nagg;
                if (t->count == INT64_MAX) return false;
                t->sum += v->data[i];
                t->count++;
            }
            continue;
        }
        if (!grouped && (!v || !v->nullable) && (n->op == OP_SUM || n->op == OP_AVG || n->op == OP_COUNT)) {
            if (base->count > INT64_MAX - (int64_t)b->n) return false;
            base->count += (int64_t)b->n;
            if (n->op != OP_COUNT) {
                __int128 sum = 0;
                for (size_t i = 0; i < b->n; i++) sum += v->data[i];
                base->sum += sum;
            }
            continue;
        }
        for (size_t i = 0; i < b->n; ++i) {
            if (v && missing(v, i)) continue;
            total *t = grouped ? base + (size_t)b->ids[i] * b->nagg : base;
            if (t->count == INT64_MAX) return false;
            if (n->op == OP_SUM || n->op == OP_AVG) {
                /* At most INT64_MAX signed 64-bit terms fit a signed 128-bit sum. */
                t->sum += v->data[i];
            } else if (n->op != OP_COUNT && v->dict) {
                cell x = dc_text(v->dict, (uint32_t)v->data[i]);
                if (!t->count || r_compare(x, t->best, KIND(AUK_TEXT)) == (n->op == OP_MIN ? -1 : 1)) t->best = x;
            } else if (n->op != OP_COUNT) {
                int64_t x = v->data[i];
                if (!t->count || (n->op == OP_MIN ? x < t->best.as.i : x > t->best.as.i)) t->best.as.i = x;
            }
            t->count++;
        }
    }
    b->n = 0;
    return true;
}

/* Probe a block of left keys, then expand matches into bounded output
 * batches. A chain can cross batch boundaries or contain duplicate keys. */
static bool probe(batch *b, const uint16_t *rows, size_t count) {
    const lookup *h = &b->join;
    const dc_column *col = b->block->columns + b->q->step->lkey;
    bool text = dc_coded(b->q->left, b->q->step->lkey);
    /* With at most one match per key, a whole batch fits in the output
     * selection. Compact inner matches without a second pass over chains. */
    if (h->unique) {
        size_t n = 0;
        bool outer = b->q->step->outer;
        /* Check the entire block once before probing a dense directory. */
        const auk_block *range = &col->index;
        if (!text && !range->has_null && range->has_key && (uint64_t)range->min - h->base < h->slots &&
            (uint64_t)range->max - h->base < h->slots) {
            for (size_t i = 0; i < count; ++i) {
                uint32_t id = h->heads[(uint64_t)dc_number(col, rows[i]) - h->base];
                b->rows[n] = rows[i];
                b->matches[n] = id;
                n += outer || id != 0;
            }
            b->n = n;
            return flush(b);
        }
        for (size_t i = 0; i < count; i++) {
            size_t k = rows[i];
            int64_t key = text ? dc_code(col, k) : dc_number(col, k);
            uint64_t slot = (uint64_t)key - h->base;
            uint32_t id = slot < h->slots && (!col->index.has_null || present(col, k)) ? h->heads[slot] : 0;
            b->rows[n] = rows[i];
            b->matches[n] = id;
            n += outer || id != 0;
        }
        b->n = n;
        return flush(b);
    }
    int64_t keys[LANES];
    uint32_t heads[LANES];
    for (size_t i = 0; i < count; i++) {
        size_t k = rows[i];
        keys[i] = text ? dc_code(col, k) : dc_number(col, k);
        size_t slot = bucket(h, keys[i]);
        heads[i] = slot < h->slots && (!col->index.has_null || present(col, k)) ? h->heads[slot] : 0;
    }
    for (size_t i = 0; i < count; i++) {
        bool found = false;
        for (uint32_t id = heads[i]; id; id = h->entries[id].next) {
            if (h->entries[id].key != keys[i]) continue;
            found = true;
            b->rows[b->n] = rows[i];
            b->matches[b->n++] = id;
            if (b->n == LANES && !flush(b)) return false;
        }
        if (b->q->step->outer && !found) {
            b->rows[b->n] = rows[i];
            b->matches[b->n++] = 0;
            if (b->n == LANES && !flush(b)) return false;
        }
    }
    return true;
}

/* Folded and ordinary blocks contribute to the same wide states.
 * The representative supplies original dictionary codes, independent
 * of this block's local minimum and stride. */
static bool merge_fold(batch *b, const dc_partials *part, unsigned slots) {
    grouping *m = &b->map;
    const dc_fold *f = b->fold;
    for (unsigned k = 0; k < slots; k++) {
        const int64_t *values = part->groups[k].lanes;
        if (!values[0]) continue;
        uint16_t row = part->row[k];
        cell key[2];
        for (unsigned j = 0; j < m->width; j++) {
            const dc_column *col = b->block->columns + b->q->step->groups[j];
            key[j] = (cell){.as.i = f->coded[j] ? dc_code(col, row) : dc_number(col, row)};
        }
        uint32_t id;
        if (b->domain) {
            id = (uint32_t)((uint64_t)key[0].as.i - b->first_key);
            m->slots[id] = 1;
        } else {
            size_t slot = group_slot(m, key);
            if (m->slots[slot]) id = m->slots[slot] - 1;
            else if (!add_group(b, slot, key, b->block, row, 0, &id)) return false;
        }
        total *state = m->states + (size_t)id * b->nagg;
        for (unsigned j = 0; j < b->nagg; j++) {
            state[j].count += values[0];
            if (f->slot[j]) state[j].sum += values[f->slot[j]];
        }
    }
    return true;
}

/* Claim immutable blocks only for reductions that can be merged in
 * any order. Publication and lifetime are covered by worker start/join. */
typedef _Atomic(const dc_block *) block_cursor;
static const dc_block *claim_block(block_cursor *cursor) {
    const dc_block *b = atomic_load_explicit(cursor, memory_order_relaxed);
    while (b && !atomic_compare_exchange_weak_explicit(cursor, &b, b->next, memory_order_relaxed,
                                                       memory_order_relaxed)) {}
    return b;
}

static bool scan_blocks(batch *b, size_t from, size_t until, dc_partials *part, block_cursor *cursor) {
    const batch_query *q = b->q;
    const scan_filter *f = q->filter;
    uint64_t width = range_width(f->low, f->high);
    uint64_t low = (uint64_t)f->low;
    int range = f->key;
    if (range < 0 && !q->right && b->ntests >= 2) {
        const dc_condition *lo = b->tests, *hi = lo + 1;
        const ins *code = q->program->code;
        unsigned col = (unsigned)code[lo->test->a].val;
        if (lo->test->op == OP_GE && hi->test->op == OP_LT && !lo->bound.is_null && !hi->bound.is_null &&
            code[hi->test->a].val == col && !dc_coded(q->left, col)) {
            range = (int)col;
            low = (uint64_t)lo->bound.as.i;
            width = range_width(lo->bound.as.i, hi->bound.as.i);
            b->prefix = 2;
        }
    }
    size_t base = 0;
    for (b->block = cursor ? claim_block(cursor) : q->left->first; b->block;
         b->block = cursor ? claim_block(cursor) : b->block->next) {
        const dc_block *block = b->block;
        if (!cursor) {
            size_t pos = base;
            base += block->count;
            if (pos >= until) break;
            if (pos < from) continue;
        }
        size_t start = 0, end = block->count;
        const dc_column *keys = NULL;
        bool filter = range >= 0;
        if (filter) {
            const dc_column *col = block->columns + range;
            if (!b->prefix && outside_range(&col->index, f->low, f->high)) {
                b->skipped++;
                continue;
            }
            keys = col;
            if (!b->prefix && !col->index.has_null && col->index.ordered) {
                start = dc_lower(keys, 0, end, f->low);
                end = dc_lower(keys, start, end, f->high);
                filter = false;
            }
        }
        b->scanned += block->count;
        if (part) {
            unsigned slots = dc_fold_block(b->fold, q, block, b->v, part);
            if (slots) {
                if (!merge_fold(b, part, slots)) return false;
                continue;
            }
        }
        while (start < end) {
            if (q->sink && !b->order && !b->remaining && !b->offset) return true;
            if (b->chain) {
                b->n = dc_select_chain(b->chain, block, &start, b->rows, positions(b));
                if (b->n == SIZE_MAX || !flush(b)) return false;
                continue;
            }
            uint16_t selected[LANES];
            uint16_t *rows = q->right ? selected : b->rows;
            size_t count = 0;
            if (!filter) {
                /* The block or ordered slice is already selected. */
                count = end - start < LANES ? end - start : LANES;
                for (size_t i = 0; i < count; ++i) rows[i] = (uint16_t)(start + i);
                start += count;
            } else if (keys->narrow && !keys->index.has_null) {
                count = dc_range_rows(keys->data, &start, end, low, width, rows);
            } else {
                while (count < LANES && start < end) {
                    start = dc_next(keys, start, end, low, width);
                    if (start == end) break;
                    rows[count++] = (uint16_t)start++;
                }
            }
            if (q->right) {
                if (!probe(b, rows, count)) return false;
            } else {
                b->n = count;
                if (!flush(b)) return false;
            }
        }
        if (!flush(b)) return false;
    }
    return true;
}

static bool scan(batch *b, size_t from, size_t until, block_cursor *cursor) {
    workspace *w = b->q->work;
    dc_partials *part = b->fold && sizeof(*part) <= r_available(w) / 4 ? r_reserve(w, sizeof(*part)) : NULL;
    bool ok = scan_blocks(b, from, until, part, cursor);
    r_release(w, part, sizeof(*part));
    return ok;
}

typedef struct {
    batch state;
    batch_query query;
    workspace work;
    size_t first, end;
    block_cursor *cursor;
    bool ok;
} batch_job;

static void *scan_batch(void *ctx) {
    batch_job *part = ctx;
    batch *b = &part->state;
    if (b->vector_bytes) {
        b->vectors = r_reserve(&part->work, b->vector_bytes);
        if (!b->vectors) return NULL;
        for (unsigned i = 0; i < b->nops; i++) b->v[b->ops[i]] = b->vectors + i;
        for (unsigned i = b->q->step->lo; i < b->q->step->hi; i++)
            if (b->reuse[i]) b->v[i] = b->v[b->reuse[i]];
    }
    part->ok = grow(b) && scan(b, part->first, part->end, part->cursor);
    return NULL;
}

static bool merge_batch(batch *dst, const batch *part) {
    const ins *code = dst->q->program->code;
    if (dst->runs) {
        grouping *m = &dst->map;
        if (!part->map.count) return true;
        size_t start = m->count && m->keys[m->count - 1].as.i == part->map.keys[0].as.i;
        if (start) {
            for (unsigned j = 0; j < dst->nagg; j++) {
                if (r_merge_total(m->states + (m->count - 1) * dst->nagg + j, part->map.states + j,
                                  code + dst->aggregates[j]))
                    return false;
            }
        }
        size_t count = part->map.count - start;
        memcpy(m->keys + m->count, part->map.keys + start, count * sizeof(cell));
        memcpy(m->states + m->count * dst->nagg, part->map.states + start * dst->nagg,
               count * dst->nagg * sizeof(total));
        m->count += count;
        return true;
    }
    for (size_t i = 0; i < (part->map.width ? part->map.count : 1); i++) {
        uint32_t id = 0;
        if (dst->domain) {
            if (part->domain) {
                if (!part->map.slots[i]) continue;
                id = (uint32_t)i;
            } else {
                uint64_t key = (uint64_t)part->map.keys[i].as.i;
                id = (uint32_t)(key - dst->first_key);
            }
            dst->map.slots[id] = 1;
        } else if (part->map.width) {
            const group *g = part->map.groups + i;
            size_t slot = group_slot(&dst->map, g->key);
            if (dst->map.slots[slot]) id = dst->map.slots[slot] - 1;
            else if (!add_group(dst, slot, g->key, g->block, g->left, g->right, &id)) return false;
        }
        for (unsigned j = 0; j < dst->nagg; j++) {
            if (r_merge_total(dst->map.states + (size_t)id * dst->nagg + j, part->map.states + i * part->nagg + j,
                              code + dst->aggregates[j]))
                return false;
        }
    }
    return true;
}

/* Plan and build the lookup once. Only offsets, vectors and reductions
 * are private to the worker. The caller alone projects completed groups. */
static bool scan_all(batch *b) {
    const batch_query *q = b->q;
    size_t rows = q->left->n;
    unsigned n = q->workers;
    if (n < 2 || rows < 65536 || q->sink || q->filter->key >= 0) return scan(b, 0, rows, NULL);
    for (unsigned j = 0; j < b->nagg; j++)
        if (!r_mergeable(q->program->code + b->aggregates[j], q->program->code)) return scan(b, 0, rows, NULL);
    if (n > rows / 32768) n = (unsigned)(rows / 32768);
    workspace *w = q->work;
    batch_job *jobs = r_reserve(w, n * sizeof(*jobs));
    if (!jobs) return scan(b, 0, rows, NULL);
    block_cursor cursor;
    atomic_init(&cursor, q->left->first);
    bool dynamic = !b->runs;
    for (unsigned j = 0; j < b->nagg; ++j)
        if (r_real(q->program->code[b->aggregates[j]].type)) dynamic = false;
    for (unsigned i = 0; i < n; i++) {
        batch_job *job = jobs + i;
        if (dynamic) job->cursor = &cursor;
        job->work.max = r_available(w) / (n + 1);
        job->query = *q;
        job->query.work = &job->work;
        job->state = *b;
        job->state.q = &job->query;
        job->state.vectors = NULL;
        job->state.map = (grouping){0};
        /* Large dimension domains often have few matches per partition.
         * Only the final merge needs a direct slot for every possible key. */
        if (b->domain > 65536) job->state.domain = 0;
        job->state.scanned = job->state.skipped = 0;
        job->first = rows * i / n;
        job->end = rows * (i + 1) / n;
    }
    dc_parallel(n, scan_batch, jobs, sizeof(*jobs));
    bool ok = true;
    size_t peak = w->used;
    for (unsigned i = 0; i < n; i++) {
        peak += jobs[i].work.peak;
        w->used += jobs[i].work.used;
        ok &= jobs[i].ok;
    }
    if (w->peak < peak) w->peak = peak;
    uint64_t scanned = 0, skipped = 0;
    if (ok && b->runs) {
        size_t count = 0;
        for (unsigned i = 0; i < n; i++) count += jobs[i].state.map.count;
        if (count > b->map.capacity) ok = reserve_runs(b, count);
    }
    for (unsigned i = 0; i < n; i++) {
        batch *part = &jobs[i].state;
        if (ok) ok = merge_batch(b, part);
        scanned += part->scanned;
        skipped += part->skipped;
        w->used -= jobs[i].work.used;
        free(part->map.states);
        free(part->vectors);
    }
    r_release(w, jobs, n * sizeof(*jobs));
    if (!ok) {
        r_release(w, b->map.states, b->map.bytes);
        b->map = (grouping){0};
        return grow(b) && scan(b, 0, rows, NULL);
    }
    b->scanned += scanned;
    b->skipped += skipped;
    return true;
}

static int compare_groups(const void *a, const void *b) {
    const group *x = a, *y = b;
    /* Hashing uses local code equality. The final group order must use
     * bytewise SQL text order, independent of dictionary insertion order. */
    for (unsigned j = 0; j < x->width; j++) {
        cell u = x->key[j], v = y->key[j];
        if (u.is_null != v.is_null) return u.is_null ? 1 : -1;
        if (u.is_null || u.as.i == v.as.i) continue;
        const dc_dictionary *d = x->dicts[j];
        if (d) return r_compare(dc_text(d, (uint32_t)u.as.i), dc_text(d, (uint32_t)v.as.i), KIND(AUK_TEXT));
        return u.as.i < v.as.i ? -1 : 1;
    }
    return 0;
}

static void restore_row(cell *fields, const column_store *store, const dc_block *block, size_t i) {
    for (int j = 0; j < store->width; j++)
        fields[j] = block ? dc_read(store, block->columns + j, j, i) : (cell){.is_null = 1};
}

/* A leading aggregate sort key can reject groups before fetching
 * dependent strings. Every other output must be a direct field, so
 * skipping it cannot mask an error. Finalize the aggregate even for
 * groups that lose, including those outside the requested LIMIT. */
static int rank_column(const batch *b) {
    const batch_query *q = b->q;
    const stage *s = q->step;
    if (!b->dependent || b->nout != 1 || s->having || !s->norder || !q->output || !q->output->top ||
        q->output->ties)
        return -1;
    for (unsigned j = 0; j < s->schema.count + s->hidden; j++) {
        unsigned id = j < s->schema.count ? s->values[j] : s->extra[j - s->schema.count];
        if (j == s->order[0].index) {
            if (id != b->outputs[0]) return -1;
        } else if (q->program->code[id].op != OP_FIELD) return -1;
    }
    return s->order[0].index;
}

static auk_status finish(batch *b) {
    const batch_query *q = b->q;
    grouping *m = &b->map;
    bool grouped = q->step->ngroup != 0;
    int rank = rank_column(b);
    if (grouped && q->completed) *q->completed = (group_view){m->states, b->aggregates, m->count, b->nagg};
    if (grouped && !b->domain && !b->runs) qsort(m->groups, m->count, sizeof(group), compare_groups);
    for (size_t i = 0; i < (grouped ? m->count : 1); i++) {
        size_t index = 0;
        if (b->runs) {
            index = i;
            q->fields[q->step->groups[0]] = m->keys[i];
        } else if (b->domain) {
            if (!m->slots[i]) continue;
            index = i;
            q->fields[q->step->groups[0]] = (cell){.as.i = (int64_t)(b->first_key + i)};
        } else if (grouped) {
            const group *g = &m->groups[i];
            index = g->index;
            if (q->path) {
                for (unsigned k = 0; k < m->width; k++) {
                    cell v = g->key[k];
                    if (!v.is_null && b->key_dicts[k]) v = dc_text(b->key_dicts[k], (uint32_t)v.as.i);
                    q->fields[q->step->groups[k]] = v;
                }
            } else restore_row(q->fields, q->left, g->block, g->left);
            if (q->right) {
                const entry *e = &b->join.entries[g->right];
                restore_row(q->fields + q->left->width, q->right, e->block, e->offset);
            }
        }
        if (rank >= 0 && q->output->n == q->output->top) {
            cell row[R_WIDTH];
            char scratch[R_SCRATCH];
            const ins *agg = q->program->code + b->outputs[0];
            TRY(r_answer(m->states + index, agg, q->program->code[agg->a].type, row + rank, scratch));
            if (!r_top_candidate(q->output, row, 1)) continue;
        }
        if (b->dependent && !dc_chain_restore(b->chain, q->fields[q->step->groups[0]].as.i, q->fields))
            return AUK_INCOMPATIBLE;
        for (unsigned j = 0; j < b->nout; j++)
            q->totals[b->outputs[j]] = m->states[index * b->nagg + b->accumulator[j]];
        TRY(q->project(q->context));
    }
    return AUK_OK;
}

/* A directly grouped, ascending integer column needs just one live
 * accumulator per aggregate. Prove ordering across block boundaries
 * before emitting any rows. Equal keys may straddle two blocks. */
static bool ordered_key(const batch *b) {
    const batch_query *q = b->q;
    const stage *s = q->step;
    if (q->path || q->right || s->ngroup != 1 || q->options->group[0] || s->filter ||
        !integral(q->left->types[s->groups[0]]))
        return false;
    /* Scalar reductions may need the full set of group states. Keep
     * the ordered vector path available instead of streaming one key. */
    for (unsigned id = s->lo; id < s->hi; id++)
        if (q->program->code[id].op == OP_SCALAR) return false;
    for (unsigned j = 0; j < b->nagg; j++) {
        const ins *agg = q->program->code + b->aggregates[j];
        const ins *arg = q->program->code + agg->a;
        if (agg->val || (agg->a && (arg->op != OP_FIELD || r_span(arg->type)))) return false;
    }
    return dc_sorted_blocks(q->left, s->groups[0]) != 0;
}

static auk_status ordered_groups(const batch *b) {
    const batch_query *q = b->q;
    unsigned key = q->step->groups[0];
    bool started = false;
    for (const dc_block *block = q->left->first; block; block = block->next) {
        const dc_column *keys = block->columns + key;
        for (size_t i = 0; i < block->count; i++) {
            if (!started || dc_number(keys, i) != q->fields[key].as.i) {
                if (started) {
                    TRY(q->project(q->context));
                    for (unsigned j = 0; j < b->nagg; j++) q->totals[b->aggregates[j]] = (total){0};
                }
                q->fields[key] = (cell){.as.i = dc_number(keys, i)};
                started = true;
            }
            for (unsigned j = 0; j < b->nagg; j++) {
                unsigned id = b->aggregates[j];
                const ins *agg = q->program->code + id, *arg = q->program->code + agg->a;
                cell v = {0};
                if (agg->a) v = dc_read(q->left, block->columns + arg->val, (unsigned)arg->val, i);
                TRY(r_accumulate(q->work, q->totals + id, agg, arg->type, v));
            }
        }
    }
    return started ? q->project(q->context) : AUK_OK;
}

/* Only an inner join counting a nullable build field needs to distinguish
 * no matches (no group) from matches with no values (a zero count). */
typedef struct {
    uint32_t *counts, *matches;
    const batch_query *q;
    const dc_guard *guard;
    size_t first, end, slots;
    uint64_t base;
    int value;
} count_task;
static void *count_matches(void *arg) {
    count_task *job = arg;
    const column_store *right = job->q->right;
    size_t pos = 0;
    for (const dc_block *block = right->first; block && pos < job->end; block = block->next) {
        size_t first = pos;
        pos += block->count;
        if (first < job->first) continue;
        uint8_t keep[AUK_DEFAULT_BLOCK_ROWS];
        bool packed = dc_like_block(job->guard, right, block, keep);
        const dc_column *key = block->columns + job->q->step->rkey;
        const dc_column *value = job->value < 0 ? NULL : block->columns + job->value;
        bool nullable = value && value->index.has_null;
        if (packed && !nullable && !job->matches && key->narrow &&
            dc_in_domain(key, job->base, job->slots - 1)) {
            const int32_t *data = key->data;
            for (size_t i = 0; i < block->count; i++)
                job->counts[(uint64_t)data[i] - job->base] += keep[i];
            continue;
        }
        for (size_t i = 0; i < block->count; i++) {
            if (key->index.has_null && !present(key, i)) continue;
            uint64_t slot = (uint64_t)dc_number(key, i) - job->base;
            if (slot >= job->slots ||
                (job->guard->root &&
                 !(packed ? keep[i] : dc_accept(job->guard, job->guard->root, right, block->columns, i))))
                continue;
            if (job->matches) job->matches[slot]++;
            if (!nullable || present(value, i)) job->counts[slot]++;
        }
    }
    return NULL;
}

static auk_status count_join(batch *b, bool *handled) {
    const batch_query *q = b->q;
    const stage *s = q->step;
    if (!q->right || s->ngroup != 1 || q->options->group[0] || s->groups[0] != s->lkey || s->filter ||
        b->nagg != 1 || q->right->n >= UINT32_MAX || q->left->n >= UINT32_MAX ||
        !integral(q->left->types[s->lkey]) || !integral(q->right->types[s->rkey]))
        return AUK_OK;
    unsigned id = b->aggregates[0];
    const ins *agg = q->program->code + id, *field = q->program->code + agg->a;
    if (agg->op != OP_COUNT || agg->val || (agg->a && field->op != OP_FIELD) ||
        !dc_sorted_blocks(q->left, s->lkey))
        return AUK_OK;
    int value = agg->a ? (int)field->val - q->left->width : -1;
    if (agg->a && value < 0 && field->val != s->lkey) return AUK_OK;
    uint64_t base = (uint64_t)q->left->first->columns[s->lkey].index.min;
    uint64_t span = (uint64_t)q->left->last->columns[s->lkey].index.max - base;
    if (span > 3 * q->left->n) return AUK_OK;
    dc_guard guard;
    guard.root = 0;
    if (q->right_filter) {
        input_filter f = {q->program, NULL, q->args, q->right_filter, NULL};
        dc_prepare_guard(&guard, &f, 0, q->right);
        if (!guard.exact) return AUK_OK;
    }
    unsigned n = q->workers > 1 && q->right->n >= 65536 ? q->workers : 1;
    bool separate = false;
    if (!s->outer && value >= 0)
        for (const dc_block *block = q->right->first; block; block = block->next)
            separate |= block->columns[value].index.has_null;
    size_t available = r_available(q->work) / 2;
    if (span >= available / sizeof(uint32_t) / (1 + separate)) return AUK_OK;
    size_t slots = span + 1, stride = slots * (1 + separate), bytes = stride * sizeof(uint32_t);
    if (n > available / bytes) n = (unsigned)(available / bytes);
    uint32_t *counts = r_reserve(q->work, n * bytes);
    if (!counts) return AUK_OK;
    count_task jobs[R_WORKERS];
    for (unsigned j = 0; j < n; j++) {
        uint32_t *part = counts + j * stride;
        jobs[j] = (count_task){part, separate ? part + slots : NULL, q, &guard, q->right->n * j / n,
                               q->right->n * (j + 1) / n, slots, base, value};
    }
    dc_parallel(n, count_matches, jobs, sizeof(*jobs));
    for (unsigned j = 1; j < n; j++)
        for (size_t i = 0; i < stride; i++) counts[i] += jobs[j].counts[i];
    bool active = false;
    auk_status rc = AUK_OK;
    cell *key = q->fields + s->lkey;
    total *state = q->totals + id;
    for (const dc_block *block = q->left->first; block && !rc; block = block->next) {
        const dc_column *keys = block->columns + s->lkey;
        for (size_t i = 0; i < block->count; i++) {
            size_t slot = (uint64_t)dc_number(keys, i) - base;
            if (!s->outer && !counts[slot + (separate ? slots : 0)]) continue;
            if (!active || key->as.i != dc_number(keys, i)) {
                if (active && (rc = q->project(q->context))) break;
                *key = (cell){.as.i = dc_number(keys, i)};
                state->count = 0;
                active = true;
            }
            int64_t add = !counts[slot] && value < 0 ? 1 : counts[slot];
            if (__builtin_add_overflow(state->count, add, &state->count)) {
                rc = AUK_OVERFLOW;
                break;
            }
        }
    }
    r_release(q->work, counts, n * bytes);
    if (active && !rc) rc = q->project(q->context);
    if (!rc) {
        *handled = true;
        q->work->stats.scanned += q->left->n + q->right->n;
    }
    return rc;
}

auk_status dc_batch(const batch_query *q, bool *handled) {
    for (unsigned i = 1; i <= q->program->nodes; ++i) {
        dtype t = q->program->code[i].type;
        if (r_wide_decimal(t) || t.id >= AUK_TIME) return AUK_OK;
    }
    int column;
    if (dc_aggregate_mask(q->filter, &column)) return AUK_OK;
    batch b = {.q = q, .offset = q->skip, .remaining = q->limit};
    auk_status rc = AUK_OK;
    dc_order *order = q->sink && (q->step->norder || q->program->window_count) ? q->sink->order : NULL;
    b.order = order;
    if (order) dc_order_begin(order, q);
    bool planned = dc_plan_batch(&b);
    if (planned && q->path) {
        b.chain = dc_build_chain(q, b.carry, &b.scanned);
        planned = b.chain != NULL;
    }
    if (planned && q->right && !q->sink) {
        rc = count_join(&b, handled);
        if (rc || *handled) planned = false;
    }
    if (planned && ordered_key(&b)) {
        if (b.nagg == 1 && q->step->having) rc = dc_run_sums(q, b.aggregates[0], handled);
        if (!*handled && !rc) rc = ordered_groups(&b);
        if (!rc) {
            q->work->stats.scanned += q->left->n;
            *handled = true;
        }
    } else if (planned) {
        dc_compact_states(&b);
        choose_domain(&b);
        dc_fold fold;
        if (!b.runs && dc_plan_fold(&fold, q, b.ops, b.nops, b.aggregates, b.nagg, b.reuse, b.tests, b.ntests))
            b.fold = &fold;
        if (build_lookup(&b) && (q->sink ? dc_start_columns(q->sink, r_available(q->work)) : grow(&b)) &&
            scan_all(&b) && (!order || dc_order_finish(order, b.v))) {
            if (!q->sink) rc = finish(&b);
            if (!rc) {
                q->work->stats.scanned += b.scanned;
                q->work->stats.skipped += b.skipped;
                *handled = true;
            }
        }
    }
    if (order) dc_order_clear(order);
    if (q->sink && !*handled) duckdb_destroy_result(&q->sink->result);
    dc_drop_chain(b.chain);
    r_release(q->work, b.distinct, b.slot_capacity * sizeof(distinct_slot));
    r_release(q->work, b.map.states, b.map.bytes);
    r_release(q->work, b.join.entries, b.join.bytes);
    r_release(q->work, b.vectors, b.vector_bytes);
    return rc;
}
