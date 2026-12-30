#include "adapter.h"

/* Derive necessary conditions on one input from the verified expression
 * tree. A missing predicate is TRUE, so either arm can narrow an AND,
 * but both arms must narrow an OR. The full WHERE remains in the executor.
 * Only an exact filter may replace a right-side projection. */
typedef struct {
    int id;
    bool safe, exact;
} selection;

/* Fold literal bounds only on success. Never move a failed conversion
 * ahead of a short-circuit predicate, or retain a span into local scratch. */
bool dc_constant(const teal_program *p, const cell *args, const ins *n, cell *out) {
    if (n->op == OP_PARAM || n->op == OP_LIT) {
        *out = r_value(p, args, n);
        return true;
    }
    const ins *a = p->code + n->a, *b = p->code + n->b;
    if (a->op != OP_LIT) return false;
    if (n->op == OP_CAST) {
        if (n->type.id != TEAL_DATE && !r_timestamp(n->type)) return false;
    } else if (n->op != OP_PLUS || !integral(n->type) || b->op != OP_LIT) return false;
    char buf[R_SCRATCH];
    cell rhs = n->b ? r_value(p, args, b) : (cell){0};
    return !r_eval_op(p, n, r_value(p, args, a), rhs, out, buf);
}

static selection extract(dc_guard *g, const input_filter *f, int id, const int *slots, bool conjunct) {
    const ins *code = g->p->code, *n = code + id;
    if (!id) return (selection){0, true, true};
    if (n->op == OP_AND || n->op == OP_OR) {
        bool nested = conjunct && n->op == OP_AND;
        selection a = extract(g, f, n->a, slots, nested);
        if (!a.safe) return n->op == OP_AND ? a : (selection){0};
        selection b = extract(g, f, n->b, slots, nested);
        if (n->op == OP_OR && (!a.id || !b.id || !b.safe)) return (selection){0, b.safe, false};
        int root = a.id ? a.id : b.id;
        if (a.id && b.id) {
            root = (int)++g->count;
            g->tests[root] = (dc_test){.op = n, .a = a.id, .b = b.id};
            if (conjunct && n->op == OP_OR && a.exact && b.exact) g->tests[root].conjunct = (uint16_t)id;
        }
        return (selection){root, b.safe, a.exact && b.exact};
    }
    bool invert = n->op == OP_NOT;
    if (invert) n = code + n->a;
    if (n->op == OP_EXISTS) return (selection){0, r_simple_exists(f->catalog, g->p, g->p->steps + n->val), false};
    if ((n->op < OP_EQ || n->op > OP_GE) && n->op != OP_LIKE) return (selection){0};
    const ins *a = code + n->a, *b = code + n->b;
    if (a->op != OP_FIELD) return (selection){0};
    dc_test test = {.op = n, .a = slots[a->val], .b = -1, .invert = invert};
    if (b->op == OP_FIELD) {
        test.b = slots[b->val];
        if (test.b < 0) return (selection){0, true, false};
    } else if (!dc_constant(f->program, f->args, f->program->code + n->b, &test.bound)) return (selection){0};
    if (test.a < 0) return (selection){0, true, false};
    int root = (int)++g->count;
    test.conjunct = conjunct ? (uint16_t)id : 0;
    g->tests[root] = test;
    return (selection){root, true, true};
}

/* Fold a disjunction of integer equalities over one field into a
 * relative bitmap. Keep the children intact for non-null proofs. */
static void combine_set(dc_guard *g, dc_test *test) {
    const dc_test *a = g->tests + test->a, *b = g->tests + test->b;
    if (!a->mask || !b->mask || a->word != b->word) return;
    if (a->bound.as.i > b->bound.as.i) {
        const dc_test *tmp = a;
        a = b;
        b = tmp;
    }
    uint64_t shift = (uint64_t)b->bound.as.i - (uint64_t)a->bound.as.i;
    if (shift >= 64 || b->mask > (UINT64_MAX >> shift)) return;
    test->word = a->word;
    test->bound = a->bound;
    test->mask = a->mask | (b->mask << shift);
}

void dc_prepare_guard(dc_guard *g, const input_filter *f, int first, const column_store *t) {
    int width = t->width;
    g->root = 0;
    g->count = 0;
    g->exact = false;
    g->local = false;
    g->safe = false;
    const input_filter *first_input = f;
    int slots[2 * TEAL_FIELDS];
    for (int i = 0; i < 2 * TEAL_FIELDS; i++) slots[i] = i >= first && i - first < width ? i - first : -1;
    for (; f; f = f->consumer) {
        const stage *s = f->step;
        g->p = f->program;
        selection filter = extract(g, f, s->filter, slots, true);
        if (first_input == f) g->safe = filter.safe;
        g->local = first_input == f;
        g->root = filter.id;
        g->exact = filter.exact;
        if (filter.id || !filter.safe || !f->consumer || f->consumer->step->outer) break;
        /* A forwarded stage projects only OP_FIELD instructions. Map
         * the next consumer's left slots back to this input. */
        int next[TEAL_FIELDS];
        for (unsigned j = 0; j < s->schema.count; j++) next[j] = slots[g->p->code[s->values[j]].val];
        for (unsigned j = 0; j < 2 * TEAL_FIELDS; j++) slots[j] = j < s->schema.count ? next[j] : -1;
    }
    for (unsigned i = 1; i <= g->count; i++) {
        dc_test *test = g->tests + i;
        const ins *n = test->op;
        if (n->op == OP_OR) combine_set(g, test);
        if (n->op == OP_AND && g->tests[test->b].mask && !g->tests[test->a].mask) {
            int tmp = test->a;
            test->a = test->b;
            test->b = tmp;
        }
        /* Adjacent bounds on one signed slot have the same NULL result.
         * Keep the original comparisons to preserve inclusive endpoints. */
        if (n->op == OP_AND) {
            const dc_test *lo = g->tests + test->a, *hi = g->tests + test->b;
            test->simple = lo->simple && hi->simple && lo->op->op == OP_GE &&
                           (hi->op->op == OP_LT || hi->op->op == OP_LE) && lo->a == hi->a && lo->b < 0 &&
                           hi->b < 0 && !lo->bound.is_null && !hi->bound.is_null && !lo->invert && !hi->invert;
        }
        if (n->op == OP_AND || n->op == OP_OR) continue;
        dtype a = g->p->code[n->a].type, b = g->p->code[n->b].type;
        /* Compile a literal bounded by two % wildcards once per scan. */
        if (n->op == OP_LIKE && test->b < 0 && !test->bound.is_null && test->bound.length >= 6 &&
            test->bound.as.text[0] == '%') {
            uint32_t end = 1;
            const char *s = test->bound.as.text;
            while (end < test->bound.length && s[end] != '%' && s[end] != '_') ++end;
            if (end >= 5 && end < test->bound.length && s[end] == '%') test->literal = end - 1;
        }
        if (test->b < 0 && (n->op == OP_EQ || n->op == OP_NE) && dc_coded(t, test->a)) {
            test->coded = true;
            test->word = dc_find_word(&t->dict, test->bound);
        }
        if (n->op == OP_EQ && !test->invert && test->b < 0 && !test->bound.is_null && integral(a) && integral(b)) {
            test->mask = 1;
            test->word = (uint32_t)test->a;
        }
        test->simple = (integral(a) && integral(b)) ||
                       (!r_wide_decimal(a) && r_same(a, b) &&
                        (a.id == TEAL_DATE || a.id == TEAL_TIMESTAMP || a.id == TEAL_DECIMAL));
    }
}

/* Check eight candidate byte positions at once. A zero-byte test
 * can have false positives, so confirm each hit against the full span. */
static const char *find_literal(cell text, const char *value, uint32_t len) {
    if (text.length < len) return NULL;
    const char *s = text.as.text;
    size_t n = text.length - len + 1;
    const uint64_t unit = UINT64_C(0x0101010101010101), high = unit * 128;
    uint64_t a = unit * (unsigned char)value[0], b = unit * (unsigned char)value[1];
    while (n >= 8) {
        uint64_t x, y;
        memcpy(&x, s, 8);
        memcpy(&y, s + 1, 8);
        x ^= a;
        y ^= b;
        uint64_t hits = ((x - unit) & ~x) & ((y - unit) & ~y) & high;
        while (hits) {
            unsigned k = (unsigned)__builtin_ctzll(hits) / 8;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            k = 7 - k;
#endif
            if (!memcmp(s + k, value, len)) return s + k + len;
            hits &= hits - 1;
        }
        s += 8;
        n -= 8;
    }
    for (size_t i = 0; i < n; ++i)
        if (s[i] == value[0] && !memcmp(s + i, value, len)) return s + i + len;
    return NULL;
}

/* Search one contiguous byte buffer instead of restarting a substring
 * search for each short value. A cross-row hit is not a match. Advance
 * by one byte in that case to avoid missing an overlapping candidate.
 * Confirm the full pattern only for rows containing the required literal. */
bool dc_like_block(const dc_guard *g, const column_store *t, const dc_block *block, uint8_t *keep) {
    if (!g->root || !g->exact || !block->count) return false;
    const dc_test *test = g->tests + g->root;
    if (!test->literal) return false;
    const dc_column *col = block->columns + test->a;
    if (!col->pool || col->index.has_null) return false;
    memset(keep, test->invert, block->count);
    const char *bytes = (const char *)col->pool->bytes;
    const uint32_t *ends = col->data;
    uint32_t n = ends[block->count - 1], pos = 0;
    /* For %literal% and %literal%literal%, the first occurrence leaves
     * the longest possible suffix. Never search beyond this row. The
     * full matcher still handles underscores, anchors and other forms. */
    const char *suffix = test->bound.as.text + 2 + test->literal;
    size_t tail = test->bound.length - 2 - test->literal;
    bool contains =
        tail >= 3 && suffix[tail - 1] == '%' && !memchr(suffix, '%', tail - 1) && !memchr(suffix, '_', tail - 1);
    size_t row = 0;
    while (pos < n) {
        cell rest = {.as.text = bytes + pos, .length = n - pos};
        const char *hit = find_literal(rest, test->bound.as.text + 1, test->literal);
        if (!hit) break;
        uint32_t end = (uint32_t)(hit - bytes);
        pos = end - test->literal;
        while (ends[row] <= pos) ++row;
        if (end <= ends[row]) {
            if (!tail) keep[row] = !test->invert;
            else if (contains) {
                cell after = {.as.text = hit, .length = ends[row] - end};
                keep[row] = (find_literal(after, suffix, (uint32_t)tail - 1) != NULL) != test->invert;
            } else keep[row] = dc_accept(g, g->root, t, block->columns, row);
            pos = ends[row];
        } else ++pos;
    }
    return true;
}

bool dc_accept(const dc_guard *g, int id, const column_store *t, const dc_column *cols, size_t i) {
    const dc_test *term = g->tests + id;
    const ins *n = term->op;
    if (term->mask) {
        const dc_column *col = cols + term->word;
        if (col->index.has_null && !present(col, i)) return !g->exact;
        uint64_t bit = (uint64_t)dc_number(col, i) - (uint64_t)term->bound.as.i;
        return bit < 64 && ((term->mask >> bit) & 1);
    }
    if (n->op == OP_AND && term->simple) {
        const dc_test *lo = g->tests + term->a, *hi = g->tests + term->b;
        const dc_column *col = cols + lo->a;
        if (col->index.has_null && !present(col, i)) return !g->exact;
        int64_t x = dc_number(col, i);
        return x >= lo->bound.as.i && (hi->op->op == OP_LE ? x <= hi->bound.as.i : x < hi->bound.as.i);
    }
    if (n->op == OP_AND) return dc_accept(g, term->a, t, cols, i) && dc_accept(g, term->b, t, cols, i);
    if (n->op == OP_OR) return dc_accept(g, term->a, t, cols, i) || dc_accept(g, term->b, t, cols, i);
    if (term->coded) {
        const dc_column *col = cols + term->a;
        if (term->bound.is_null || (col->index.has_null && !present(col, i))) return !g->exact;
        bool same = dc_code(col, i) == term->word;
        return (same == (n->op == OP_EQ)) != term->invert;
    }
    /* For exact integer, date and same-scale decimal comparisons the
     * guard has already proved that both operands use signed slots. */
    if (term->simple) {
        const dc_column *left = cols + term->a;
        if (left->index.has_null && !present(left, i)) return !g->exact;
        int64_t rhs;
        if (term->b < 0) {
            if (term->bound.is_null) return !g->exact;
            rhs = term->bound.as.i;
        } else {
            const dc_column *right = cols + term->b;
            if (right->index.has_null && !present(right, i)) return !g->exact;
            rhs = dc_number(right, i);
        }
        return dc_compare_i64(n->op, dc_number(left, i), rhs) != term->invert;
    }
    cell a = dc_read(t, cols + term->a, term->a, i);
    cell b = term->b < 0 ? term->bound : dc_read(t, cols + term->b, term->b, i);
    /* An unknown partial predicate can still require a later expression
     * to run. For a complete predicate only TRUE reaches the join. */
    if (a.is_null || b.is_null) return !g->exact;
    cell result;
    char scratch[R_SCRATCH];
    r_eval_op(g->p, n, a, b, &result, scratch);
    return (result.as.i != 0) != term->invert;
}

/* Compact the offsets in order. Every conjunct narrows the input to the
 * next one. Use the scalar guard for nullable inputs, disjunctions that
 * need three-valued logic and expressions with more complex coercions. */
size_t dc_filter_rows(const dc_guard *g, int id, const column_store *table, const dc_column *cols, uint16_t *rows,
                      size_t n) {
    if (!id || !n) return n;
    const dc_test *term = g->tests + id;
    if (term->op->op == OP_AND) {
        n = dc_filter_rows(g, term->a, table, cols, rows, n);
        return dc_filter_rows(g, term->b, table, cols, rows, n);
    }
    size_t m = 0;
    if (term->op->op == OP_OR) {
        const dc_test *a = g->tests + term->a, *b = g->tests + term->b;
        if (a->coded && b->coded && !a->bound.is_null && !b->bound.is_null && !a->invert && !b->invert &&
            a->a == b->a && a->op->op == OP_EQ && b->op->op == OP_EQ && !cols[a->a].index.has_null) {
            const dc_column *col = cols + a->a;
            for (size_t j = 0; j < n; j++) {
                uint16_t i = rows[j];
                uint32_t word = dc_code(col, i);
                rows[m] = i;
                m += (word == a->word) | (word == b->word);
            }
            return m;
        }
    }
    if (term->simple && !term->invert && !cols[term->a].index.has_null &&
        (term->b < 0 ? !term->bound.is_null : !cols[term->b].index.has_null)) {
        const dc_column *a = cols + term->a, *b = term->b < 0 ? NULL : cols + term->b;
        for (size_t j = 0; j < n; j++) {
            uint16_t i = rows[j];
            int64_t x = dc_number(a, i), y = b ? dc_number(b, i) : term->bound.as.i;
            rows[m] = i;
            m += dc_compare_i64(term->op->op, x, y);
        }
        return m;
    }
    for (size_t j = 0; j < n; j++)
        if (dc_accept(g, id, table, cols, rows[j])) rows[m++] = rows[j];
    return m;
}
