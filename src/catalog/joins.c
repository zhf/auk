#define _POSIX_C_SOURCE 200809L
#include "catalog/parser.h"

/* Bind connected comma lists to ordinary binary join stages. Preserve
 * original qualifiers across each projection. The full WHERE is still
 * evaluated, including any additional equalities or non-key predicates. */
typedef struct {
    uint16_t ref;
    char alias[TEAL_NAME], names[TEAL_FIELDS][TEAL_NAME];
    bool needed[TEAL_FIELDS];
    int slot[TEAL_FIELDS];
    unsigned count;
    int tests[8], ntests;
    bool bound;
} join_input;
typedef struct {
    int table, column;
} endpoint;
typedef struct {
    endpoint a, b;
} edge;
typedef struct {
    join_input tables[R_TABLES];
    edge edges[64];
    int count, nedge;
} graph;

static bool field_token(const graph *g, tok *tokens, int n, endpoint *out) {
    if (n != 1 && n != 3) return false;
    if (word(tokens[0], "true") || word(tokens[0], "false") || word(tokens[0], "null")) return false;
    char field[TEAL_NAME], alias[TEAL_NAME] = {0};
    if (!ident(tokens[n - 1]) || sql_copy_tok(tokens[n - 1], field, sizeof(field))) return false;
    if (n == 3 && (!ident(tokens[0]) || tokens[1].kind != '.' || sql_copy_tok(tokens[0], alias, sizeof(alias))))
        return false;
    int matches = 0;
    for (int i = 0; i < g->count; i++) {
        const join_input *t = g->tables + i;
        if (*alias && strcasecmp(t->alias, alias)) continue;
        for (unsigned j = 0; j < t->count; j++)
            if (!strcasecmp(t->names[j], field)) {
                *out = (endpoint){i, (int)j};
                matches++;
            }
    }
    return matches == 1;
}

/* A key under OR is safe only if every branch requires that same equality.
 * Parentheses isolate subqueries. Never infer a key inside a CASE arm. */
static uint64_t required_edges(graph *g, tok *t, int n, int depth) {
    if (n <= 0 || depth > R_DEPTH) return 0;
    for (int pass = 0; pass < 2; pass++) {
        int level = 0, cases = 0, first = 0;
        bool between = false;
        uint64_t mask = pass ? 0 : UINT64_MAX;
        for (int i = 0; i < n; i++) {
            if (t[i].kind == '(') {
                level++;
                continue;
            }
            if (t[i].kind == ')') {
                level--;
                continue;
            }
            if (level) continue;
            if (word(t[i], "case")) {
                cases++;
                continue;
            }
            if (word(t[i], "end") && cases) {
                cases--;
                continue;
            }
            if (cases) continue;
            if (word(t[i], "between")) between = true;
            if (between && word(t[i], "and")) {
                between = false;
                continue;
            }
            if (!word(t[i], pass ? "and" : "or")) continue;
            uint64_t part = required_edges(g, t + first, i - first, depth + 1);
            if (pass) mask |= part;
            else mask &= part;
            first = i + 1;
        }
        if (first) {
            uint64_t part = required_edges(g, t + first, n - first, depth + 1);
            return pass ? mask | part : mask & part;
        }
    }
    if (n >= 2 && t[0].kind == '(' && t[n - 1].kind == ')') return required_edges(g, t + 1, n - 2, depth + 1);
    if (n < 3 || n > 7) return 0;
    int eq = t[1].kind == '=' ? 1 : 3;
    endpoint a, b;
    if (eq >= n || t[eq].kind != '=' || !field_token(g, t, eq, &a) ||
        !field_token(g, t + eq + 1, n - eq - 1, &b) || a.table == b.table)
        return 0;
    if (a.table > b.table) {
        endpoint tmp = a;
        a = b;
        b = tmp;
    }
    for (int i = 0; i < g->nedge; i++) {
        edge e = g->edges[i];
        if (e.a.table == a.table && e.b.table == b.table && e.a.column == a.column && e.b.column == b.column)
            return UINT64_C(1) << i;
    }
    if (g->nedge == 64) return 0;
    g->edges[g->nedge] = (edge){a, b};
    return UINT64_C(1) << g->nedge++;
}

static void capture_input(parser *p, join_input *t, int side, uint16_t ref) {
    t->ref = ref;
    t->count = r_fields(p->plan, ref)->count;
    strcpy(t->alias, p->alias[side]);
    memcpy(t->names, p->names[side], sizeof(t->names));
    for (unsigned i = 0; i < t->count; i++) t->slot[i] = (int)i;
}

static bool crosses(const graph *g, edge e, int next, endpoint *left, endpoint *right) {
    if (e.a.table == next && g->tables[e.b.table].bound) {
        *left = e.b;
        *right = e.a;
        return true;
    }
    if (e.b.table == next && g->tables[e.a.table].bound) {
        *left = e.a;
        *right = e.b;
        return true;
    }
    return false;
}

/* Duplicate only simple, safe column predicates at the earliest
 * intermediate join that has the column. The final stage still checks
 * the complete predicate. Never push through a disjunction. */
static void local_test(parser *p, graph *g, int begin, int end) {
    tok *t = p->tokens + begin;
    int n = end - begin;
    if (n < 3) return;
    int op = t[1].kind == '.' ? 3 : 1;
    endpoint a;
    if (op >= n || !field_token(g, t, op, &a)) return;
    join_input *table = g->tables + a.table;
    if (table->ntests >= 8) return;
    dtype type = r_fields(p->plan, table->ref)->fields[a.column].type;
    int k = t[op].kind;
    if (k != '=' && k != NE && k != '<' && k != '>' && k != GE && k != LE && !word(t[op], "like")) return;
    int rhs = op + 1, length = n - rhs;
    if (length < 1) return;
    if (type.id == TEAL_TEXT && length == 1 && t[rhs].kind == STR) {
        /* Both operands have the same bytewise text semantics. */
    } else if (type.id == TEAL_DATE && length == 6 && word(t[rhs], "cast") && t[rhs + 1].kind == '(' &&
               t[rhs + 2].kind == STR && word(t[rhs + 3], "as") && word(t[rhs + 4], "date") &&
               t[rhs + 5].kind == ')') {
        char buf[32];
        cell v;
        if (sql_copy_tok(t[rhs + 2], buf, sizeof(buf)) || teal_datum_parse(type, buf, &v)) return;
    } else if ((type.id == TEAL_INTEGER || type.id == TEAL_BIGINT) && length == 1 && t[rhs].kind == NUM) {
        int64_t v;
        if (!teal_parse_i64(t[rhs].p, t[rhs].n, &v)) return;
    } else {
        endpoint b;
        if (!field_token(g, t + rhs, length, &b) || b.table != a.table ||
            !r_same(type, r_fields(p->plan, table->ref)->fields[b.column].type))
            return;
    }
    table->tests[table->ntests++] = begin;
}

static void collect_tests(parser *p, graph *g, int begin, int end) {
    int depth = 0, cases = 0, first = begin;
    bool between = false;
    for (int i = begin; i < end; i++) {
        tok t = p->tokens[i];
        if (t.kind == '(') depth++;
        if (t.kind == ')') depth--;
        if (depth) continue;
        if (word(t, "case")) cases++;
        if (word(t, "end") && cases) cases--;
        if (cases) continue;
        if (word(t, "or")) {
            for (int j = 0; j < g->count; j++) g->tables[j].ntests = 0;
            return;
        }
        if (word(t, "between")) between = true;
        if (word(t, "and")) {
            if (between) {
                between = false;
                continue;
            }
            local_test(p, g, first, i);
            first = i + 1;
        }
    }
    local_test(p, g, first, end);
}

static teal_status push_tests(parser *p, const join_input *rel) {
    int saved = p->at;
    p->filtering = true;
    for (int i = 0; i < rel->ntests; i++) {
        p->at = rel->tests[i];
        uint16_t id;
        TRY(sql_expr(p, 3, 0, &id));
        stage *s = p->s;
        if (s->filter) TRY(sql_node(p, (ins){.op = OP_AND, .a = s->filter, .b = id}, &s->filter));
        else s->filter = id;
    }
    p->filtering = false;
    p->at = saved;
    return TEAL_OK;
}

/* The current prefix is common to all candidate joins. Under uniform
 * keys, the estimated output per prefix row is build rows divided by
 * max(distinct probe keys, distinct build keys). Retain the established
 * ordering heuristic when the build-side estimate is unavailable. */
typedef struct {
    uint64_t rows, divisor;
    int column;
    bool filtered;
} join_cost;

static const source *graph_source(const parser *p, const graph *g, int table) {
    unsigned ref = g->tables[table].ref;
    return ref < R_SOURCE ? r_find(p->cat, p->plan->refs[ref - 1].name) : NULL;
}
static join_cost price_edge(const parser *p, const graph *g, endpoint left, endpoint right) {
    const source *r = graph_source(p, g, right.table);
    join_cost cost = {.rows = r && r->rows ? r->rows : UINT64_MAX,
                      .column = right.column,
                      .filtered = g->tables[right.table].ntests > 0};
    if (r && r->indexed_keys) cost.divisor = r->indexed_keys(r->store, right.column);
    if (cost.divisor) {
        const source *l = graph_source(p, g, left.table);
        if (l && l->indexed_keys) {
            size_t keys = l->indexed_keys(l->store, left.column);
            if (keys > cost.divisor) cost.divisor = keys;
        }
    }
    return cost;
}
static bool cheaper(join_cost candidate, join_cost best) {
    if (candidate.filtered != best.filtered) return candidate.filtered;
    if (candidate.divisor && best.divisor) {
        unsigned __int128 a = (unsigned __int128)candidate.rows * best.divisor;
        unsigned __int128 b = (unsigned __int128)best.rows * candidate.divisor;
        if (a != b) return a < b;
    }
    return candidate.column < best.column || (candidate.column == best.column && candidate.rows < best.rows);
}

static teal_status bind_graph(parser *p, graph *g, stage *input, int begin, int end, unsigned *width,
                              uint8_t *star_slots, bool *cross) {
    capture_input(p, g->tables, 0, input->left);
    g->count = 1;
    while (pop(p, ',')) {
        if (g->count >= R_TABLES) return TEAL_RESOURCE_LIMIT;
        uint16_t ref;
        TRY(sql_relation_id(p, 1, &ref));
        for (int i = 0; i < g->count; i++)
            if (!strcasecmp(g->tables[i].alias, p->alias[1]))
                return fail(p, TEAL_BINDING, "duplicate table alias");
        capture_input(p, &g->tables[g->count++], 1, ref);
    }
    if (!word(current(p), "where")) {
        if (g->count == 2 && duck(p)) {
            *cross = true;
            input->right = g->tables[1].ref;
            *width += g->tables[1].count;
            return TEAL_OK;
        }
        return fail(p, TEAL_BINDING, "comma join requires a WHERE equality");
    }
    int where = p->at + 1, stop = where, last = p->n, level = 0;
    bool in_filter = true, star = false;
    for (int i = where; i < p->n; i++) {
        tok t = p->tokens[i];
        if (!level && (t.kind == ')' || t.kind == ';' || word(t, "union"))) {
            last = i;
            break;
        }
        if (!level && (word(t, "group") || word(t, "having") || word(t, "order") || word(t, "limit") ||
                       word(t, "offset") || word(t, "qualify")))
            in_filter = false;
        if (in_filter) stop = i + 1;
        if (t.kind == '(') level++;
        else if (t.kind == ')') level--;
    }
    uint64_t mask = required_edges(g, p->tokens + where, stop - where, 0);
    /* A pair of inputs with no usable equality can be evaluated as a
     * Cartesian scan with its full WHERE expression. Keep the existing
     * guard for ambiguous OR joins and disconnected larger graphs. */
    if (g->count == 2 && duck(p) && !mask) {
        for (int i = where; i < stop; ++i)
            if (word(p->tokens[i], "or"))
                return fail(p, TEAL_BINDING, "use explicit CROSS JOIN for a disjunctive join");
        *cross = true;
        input->right = g->tables[1].ref;
        *width += g->tables[1].count;
        return TEAL_OK;
    }
    if (g->count > 2) collect_tests(p, g, where, stop);
    /* Keep all names referenced in this SELECT, including possible outer
     * references from its subqueries. Retain ambiguity for unqualified names. */
    level = 0;
    for (int i = begin; i < last; i++) {
        if (i == end) {
            i = where - 1;
            continue;
        }
        tok t = p->tokens[i];
        if (t.kind == '(') level++;
        if (t.kind == ')') level--;
        if (i < end && !level && t.kind == '*' && (i == begin || p->tokens[i - 1].kind == ',')) star = true;
        char col[TEAL_NAME];
        if (!ident(t) || sql_copy_tok(t, col, sizeof(col))) continue;
        for (int j = 0; j < g->count; j++) {
            join_input *table = g->tables + j;
            for (unsigned k = 0; k < table->count; k++)
                if (!strcasecmp(table->names[k], col)) table->needed[k] = true;
        }
    }
    int root = 0;
    uint64_t largest = 0;
    for (int i = 0; !star && i < g->count; i++) {
        uint16_t ref = g->tables[i].ref;
        if (ref >= R_SOURCE) continue;
        source *src = r_find(p->cat, p->plan->refs[ref - 1].name);
        if (src->rows > largest) {
            root = i;
            largest = src->rows;
        }
    }
    join_input *base = g->tables + root;
    base->bound = true;
    input->left = base->ref;
    strcpy(p->alias[0], base->alias);
    memcpy(p->names[0], base->names, sizeof(base->names));
    for (int step = 1; step < g->count; step++) {
        int next = -1, selected = -1;
        join_cost best = {0};
        endpoint a = {0}, b = {0};
        for (int i = 0; i < g->nedge; i++) {
            edge e = g->edges[i];
            if (!(mask & (UINT64_C(1) << i)) || g->tables[e.a.table].bound == g->tables[e.b.table].bound) continue;
            endpoint r = g->tables[e.a.table].bound ? e.b : e.a;
            endpoint l = g->tables[e.a.table].bound ? e.a : e.b;
            join_cost cost = price_edge(p, g, l, r);
            if (next < 0 || cheaper(cost, best)) {
                best = cost;
                next = r.table;
                selected = i;
                b = r;
                a = l;
            }
        }
        if (next < 0) return fail(p, TEAL_BINDING, "expected a connected equality join");
        join_input *t = g->tables + next;
        strcpy(p->alias[1], t->alias);
        memcpy(p->names[1], t->names, sizeof(t->names));
        input->right = t->ref;
        input->lkey = (uint8_t)g->tables[a.table].slot[a.column];
        input->rkey = (uint8_t)b.column;
        unsigned left = r_fields(p->plan, input->left)->count;
        if (step == g->count - 1) {
            *width = left + t->count;
            if (star) {
                if (*width > TEAL_FIELDS) return TEAL_RESOURCE_LIMIT;
                unsigned out = 0;
                for (int j = 0; j < g->count; j++)
                    for (unsigned k = 0; k < g->tables[j].count; k++)
                        star_slots[out++] = (uint8_t)(j == next ? (int)(left + k) : g->tables[j].slot[k]);
            }
            p->s = input;
            return TEAL_OK;
        }
        TRY(sql_start(p));
        stage *s = p->s;
        s->left = input->left;
        s->right = input->right;
        s->lkey = input->lkey;
        s->rkey = input->rkey;
        for (int i = 0; i < g->nedge; i++) {
            if (i == selected || !(mask & (UINT64_C(1) << i)) || !crosses(g, g->edges[i], next, &a, &b)) continue;
            uint16_t x, y, eq;
            TRY(sql_node(p, (ins){.op = OP_FIELD, .val = g->tables[a.table].slot[a.column]}, &x));
            TRY(sql_node(p, (ins){.op = OP_FIELD, .val = left + b.column}, &y));
            TRY(sql_node(p, (ins){.op = OP_EQ, .a = x, .b = y}, &eq));
            if (s->filter) TRY(sql_node(p, (ins){.op = OP_AND, .a = s->filter, .b = eq}, &s->filter));
            else s->filter = eq;
        }
        if (step == 1) TRY(push_tests(p, base));
        TRY(push_tests(p, t));
        t->bound = true;
        for (int j = 0; j < g->count; j++) {
            join_input *rel = g->tables + j;
            if (!rel->bound) continue;
            for (unsigned k = 0; k < rel->count; k++) {
                if (!star && !rel->needed[k]) continue;
                uint16_t id;
                TRY(sql_node(p, (ins){.op = OP_FIELD, .val = j == next ? (int)left + (int)k : rel->slot[k]}, &id));
                rel->slot[k] = (int)s->schema.count;
                TRY(sql_project(p, id, false));
                strcpy(p->origin[rel->slot[k]], rel->alias);
            }
        }
        s->hi = p->plan->nodes + 1;
        for (unsigned i = 0; i < s->schema.count; i++) strcpy(p->names[0][i], s->schema.fields[i].name);
        p->alias[0][0] = 0;
        input->left = R_SOURCE + p->plan->stages - 1;
    }
    return TEAL_BINDING;
}

/* An extra right-only ON condition belongs on the build side of a left
 * join. Applying it as a WHERE condition would drop unmatched left rows. */
teal_status sql_filter_right(parser *p, stage *input, unsigned width, bool *on) {
    uint32_t nodes = p->plan->nodes, bytes = p->plan->bytes;
    TRY(sql_start(p));
    stage *s = p->s;
    s->left = input->left;
    s->right = input->right;
    p->filtering = true;
    teal_status rc = sql_expr(p, 2, 0, &s->filter);
    p->filtering = false;
    TRY(rc);
    bool left = false, right = false;
    for (unsigned i = s->lo; i <= p->plan->nodes; ++i) {
        const ins *n = p->plan->code + i;
        if (n->op == OP_FIELD) {
            left |= n->val < width;
            right |= n->val >= width;
        }
    }
    if (left) {
        if (!duck(p) || !right)
            return fail(p, TEAL_BINDING, "additional ON condition must reference the build input");
        /* The full ON tree needs the probe row. Bind it in the join stage
         * and retain the leading equality for keyed candidate lookup. */
        *on = true;
        memset(p->plan->code + nodes + 1, 0, (p->plan->nodes - nodes) * sizeof(ins));
        memset(p->plan->literals + bytes, 0, p->plan->bytes - bytes);
        p->plan->nodes = nodes;
        p->plan->bytes = bytes;
        --p->plan->stages;
        *s = (stage){0};
        p->s = input;
        return TEAL_OK;
    }
    for (unsigned i = s->lo; i <= p->plan->nodes; i++) {
        ins *n = p->plan->code + i;
        if (n->op == OP_FIELD) {
            n->val -= width;
        } else if (n->op == OP_OUTER) return TEAL_BINDING;
    }
    s->left = input->right;
    s->right = 0;
    unsigned count = r_fields(p->plan, s->left)->count;
    for (unsigned i = 0; i < count; i++) {
        uint16_t id;
        TRY(sql_node(p, (ins){.op = OP_FIELD, .val = i}, &id));
        s->values[i] = id;
        s->schema.fields[i] = r_fields(p->plan, s->left)->fields[i];
    }
    s->schema.count = count;
    s->hi = p->plan->nodes + 1;
    input->right = R_SOURCE + p->plan->stages - 1;
    p->s = input;
    return TEAL_OK;
}

/* Retain the simple equijoin path, including right-only build filters
 * on LEFT JOIN. Parse other ON expressions with the normal expression
 * binder once the SELECT's dependencies are known. */
bool sql_equality_prefix(parser *p, stage *s, int width) {
    int save = p->at, a, b;
    teal_error *error = p->error;
    p->error = NULL;
    bool fields = !sql_field(p, &a) && pop(p, '=') && !sql_field(p, &b);
    p->error = error;
    tok t = current(p);
    if (!fields || (a < width) == (b < width) ||
        (t.kind && t.kind != ')' && t.kind != ';' && !sql_clause(t) && !(s->outer && word(t, "and")))) {
        p->at = save;
        return false;
    }
    s->lkey = (uint8_t)(a < width ? a : b);
    s->rkey = (uint8_t)((a < width ? b : a) - width);
    return true;
}

void sql_reverse_join(parser *p, stage *s, uint8_t *slots, unsigned left, unsigned total) {
    uint16_t ref = s->left;
    s->left = s->right;
    s->right = ref;
    char temp[TEAL_NAME];
    for (int i = -1; i < TEAL_FIELDS; i++) {
        char *a = i < 0 ? p->alias[0] : p->names[0][i];
        char *b = i < 0 ? p->alias[1] : p->names[1][i];
        memcpy(temp, a, sizeof(temp));
        memcpy(a, b, sizeof(temp));
        memcpy(b, temp, sizeof(temp));
    }
    for (unsigned i = 0; i < total && i < TEAL_FIELDS; i++)
        slots[i] = (uint8_t)(i < left ? total - left + i : i - left);
}

teal_status sql_bind_on(parser *p, join_clause *join) {
    stage *s = p->s;
    p->filtering = true;
    TRY(sql_expr(p, 1, 0, &join->predicate));
    TRY(sql_condition_type(p, &join->predicate));
    p->filtering = false;
    /* A leading equality between inputs can still use the hash join.
     * The ON expression runs on its candidates before NULL extension. */
    const ins *code = p->plan->code, *n = code + join->predicate;
    while (n->op == OP_AND) n = code + n->a;
    const ins *a = code + n->a, *b = code + n->b;
    int width = (int)r_fields(p->plan, s->left)->count;
    if (n->op == OP_EQ && a->op == OP_FIELD && b->op == OP_FIELD && (a->val < width) != (b->val < width) &&
        (r_same(a->type, b->type) || (r_integer(a->type) && r_integer(b->type)))) {
        s->lkey = (uint8_t)(a->val < width ? a->val : b->val);
        s->rkey = (uint8_t)((a->val < width ? b->val : a->val) - width);
        if (join->predicate == n - code) join->predicate = 0;
    } else join->nested = 1;
    return TEAL_OK;
}

teal_status sql_join_list(parser *p, stage *s, int begin, int end, unsigned *width, uint8_t *slots, bool *cross) {
    graph *g = calloc(1, sizeof(*g));
    if (!g) return TEAL_NO_MEMORY;
    teal_status rc = bind_graph(p, g, s, begin, end, width, slots, cross);
    free(g);
    return rc;
}
