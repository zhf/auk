#include "adapter.h"

/* Each edge proves that at most one build row can reach a probe.
 * Membership alone suffices for probe-side reductions. Queries using
 * build columns carry compact row positions through the selection. */
typedef struct {
    uint64_t base;
    size_t size, blocks;
    uint8_t *keys;
    uint32_t *heads;
    const dc_index *index;
    const index_block *dir;
    size_t estimate;
    unsigned field, children, predicate, actions;
    bool eager;
    uint8_t order[R_TABLES];
    unsigned second, other;
} branch;

typedef struct {
    const ins *op;
    cell bound;
    unsigned column, next, word;
    bool coded, simple;
} test;

typedef struct {
    unsigned a, b;
} equality;

struct dc_chain {
    const batch_query *q;
    branch nodes[R_TABLES];
    test terms[R_NODES + 1];
    equality extra[R_KEYS];
    unsigned checks, anchor, restore;
    bool carry;
};

static inline const dc_block *resolve(const branch *b, uint32_t id, size_t *offset) {
    *offset = (id - 1) % AUK_DEFAULT_BLOCK_ROWS;
    return b->dir[(id - 1) / AUK_DEFAULT_BLOCK_ROWS].block;
}

static inline uint32_t lookup_key(const branch *b, int64_t value) {
    uint64_t slot = (uint64_t)value - b->base;
    if (slot >= b->size) return 0;
    return b->heads ? b->heads[slot] : b->keys[slot];
}

static inline uint32_t lookup_row(const branch *b, const dc_block *parent, size_t i) {
    const dc_column *key = parent->columns + b->field;
    if (key->index.has_null && !present(key, i)) return 0;
    return lookup_key(b, dc_number(key, i));
}

static dtype field_type(const input_path *path, unsigned field) {
    return path->tables[field / AUK_FIELDS]->store->types[field % AUK_FIELDS];
}

static bool link_key(const input_path *path, unsigned a, unsigned b) {
    unsigned k = b / AUK_FIELDS;
    return k && path->parent_key[k] == a && path->key[k] == b % AUK_FIELDS;
}

/* Only conjunctions of non-throwing local comparisons and the original
 * equijoin keys may be moved. Neither a partial guard nor a disjunction
 * proves that the residual WHERE can be removed. */
static bool predicates(dc_chain *chain, unsigned id) {
    if (!id) return true;
    const batch_query *q = chain->q;
    const input_path *path = q->path;
    const ins *code = q->program->code, *n = code + id;
    if (n->op == OP_AND) return predicates(chain, n->a) && predicates(chain, n->b);
    if (((n->op < OP_EQ || n->op > OP_GE) && n->op != OP_LIKE) || code[n->a].op != OP_FIELD) return false;
    unsigned field = path->field[n->a];
    const ins *rhs = code + n->b;
    if (rhs->op == OP_FIELD) {
        unsigned other = path->field[n->b];
        if (n->op != OP_EQ || !integral(field_type(path, field)) || !integral(field_type(path, other)))
            return false;
        if (link_key(path, field, other) || link_key(path, other, field)) return true;
        if (chain->checks >= R_KEYS) return false;
        /* The same equality can appear in a pushed predicate and WHERE. */
        for (unsigned j = 0; j < chain->checks; j++) {
            equality e = chain->extra[j];
            if ((e.a == field && e.b == other) || (e.b == field && e.a == other)) return true;
        }
        chain->extra[chain->checks++] = (equality){field, other};
        chain->carry = true;
        return true;
    }
    dtype type = code[n->a].type;
    if (!r_same(type, rhs->type) && !(integral(type) && integral(rhs->type))) return false;
    cell bound;
    if (!dc_constant(q->program, q->args, rhs, &bound)) return false;
    branch *b = chain->nodes + field / AUK_FIELDS;
    const column_store *table = path->tables[field / AUK_FIELDS]->store;
    unsigned col = field % AUK_FIELDS;
    for (unsigned j = b->predicate; j; j = chain->terms[j].next) {
        const test *prev = chain->terms + j;
        if (prev->column == col && prev->op->op == n->op && !bound.is_null && !prev->bound.is_null &&
            !r_compare(bound, prev->bound, type))
            return true;
    }
    test *t = chain->terms + id;
    *t = (test){.op = n, .bound = bound, .column = col, .next = b->predicate};
    t->simple = integral(type) || type.id == AUK_DATE || type.id == AUK_TIMESTAMP || type.id == AUK_DECIMAL;
    if (dc_coded(table, col) && (n->op == OP_EQ || n->op == OP_NE) && !bound.is_null) {
        t->coded = true;
        t->word = dc_find_word(&table->dict, bound);
    }
    b->predicate = id;
    return true;
}

static inline bool filter_row(const dc_chain *chain, unsigned k, const dc_block *block, size_t i) {
    for (unsigned j = chain->nodes[k].predicate; j; j = chain->terms[j].next) {
        const test *t = chain->terms + j;
        const dc_column *col = block->columns + t->column;
        if (t->bound.is_null || (col->index.has_null && !present(col, i))) return false;
        if (t->simple) {
            if (!dc_compare_i64(t->op->op, dc_number(col, i), t->bound.as.i)) return false;
        } else if (t->coded) {
            if ((dc_code(col, i) == t->word) != (t->op->op == OP_EQ)) return false;
        } else {
            const column_store *store = chain->q->path->tables[k]->store;
            cell v = dc_read(store, col, t->column, i);
            if (t->op->op == OP_LIKE) {
                char scratch[R_SCRATCH];
                cell result;
                if (r_eval_op(chain->q->program, t->op, v, t->bound, &result, scratch) || !result.as.i)
                    return false;
            } else if (!dc_compare_i64(t->op->op, r_compare(v, t->bound, store->types[t->column]), 0))
                return false;
        }
    }
    return true;
}

static inline bool accept(const dc_chain *chain, unsigned k, const dc_block *block, size_t i) {
    const branch *node = chain->nodes + k;
    for (unsigned j = 0; j < node->actions; j++) {
        unsigned child = node->order[j];
        if (child ? !lookup_row(chain->nodes + child, block, i) : !filter_row(chain, k, block, i)) return false;
    }
    return true;
}

size_t dc_estimated_rows(const dc_chain *chain) { return chain->nodes[0].estimate; }

/* Approximate per-row work in units of a simple comparison. A lookup
 * into a larger directory is more likely to require a cache miss. A
 * composite lookup also has to traverse and compare a duplicate chain. */
static unsigned lookup_cost(const branch *b, bool ordered) {
    size_t bytes = b->size * (b->heads ? sizeof(uint32_t) : sizeof(uint8_t));
    /* Ordered probes revisit adjacent slots even in a large directory. */
    unsigned random = bytes > 32768 && !ordered;
    return 1 + random * (1 + (bytes > 1048576)) + 3 * (b->second != 0);
}

/* One action per independent child plus a local selection (ordinal 0).
 * Sample the current bindings and data, including filtered descendants,
 * before publishing the immutable order to the workers. */
static void order_probes(dc_chain *chain, unsigned k) {
    branch *node = chain->nodes + k;
    const column_store *store = chain->q->path->tables[k]->store;
    node->estimate = store->n;
    node->actions = node->children;
    if (node->predicate) node->order[node->actions++] = 0;
    if (!store->n || node->actions < 2) return;
    unsigned cost[R_TABLES];
    int64_t last[R_TABLES];
    bool unordered[R_TABLES] = {0};
    for (unsigned j = 0; j < node->actions; j++) {
        unsigned child = node->order[j];
        if (child) last[j] = INT64_MIN;
        else {
            cost[j] = 0;
            for (unsigned t = node->predicate; t; t = chain->terms[t].next) {
                const test *term = chain->terms + t;
                cost[j] += term->simple || term->coded ? 1 : term->op->op == OP_LIKE ? 8 : 3;
            }
        }
    }
    enum { SAMPLE = 1024 };
    uint16_t masks[SAMPLE];
    size_t step = (store->n - 1) / SAMPLE + 1, at = 0;
    unsigned n = 0;
    for (const dc_block *b = store->first; b; b = b->next) {
        for (; at < b->count; at += step) {
            unsigned mask = 0;
            for (unsigned j = 0; j < node->actions; j++) {
                unsigned child = node->order[j];
                bool hit;
                if (child) {
                    const branch *edge = chain->nodes + child;
                    const dc_column *col = b->columns + edge->field;
                    int64_t key = dc_number(col, at);
                    unordered[j] |= col->index.has_null || key < last[j];
                    last[j] = key;
                    hit = lookup_row(edge, b, at) != 0;
                } else hit = filter_row(chain, k, b, at);
                if (hit) mask |= 1u << j;
            }
            masks[n++] = (uint16_t)mask;
        }
        at -= b->count;
    }
    for (unsigned j = 0; j < node->children; j++)
        cost[j] = lookup_cost(chain->nodes + node->order[j], !unordered[j]);
    uint8_t permutation[R_TABLES], order[R_TABLES];
    unsigned hits = dc_cost_order(masks, n, cost, node->actions, permutation);
    for (unsigned j = 0; j < node->actions; j++) order[j] = node->order[permutation[j]];
    memcpy(node->order, order, node->actions);
    node->estimate = (store->n / n) * hits + ((store->n % n) * hits + n - 1) / n;
    /* For a single cheap range test, evaluating both operations is
     * preferable to branching when the first test is not selective. */
    if (!k && node->predicate && node->children == 1) {
        unsigned passed = 0;
        for (unsigned i = 0; i < n; i++) passed += (masks[i] >> permutation[0]) & 1u;
        node->eager = passed * 4 >= n || (order[0] && cost[permutation[0]] == 1);
    }
}

typedef struct {
    const dc_chain *chain;
    size_t first, end;
    unsigned k;
    bool duplicate;
} build_job;

/* A unique build key gives each row its own slot. Resolve simple bounds
 * once per block, including the common pair of half-open range tests.
 * Nullable blocks and more complex expressions keep the ordered checks. */
static bool fill_interval(const build_job *job, const dc_block *block, size_t page) {
    const dc_chain *chain = job->chain;
    const branch *b = chain->nodes + job->k;
    if (!b->predicate || b->children > 1 || !b->index || b->index->next) return false;
    const test *t = chain->terms + b->predicate;
    if ((!t->simple && !t->coded) || t->bound.is_null) return false;
    const dc_column *values = block->columns + t->column;
    if (values->index.has_null) return false;
    uint64_t low, span;
    if (t->next) {
        const test *lower = chain->terms + t->next;
        if (!t->simple || t->op->op != OP_LT || !lower->simple || lower->op->op != OP_GE ||
            lower->column != t->column || lower->next || lower->bound.is_null)
            return false;
        if (lower->bound.as.i >= t->bound.as.i) return true;
        low = (uint64_t)lower->bound.as.i;
        span = (uint64_t)t->bound.as.i - low - 1;
    } else if (!dc_interval(t->op->op, t->coded ? (int64_t)t->word : t->bound.as.i, &low, &span)) return false;
    const dc_column *keys = block->columns + chain->q->path->key[job->k];
    const branch *child = b->children ? chain->nodes + b->order[b->order[0] == 0] : NULL;
    if (child && child->index && child->heads == child->index->heads &&
        child->index->distinct == child->size &&
        dc_in_domain(block->columns + child->field, child->base, child->size - 1))
        child = NULL;
    for (size_t i = 0; i < block->count; i++) {
        int64_t v = t->coded ? dc_code(values, i) : dc_number(values, i);
        bool keep = ((uint64_t)v - low <= span) & (!child || lookup_row(child, block, i) != 0);
        size_t slot = (uint64_t)dc_number(keys, i) - b->base;
        if (b->keys) b->keys[slot] = keep;
        else b->heads[slot] = keep ? (uint32_t)(page * AUK_DEFAULT_BLOCK_ROWS + i + 1) : 0;
    }
    return true;
}

/* Parallel writes are permitted only with an existing proof of uniqueness. */
static void *fill_heads(void *ctx) {
    build_job *job = ctx;
    const dc_chain *chain = job->chain;
    const branch *b = chain->nodes + job->k;
    unsigned key = chain->q->path->key[job->k];
    for (size_t page = job->first; page < job->end; page++) {
        const dc_block *block = b->dir[page].block;
        if (fill_interval(job, block, page)) continue;
        const dc_column *col = block->columns + key;
        for (size_t i = 0; i < block->count; i++) {
            if ((col->index.has_null && !present(col, i)) || !accept(chain, job->k, block, i)) continue;
            size_t slot = (uint64_t)dc_number(col, i) - b->base;
            if (b->keys) {
                b->keys[slot] = 1;
                continue;
            }
            if (b->heads[slot]) {
                job->duplicate = true;
                return NULL;
            }
            b->heads[slot] = (uint32_t)(page * AUK_DEFAULT_BLOCK_ROWS + i + 1);
        }
    }
    return NULL;
}

/* For a repeated primary key we can follow its existing chain when
 * another equality selects a unique match. Check multiplicity at probe
 * time and replay ordinary execution if any probe needs expansion. */
static bool composite_key(dc_chain *chain, unsigned k) {
    const input_path *p = chain->q->path;
    if (p->parent_key[k] >= AUK_FIELDS) return false;
    for (unsigned j = 0; j < chain->checks; j++) {
        equality e = chain->extra[j];
        unsigned root = e.a < AUK_FIELDS ? e.a : e.b;
        unsigned build = e.a < AUK_FIELDS ? e.b : e.a;
        if (root < AUK_FIELDS && build / AUK_FIELDS == k) {
            chain->nodes[k].second = build % AUK_FIELDS + 1;
            chain->nodes[k].other = root;
            chain->extra[j] = chain->extra[--chain->checks];
            return true;
        }
    }
    return false;
}

static bool build_keys(dc_chain *chain, unsigned k) {
    const input_path *path = chain->q->path;
    const column_store *store = path->tables[k]->store;
    unsigned col = path->key[k], parent = path->parent_key[k] / AUK_FIELDS;
    branch *node = chain->nodes + k;
    node->field = path->parent_key[k] % AUK_FIELDS;
    if (!integral(store->types[col]) || !integral(path->tables[parent]->store->types[node->field])) return false;
    workspace *w = chain->q->work;
    const dc_index *idx = store->access[col];
    if (idx) {
        node->index = idx;
        node->base = idx->base;
        node->size = idx->slots;
        node->dir = idx->dir;
        node->blocks = idx->blocks;
    } else {
        auk_block range = {0};
        for (const dc_block *b = store->first; b; b = b->next) {
            const auk_block *key = &b->columns[col].index;
            if (key->has_key) {
                index_key(&range, key->min);
                index_key(&range, key->max);
            }
            node->blocks++;
        }
        node->base = (uint64_t)range.min;
        uint64_t span = (uint64_t)range.max - node->base;
        if (span / 4 > store->n || span >= r_available(w) / 4) return false;
        node->size = (size_t)span + 1;
    }
    if (!chain->carry && !chain->anchor) {
        node->keys = r_reserve(w, node->size);
        if (!node->keys) return false;
        for (const dc_block *b = store->first; b; b = b->next) {
            const dc_column *key = b->columns + col;
            for (size_t i = 0; i < b->count; i++) {
                if ((key->index.has_null && !present(key, i)) || !accept(chain, k, b, i)) continue;
                size_t slot = (uint64_t)dc_number(key, i) - node->base;
                if (node->keys[slot]) return false;
                node->keys[slot] = 1;
            }
        }
    } else if (idx && !node->predicate && !node->children && (!idx->next || composite_key(chain, k))) {
        node->heads = idx->heads;
    } else {
        if (!idx && node->blocks) {
            if (node->blocks >= UINT32_MAX / AUK_DEFAULT_BLOCK_ROWS) return false;
            index_block *dir = r_reserve(w, node->blocks * sizeof(*dir));
            if (!dir) return false;
            node->dir = dir;
            for (const dc_block *b = store->first; b; b = b->next) (dir++)->block = b;
        }
        /* With an immutable unique index, a filter byte is sufficient
         * when positions are only needed after grouping. */
        if (!chain->carry && idx && !idx->next) {
            node->keys = r_reserve(w, node->size);
            if (!node->keys) return false;
        } else {
            if (node->size > r_available(w) / sizeof(uint32_t)) return false;
            node->heads = r_reserve(w, node->size * sizeof(uint32_t));
            if (!node->heads) return false;
        }
        unsigned n = idx && !idx->next && store->n >= 65536 && chain->q->workers > 1 ? chain->q->workers : 1;
        build_job jobs[R_WORKERS];
        for (unsigned i = 0; i < n; i++)
            jobs[i] = (build_job){chain, node->blocks * i / n, node->blocks * (i + 1) / n, k, false};
        dc_parallel(n, fill_heads, jobs, sizeof(*jobs));
        for (unsigned i = 0; i < n; i++)
            if (jobs[i].duplicate) return false;
    }
    branch *up = chain->nodes + parent;
    up->order[up->children++] = (uint8_t)k;
    return true;
}

/* Grouping by a foreign key also determines the attributes of the
 * matching unique build row. Key equality holds on both sides of these
 * inner joins. The build still has to prove uniqueness before probing. */
static unsigned group_anchor(const batch_query *q) {
    const input_path *p = q->path;
    const stage *s = q->step;
    if (!p || s->ngroup < 2 || q->options->group[0]) return 0;
    unsigned field = p->slots[s->groups[0]];
    if (field >= R_DERIVED) return 0;
    for (unsigned k = 1; k < p->count; k++) {
        if (field != k * AUK_FIELDS + p->key[k] && field != p->parent_key[k]) continue;
        bool covers = true;
        for (unsigned j = 1; j < s->ngroup; j++) {
            if (q->options->group[j]) return 0;
            unsigned origin = p->slots[s->groups[j]];
            if (origin == field) continue;
            unsigned ancestor = origin / AUK_FIELDS;
            if (ancestor >= p->count) return 0;
            while (ancestor > k) ancestor = p->parent_key[ancestor] / AUK_FIELDS;
            if (ancestor != k) {
                covers = false;
                break;
            }
        }
        if (covers) return k;
    }
    return 0;
}

bool dc_chain_dependent(const batch_query *q) { return group_anchor(q) != 0; }

void dc_drop_chain(dc_chain *chain) {
    if (!chain) return;
    workspace *w = chain->q->work;
    for (unsigned i = 1; i < chain->q->path->count; i++) {
        branch *b = chain->nodes + i;
        r_release(w, b->keys, b->size);
        if (!b->index || b->heads != b->index->heads) r_release(w, b->heads, b->size * sizeof(uint32_t));
        if (!b->index) r_release(w, (void *)b->dir, b->blocks * sizeof(index_block));
    }
    r_release(w, chain, sizeof(*chain));
}

dc_chain *dc_build_chain(const batch_query *q, bool carry, uint64_t *scanned) {
    dc_chain *chain = r_reserve(q->work, sizeof(*chain));
    if (!chain) return NULL;
    chain->q = q;
    chain->carry = carry;
    chain->anchor = group_anchor(q);
    if (chain->anchor) {
        for (unsigned j = 1; j < q->step->ngroup; j++) {
            unsigned k = q->path->slots[q->step->groups[j]] / AUK_FIELDS;
            while (k > chain->anchor) {
                chain->restore |= 1u << k;
                k = q->path->parent_key[k] / AUK_FIELDS;
            }
        }
    }
    for (unsigned i = 0; i < q->path->steps; i++)
        if (!predicates(chain, q->path->filters[i])) goto fail;
    for (unsigned k = q->path->count; k--;) {
        order_probes(chain, k);
        if (k && !build_keys(chain, k)) goto fail;
    }
    if (chain->anchor && chain->nodes[chain->anchor].second) goto fail;
    /* A borrowed index performs point lookups, without a build scan. */
    for (unsigned k = 1; k < q->path->count; k++) {
        const branch *b = chain->nodes + k;
        if (!b->index || b->heads != b->index->heads) *scanned += q->path->tables[k]->rows;
    }
    return chain;
fail:
    dc_drop_chain(chain);
    return NULL;
}

static uint32_t refine(const branch *b, const dc_block *block, size_t i, uint32_t id) {
    const dc_column *probe = block->columns + b->other;
    if (probe->index.has_null && !present(probe, i)) return 0;
    int64_t value = dc_number(probe, i);
    /* Consecutive duplicates can share a block and a secondary column.
     * Follow every link, including non-adjacent and cross-block matches. */
    uint32_t result = 0;
    while (id) {
        size_t offset;
        const index_block *entry = b->dir + (id - 1) / AUK_DEFAULT_BLOCK_ROWS;
        const dc_block *page = resolve(b, id, &offset);
        const dc_column *key = page->columns + b->second - 1;
        const uint32_t *links = b->index->next + entry->start;
        /* Compare four keys together only when the links prove adjacency.
         * A later match, even on another page, still requires replay. */
        if (!key->index.has_null && page->count - offset >= 4 && links[offset] == id + 1 &&
            links[offset + 1] == id + 2 && links[offset + 2] == id + 3) {
            unsigned mask = 0;
            for (int j = 0; j < 4; j++) mask |= (unsigned)(dc_number(key, offset + j) == value) << j;
            if (mask) {
                if (result || (mask & (mask - 1))) return UINT32_MAX;
                result = id + (unsigned)__builtin_ctzll(mask);
            }
            id = links[offset + 3];
            continue;
        }
        for (;;) {
            if ((!key->index.has_null || present(key, offset)) && dc_number(key, offset) == value) {
                if (result) return UINT32_MAX;
                result = id;
            }
            uint32_t next = links[offset++];
            bool adjacent = next == id + 1 && offset < page->count;
            id = next;
            if (!adjacent) break;
        }
    }
    return result;
}

static bool value_at(const dc_chain *chain, unsigned field, const dc_block *block, size_t i, const uint32_t *ids,
                     int64_t *value) {
    unsigned k = field / AUK_FIELDS;
    if (k) block = resolve(chain->nodes + k, ids[k * DC_LANES], &i);
    const dc_column *col = block->columns + field % AUK_FIELDS;
    *value = dc_number(col, i);
    return !col->index.has_null || present(col, i);
}

static bool residual(const dc_chain *chain, const dc_block *block, size_t i, const uint32_t *ids) {
    for (unsigned j = 0; j < chain->checks; j++) {
        int64_t a, b;
        if (!value_at(chain, chain->extra[j].a, block, i, ids, &a) ||
            !value_at(chain, chain->extra[j].b, block, i, ids, &b) || a != b)
            return false;
    }
    return true;
}

size_t dc_select_chain(const dc_chain *chain, const dc_block *block, size_t *pos, uint16_t *rows, uint32_t *ids) {
    size_t count = 0, i = *pos;
    const branch *root = chain->nodes;
    const input_path *path = chain->q->path;
    const test *pred = chain->terms + root->predicate;
    if (!chain->carry && root->eager && pred->simple && !pred->next && !pred->bound.is_null &&
        !block->columns[pred->column].index.has_null) {
        const branch *b = chain->nodes + root->order[root->order[0] == 0];
        const dc_column *data = block->columns + pred->column;
        const dc_column *keys = block->columns + b->field;
        uint64_t low, span;
        if (b->keys && keys->narrow && data->narrow && dc_in_domain(keys, b->base, b->size - 1) &&
            dc_interval(pred->op->op, pred->bound.as.i, &low, &span)) {
            const int32_t *values = data->data, *fk = keys->data;
            while (i < block->count && count < DC_LANES) {
                size_t end = dc_pass_end(i, block->count, count);
                for (; i < end; ++i) {
                    rows[count] = (uint16_t)i;
                    count += b->keys[(uint64_t)fk[i] - b->base] & ((uint64_t)values[i] - low <= span);
                }
            }
            *pos = i;
            return count;
        }
        while (i < block->count && count < DC_LANES) {
            rows[count] = (uint16_t)i;
            count += (unsigned)(lookup_row(b, block, i) != 0) &
                     dc_compare_i64(pred->op->op, dc_number(data, i), pred->bound.as.i);
            i++;
        }
    } else if (!chain->carry && root->children == 1 && !root->predicate) {
        const branch *b = chain->nodes + root->order[0];
        while (i < block->count && count < DC_LANES) {
            rows[count] = (uint16_t)i;
            count += lookup_row(b, block, i) != 0;
            i++;
        }
    } else if (!chain->carry) {
        while (i < block->count && count < DC_LANES) {
            if (accept(chain, 0, block, i)) rows[count++] = (uint16_t)i;
            i++;
        }
    } else {
        /* Stage the leading direct lookup in a single dense loop. The
         * remaining tests compact its matches in place. The output cursor
         * never passes the next candidate, even when a later test fails. */
        unsigned first = root->order[0];
        const branch *lead = chain->nodes + first;
        bool direct = first && !lead->second;
        size_t matches = 0;
        uint32_t *primary = ids + first * DC_LANES;
        if (direct) {
            /* The block bounds prove every dense subscript is in range.
             * A zero entry still rejects a missing or filtered key. */
            const dc_column *keys = block->columns + lead->field;
            if (lead->heads && dc_in_domain(keys, lead->base, lead->size - 1)) {
                while (i < block->count && matches < DC_LANES) {
                    size_t end = dc_pass_end(i, block->count, matches);
                    for (; i < end; i++) {
                        uint32_t id = lead->heads[(uint64_t)dc_number(keys, i) - lead->base];
                        primary[matches] = id;
                        rows[matches] = (uint16_t)i;
                        matches += id != 0;
                    }
                }
            } else {
                while (i < block->count && matches < DC_LANES) {
                    uint32_t id = lookup_row(lead, block, i);
                    primary[matches] = id;
                    rows[matches] = (uint16_t)i++;
                    matches += id != 0;
                }
            }
        }
        unsigned consumed = direct;
        uint32_t *secondary = NULL;
        /* Gather the next chain heads first so independent lookups can
         * overlap. Keep both sets of row IDs aligned with surviving rows. */
        if (direct && root->actions > 1 && root->order[1]) {
            unsigned k = root->order[1];
            const branch *b = chain->nodes + k;
            if (b->second) {
                secondary = ids + k * DC_LANES;
                for (size_t l = 0; l < matches; l++) secondary[l] = lookup_row(b, block, rows[l]);
                size_t n = 0;
                for (size_t l = 0; l < matches; l++) {
                    uint32_t id = secondary[l];
                    if (id) id = refine(b, block, rows[l], id);
                    if (id == UINT32_MAX) return SIZE_MAX;
                    secondary[n] = id;
                    primary[n] = primary[l];
                    rows[n] = rows[l];
                    n += id != 0;
                }
                matches = n;
                consumed++;
            }
        }
        if (direct && root->actions == 2 && !root->order[1] && pred->coded && !pred->next &&
            !block->columns[pred->column].index.has_null) {
            const dc_column *col = block->columns + pred->column;
            size_t n = 0;
            for (size_t l = 0; l < matches; l++) {
                primary[n] = primary[l];
                rows[n] = rows[l];
                n += (dc_code(col, rows[l]) == pred->word) == (pred->op->op == OP_EQ);
            }
            matches = n;
            consumed++;
        }
        size_t next = direct ? 0 : i;
        while (next < (direct ? matches : block->count) && count < DC_LANES) {
            uint32_t *lane = ids + count;
            size_t at = next++;
            if (direct) {
                primary[count] = primary[at];
                if (secondary) secondary[count] = secondary[at];
                at = rows[at];
            } else i = next;
            unsigned j = consumed;
            for (; j < root->actions; j++) {
                unsigned k = root->order[j];
                if (!k) {
                    if (!filter_row(chain, 0, block, at)) break;
                    continue;
                }
                const branch *b = chain->nodes + k;
                uint32_t id = lookup_row(b, block, at);
                if (id && b->second) {
                    id = refine(b, block, at, id);
                    if (id == UINT32_MAX) return SIZE_MAX;
                }
                if (!id) break;
                lane[k * DC_LANES] = id;
            }
            if (j != root->actions) continue;
            /* Parents were filtered against their children at build time. */
            for (unsigned k = 1; k < path->count; k++) {
                unsigned parent = path->parent_key[k] / AUK_FIELDS;
                if (!parent) continue;
                size_t offset;
                const dc_block *p = resolve(chain->nodes + parent, lane[parent * DC_LANES], &offset);
                lane[k * DC_LANES] = lookup_row(chain->nodes + k, p, offset);
            }
            if (residual(chain, block, at, lane)) rows[count++] = (uint16_t)at;
        }
    }
    *pos = i;
    return count;
}

void dc_chain_gather(const dc_chain *chain, const uint32_t *ids, unsigned field, dc_vector *v, size_t count) {
    unsigned k = field / AUK_FIELDS;
    v->data = v->values;
    v->nullable = false;
    for (size_t j = 0; j < count; j++) {
        size_t offset;
        const dc_block *block = resolve(chain->nodes + k, ids[k * DC_LANES + j], &offset);
        const dc_column *col = block->columns + field % AUK_FIELDS;
        bool missing = col->index.has_null && !present(col, offset);
        v->nullable |= missing;
        v->nulls[j] = missing;
        v->values[j] = missing ? 0 : v->dict ? dc_code(col, offset) : dc_number(col, offset);
    }
}

static uint32_t location(const branch *b, uint32_t match, int64_t key) {
    if (match && b->keys) return b->index->heads[(uint64_t)key - b->base];
    return match;
}

bool dc_chain_restore(const dc_chain *chain, int64_t key, cell *fields) {
    const input_path *p = chain->q->path;
    const stage *s = chain->q->step;
    unsigned start = chain->anchor;
    uint32_t ids[R_TABLES] = {0};
    ids[start] = location(chain->nodes + start, lookup_key(chain->nodes + start, key), key);
    if (!ids[start]) return false;
    for (unsigned k = start + 1; k < p->count; k++) {
        if (!(chain->restore & (1u << k))) continue;
        unsigned parent = p->parent_key[k] / AUK_FIELDS;
        if (!ids[parent]) continue;
        size_t offset;
        const dc_block *block = resolve(chain->nodes + parent, ids[parent], &offset);
        const branch *b = chain->nodes + k;
        const dc_column *keys = block->columns + b->field;
        ids[k] = location(b, lookup_row(b, block, offset), dc_number(keys, offset));
    }
    for (unsigned j = 0; j < s->ngroup; j++) {
        unsigned col = s->groups[j], field = p->slots[col], k = field / AUK_FIELDS;
        if (field == p->slots[s->groups[0]]) {
            fields[col] = (cell){.as.i = key};
            continue;
        }
        size_t offset;
        if (!ids[k]) return false;
        const dc_block *block = resolve(chain->nodes + k, ids[k], &offset);
        fields[col] =
            dc_read(p->tables[k]->store, block->columns + field % AUK_FIELDS, field % AUK_FIELDS, offset);
    }
    return true;
}
