#include "catalog.h"

/* A pending row holds projected fields (the argument in each unfinished
 * window slot), hidden sort fields, partition/order keys and a stable ordinal.
 * Each function can choose its own ordering. The next pass reuses the normal
 * external sorter, and needs no random access to a partition. */
static void order(row_store *store, const window_spec *w, int start) {
    store->keys = 0;
    for (int i = 0; i < w->keys; i++)
        store->key[store->keys++] = (sort_key){(uint8_t)(start + i), w->flags[i] & 1, (w->flags[i] >> 1) & 1};
    store->key[store->keys++] = (sort_key){.index = (uint8_t)(store->width - 1)};
}

void r_window_init(const teal_program *p, const stage *s, const row_store *out, row_store *pending) {
    int key = out->width;
    const window_spec *first = NULL;
    for (unsigned i = 0; i < s->schema.count; i++) {
        const ins *n = p->code + s->values[i];
        if (n->op != OP_WINDOW) continue;
        if (!first) {
            pending->work = out->work;
            pending->limit = UINT64_MAX;
            memcpy(pending->types, out->types, sizeof(pending->types));
            first = p->windows + n->length;
        }
        pending->types[i] = p->code[n->a].type;
        const window_spec *w = p->windows + n->length;
        for (int j = 0; j < w->keys; j++) pending->types[key++] = p->code[w->roots[j]].type;
    }
    if (!first) return;
    pending->types[key++] = KIND(TEAL_BIGINT);
    pending->width = key;
    order(pending, first, out->width);
}

static bool same_keys(const row_store *s, const cell *a, const cell *b, int count) {
    if (!a || !b) return false;
    for (int i = 0; i < count; i++) {
        int j = s->key[i].index;
        if (r_compare(a[j], b[j], s->types[j])) return false;
    }
    return true;
}

static void release_total(workspace *work, total *t) {
    if (t->text) {
        work->used -= t->best.length + 1;
        free(t->text);
    }
    *t = (total){0};
}

static teal_status pass(const ins *node, const window_spec *w, int col, const row_store *src, row_store *dst,
                        int restore) {
    row_iter current = {.store = src}, previous = {.store = src}, ahead = {.store = src};
    const cell *row = NULL, *prev = NULL, *next = NULL;
    int64_t number = 0, rank = 0, dense = 0;
    const int fn = (int)node->val;
    ins agg = {.op = (uint16_t)fn, .type = node->type};
    dtype arg = src->types[col];
    total t = {0};
    teal_status rc = TEAL_OK;
    if (r_agg_op(fn) && (w->frame == FRAME_PARTITION || w->frame == FRAME_PEERS)) rc = r_next(&ahead, &next);
    if (fn == OP_LEAD)
        for (uint32_t k = 0; k < w->distance; k++) {
            rc = r_next(&ahead, &next);
            if (rc || !next) break;
        }
    while (!rc) {
        rc = r_next(&current, &row);
        if (rc || !row) break;
        bool partition = same_keys(src, prev, row, w->partition);
        if (!partition) {
            number = rank = dense = 0;
            release_total(src->work, &t);
        }
        ++number;
        if (!same_keys(src, prev, row, w->keys)) {
            rank = number;
            ++dense;
        }
        cell value = {0};
        char scratch[R_SCRATCH];
        if (fn == OP_ROW_NUMBER) value.as.i = number;
        else if (fn == OP_RANK) value.as.i = rank;
        else if (fn == OP_DENSE_RANK) value.as.i = dense;
        else if (fn == OP_LAG || fn == OP_LEAD) {
            if (fn == OP_LEAD || current.position > w->distance) rc = r_next(&ahead, &next);
            if (rc) break;
            value = same_keys(src, row, next, w->partition) ? next[col] : (cell){.is_null = 1};
        } else {
            if (w->frame == FRAME_BOUNDED) {
                /* Keep a cursor just before the first candidate. Replaying
                 * from it bounds memory independently of the frame width. */
                release_total(src->work, &t);
                if (current.position - 1 > w->preceding) rc = r_next(&ahead, &next);
                if (rc) break;
                row_iter scan = {.store = src, .position = ahead.position, .offset = ahead.offset};
                while (!rc && scan.position < current.position + w->following) {
                    const cell *item;
                    rc = r_next(&scan, &item);
                    if (rc || !item) break;
                    if (same_keys(src, row, item, w->partition))
                        rc = r_accumulate(src->work, &t, &agg, arg, item[col]);
                }
                r_end_iter(&scan);
            } else if (w->frame == FRAME_RUNNING) rc = r_accumulate(src->work, &t, &agg, arg, row[col]);
            else {
                /* Consume a whole partition or peer group before producing
                 * any of its answers. A peer includes other NULL keys. */
                int stop = w->frame == FRAME_PARTITION ? w->partition : w->keys;
                while (!rc && same_keys(src, row, next, stop)) {
                    rc = r_accumulate(src->work, &t, &agg, arg, next[col]);
                    if (!rc) rc = r_next(&ahead, &next);
                }
            }
            if (!rc) rc = r_answer(&t, &agg, arg, &value, scratch);
            if (rc) break;
        }
        current.row[col] = value;
        if (restore >= 0) current.row[restore] = row[src->width - 1];
        rc = r_store_add(dst, current.row);
        if (!rc) rc = r_next(&previous, &prev);
    }
    release_total(src->work, &t);
    r_end_iter(&current);
    r_end_iter(&previous);
    r_end_iter(&ahead);
    return rc;
}

teal_status r_windows(const teal_program *p, const stage *s, row_store *src, row_store *out) {
    int key = out->width;
    for (unsigned i = 0; i < s->schema.count; i++) {
        const ins *n = p->code + s->values[i];
        if (n->op != OP_WINDOW) continue;
        const window_spec *w = p->windows + n->length;
        if (src->work->spill) TRY(r_flush(src));
        TRY(r_finish(src));
        unsigned j = i + 1;
        while (j < s->schema.count && p->code[s->values[j]].op != OP_WINDOW) ++j;
        row_store next = {0};
        row_store *dst = out;
        int restore = -1;
        key += w->keys;
        if (j < s->schema.count) {
            next.work = src->work;
            next.limit = UINT64_MAX;
            next.width = src->width;
            memcpy(next.types, src->types, sizeof(next.types));
            next.types[i] = n->type;
            const window_spec *following = p->windows + p->code[s->values[j]].length;
            order(&next, following, key);
            bool sorted = following->keys == w->keys;
            for (int k = 0; k < w->keys && sorted; k++)
                sorted = w->flags[k] == following->flags[k] && r_same_expr(p, w->roots[k], following->roots[k]);
            /* The key positions are still used for peer comparisons. */
            if (sorted) next.keys = 0;
            dst = &next;
        } else if (!out->keys) {
            /* The window's ORDER BY does not order the SELECT itself. */
            restore = out->width++;
            out->types[restore] = KIND(TEAL_BIGINT);
            out->key[out->keys++] = (sort_key){.index = (uint8_t)restore};
        }
        teal_status rc = pass(n, w, (int)i, src, dst, restore);
        r_clean(src);
        *src = next;
        if (rc) return rc;
    }
    return TEAL_OK;
}
