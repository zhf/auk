#include "expr.h"
#include "integer.h"
#include "lex.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct {
    tok qualifier;
    tok name;
} field;

typedef struct {
    teal_node nodes[TEAL_EXPR_MAX + 1];
    tok locations[TEAL_EXPR_MAX + 1];
    field fields[TEAL_EXPR_MAX + 1];
    uint8_t used;
} expr_tree;

typedef struct {
    const char *sql, *cursor, *end;
    tok current;
    teal_error *error;
    expr_tree *tree;
    teal_dialect dialect;
    int numbered;
    bool in_expression, memory_failure;
} parser;

typedef struct {
    teal_aggregate aggregate;
    field argument;
} aggregate_expr;

typedef struct {
    field column;
    tok divisor;
} key_expr;

typedef struct {
    key_expr projection, group, order;
    aggregate_expr aggregates[TEAL_MAX_COLUMNS];
    aggregate_expr having;
    tok threshold;
    size_t aggregate_count;
    field fields[TEAL_MAX_COLUMNS];
    size_t field_count;
    field tie;
    tok limit;
    tok table, alias, lookup, right_alias;
    field on[2];
    field keys[2];
    tok bounds[2];
    query_kind kind;
    teal_comparison comparison;
    uint8_t roots[TEAL_MAX_COLUMNS], predicate;
    bool descending, tie_descending, nulls_first, explicit_nulls, left_join;
} query;

static void advance(parser *p) {
    p->cursor = sql_token(&p->current, p->cursor, p->end, p->dialect, false, !p->in_expression);
}

static bool fail(parser *p, tok at, const char *message) {
    if (p->error) {
        p->error->message = message;
        p->error->offset = (size_t)(at.p - p->sql);
    }
    return false;
}

static bool expect(parser *p, int kind, const char *message) {
    if (p->current.kind != kind) return fail(p, p->current, message);
    advance(p);
    return true;
}

static bool keyword(parser *p, const char *name, const char *message) {
    if (!word(p->current, name)) return fail(p, p->current, message);
    advance(p);
    return true;
}

static bool take(parser *p, const char *name) {
    if (!word(p->current, name)) return false;
    advance(p);
    return true;
}

static bool parse_field(parser *p, field *f) {
    f->name = p->current;
    if (!expect(p, ID, "expected column name")) return false;
    if (p->current.kind != '.') return true;
    advance(p);
    f->qualifier = f->name;
    f->name = p->current;
    return expect(p, ID, "expected column after '.'");
}

/* Recognize and consume a supported aggregate name once. A cast of an
 * ordinary expression must leave the cursor untouched for primary(). */
static teal_aggregate take_aggregate(parser *p) {
    if (word(p->current, "cast")) {
        parser look = *p;
        advance(&look);
        if (look.current.kind != '(') return 0;
        advance(&look);
        if (!take(&look, "sum")) return 0;
        *p = look;
        return TEAL_SUM_AMOUNT;
    }
    if (take(p, "sum")) return TEAL_SUM_DOUBLE;
    if (take(p, "count")) return TEAL_COUNT_AMOUNT;
    if (take(p, "min")) return TEAL_MIN_AMOUNT;
    if (take(p, "max")) return TEAL_MAX_AMOUNT;
    if (take(p, "avg")) return TEAL_AVG_AMOUNT;
    return 0;
}

static bool parse_aggregate(parser *p, aggregate_expr *a, teal_aggregate op) {
    if (!op) return fail(p, p->current, "expected aggregate function");
    a->aggregate = op;
    if (!expect(p, '(', "expected '(' after aggregate")) return false;
    if (op == TEAL_COUNT_AMOUNT && p->current.kind == '*') {
        a->aggregate = TEAL_COUNT_ALL;
        advance(p);
    } else if (!parse_field(p, &a->argument)) return false;
    if (!expect(p, ')', "expected ')' after aggregate argument")) return false;
    if (op == TEAL_SUM_AMOUNT)
        return keyword(p, "as", "expected AS") && keyword(p, "bigint", "expected BIGINT") &&
               expect(p, ')', "expected ')' after BIGINT");
    if (op == TEAL_SUM_DOUBLE && p->current.kind == DCOLON) {
        advance(p);
        a->aggregate = TEAL_SUM_AMOUNT;
        return keyword(p, "bigint", "expected BIGINT");
    }
    return true;
}

static bool aggregates(parser *p, query *q, teal_aggregate op, query_kind kind) {
    q->kind = kind;
    for (;;) {
        if (q->aggregate_count == (size_t)TEAL_MAX_COLUMNS - (kind == GROUPED))
            return fail(p, p->current,
                        kind == GROUPED ? "at most three aggregates per group" : "at most four scalar aggregates");
        if (!parse_aggregate(p, &q->aggregates[q->aggregate_count++], op)) return false;
        if (p->current.kind != ',') return true;
        advance(p);
        op = take_aggregate(p);
    }
}

static bool parse_key(parser *p, key_expr *expr) {
    if (!parse_field(p, &expr->column)) return false;
    if (p->current.kind == '%') {
        advance(p);
        expr->divisor = p->current;
        if (!expect(p, NUM, "expected positive integer divisor")) return false;
    }
    return true;
}

static uint8_t node(parser *p, tok at, teal_node n) {
    expr_tree *tree = p->tree;
    if (tree->used == TEAL_EXPR_MAX) {
        fail(p, at, "expression exceeds node limit");
        return 0;
    }
    uint8_t i = ++tree->used;
    tree->nodes[i] = n;
    tree->locations[i] = at;
    return i;
}

static uint8_t expression(parser *p, int precedence, unsigned depth);

static uint8_t primary(parser *p, unsigned depth) {
    tok t = p->current;
    if (t.kind == '(') {
        advance(p);
        uint8_t child = expression(p, 1, depth + 1);
        if (!child || !expect(p, ')', "expected ')' after expression")) return 0;
        return child;
    }
    if (t.kind == '-' || word(t, "not")) {
        advance(p);
        if (t.kind == '-' && p->current.kind == NUM) {
            tok digits = p->current;
            if (t.p + 1 != digits.p) {
                fail(p, t, "expected digits immediately after minus sign");
                return 0;
            }
            teal_integer num = {.negative = true};
            for (size_t j = 0; j < digits.n; ++j)
                if (!teal_integer_push(&num, digits.p[j])) {
                    fail(p, t, "integer literal outside BIGINT range");
                    return 0;
                }
            advance(p);
            return node(p, t, (teal_node){.op = EX_INTEGER, .integer = teal_integer_value(num)});
        }
        uint8_t a = expression(p, t.kind == '-' ? 7 : 3, depth + 1);
        return a ? node(p, t, (teal_node){.op = t.kind == '-' ? EX_NEG : EX_NOT, .a = a}) : 0;
    }
    if (t.kind == NUM) {
        int64_t value;
        if (!teal_parse_i64(t.p, t.n, &value)) {
            fail(p, t, "integer literal outside BIGINT range");
            return 0;
        }
        advance(p);
        return node(p, t, (teal_node){.op = EX_INTEGER, .integer = value});
    }
    if (t.kind == APPROX) {
        double value;
        if (!parse_real(t.p, t.n, &value)) {
            fail(p, t, "invalid DOUBLE literal");
            return 0;
        }
        advance(p);
        return node(p, t, (teal_node){.op = EX_REAL, .real = value});
    }
    if (t.kind == STR || word(t, "date") || word(t, "timestamp")) {
        teal_opcode op = t.kind == STR ? EX_TEXT : word(t, "date") ? EX_DATE : EX_TIMESTAMP;
        if (t.kind != STR) advance(p);
        tok literal = p->current;
        if (!expect(p, STR, "expected quoted literal")) return 0;
        return node(p, literal, (teal_node){.op = op});
    }
    if (take(p, "null")) return node(p, t, (teal_node){.op = EX_NULL});
    if (take(p, "true") || take(p, "false"))
        return node(p, t, (teal_node){.op = EX_BOOL, .integer = word(t, "true")});
    if (take(p, "coalesce")) {
        if (!expect(p, '(', "expected '(' after COALESCE")) return 0;
        uint8_t a = expression(p, 1, depth + 1);
        if (!a || !expect(p, ',', "expected second COALESCE argument")) return 0;
        uint8_t b = expression(p, 1, depth + 1);
        if (!b || !expect(p, ')', "expected ')' after COALESCE")) return 0;
        return node(p, t, (teal_node){.op = EX_COALESCE, .a = a, .b = b});
    }
    if (take(p, "case")) {
        if (!keyword(p, "when", "expected WHEN")) return 0;
        uint8_t a = expression(p, 1, depth + 1);
        if (!a || !keyword(p, "then", "expected THEN")) return 0;
        uint8_t b = expression(p, 1, depth + 1);
        if (!b) return 0;
        uint8_t c = take(p, "else") ? expression(p, 1, depth + 1) : node(p, t, (teal_node){.op = EX_NULL});
        if (!c || !keyword(p, "end", "expected END")) return 0;
        return node(p, t, (teal_node){.op = EX_CASE, .a = a, .b = b, .c = c});
    }
    if (take(p, "cast")) {
        if (!expect(p, '(', "expected '(' after CAST")) return 0;
        uint8_t a = expression(p, 1, depth + 1);
        if (!a || !keyword(p, "as", "expected AS")) return 0;
        teal_opcode op;
        if (take(p, "double")) {
            take(p, "precision");
            op = EX_DOUBLE;
        } else if (take(p, "boolean")) op = EX_BOOLEAN;
        else if (take(p, "bigint")) op = EX_BIGINT;
        else {
            fail(p, p->current, "expected BIGINT, BOOLEAN or DOUBLE");
            return 0;
        }
        if (!expect(p, ')', "expected ')' after CAST")) return 0;
        return node(p, t, (teal_node){.op = op, .a = a});
    }
    field f = {0};
    if (!parse_field(p, &f)) return 0;
    uint8_t id = node(p, t, (teal_node){.op = EX_FIELD});
    p->tree->fields[id] = f;
    return id;
}

static int operator_level(tok t, teal_opcode *op) {
    if (word(t, "or")) {
        *op = EX_OR;
        return 1;
    }
    if (word(t, "and")) {
        *op = EX_AND;
        return 2;
    }
    if (word(t, "is")) {
        *op = EX_IS_NULL;
        return 4;
    }
    teal_comparison cmp = sql_comparison(t.kind);
    if (cmp) {
        *op = (teal_opcode)(EX_EQ + cmp - CMP_EQ);
        return 4;
    }
    switch (t.kind) {
    case '+': *op = EX_ADD; return 5;
    case '-': *op = EX_SUB; return 5;
    case '*': *op = EX_MUL; return 6;
    case '/': *op = EX_DIV; return 6;
    case '%': *op = EX_MOD; return 6;
    default: return 0;
    }
}

static uint8_t expression(parser *p, int precedence, unsigned depth) {
    if (depth > TEAL_EXPR_DEPTH) {
        fail(p, p->current, "expression nesting limit exceeded");
        return 0;
    }
    uint8_t a = primary(p, depth);
    while (a) {
        tok t = p->current;
        teal_opcode op = EX_NULL;
        int level = operator_level(t, &op);
        if (level < precedence) break;
        advance(p);
        uint8_t b = 0;
        if (op == EX_IS_NULL) {
            if (take(p, "not")) op = EX_IS_NOT_NULL;
            if (!keyword(p, "null", "expected NULL after IS")) return 0;
        } else {
            b = expression(p, level + 1, depth + 1);
            if (!b) return 0;
        }
        a = node(p, t, (teal_node){.op = op, .a = a, .b = b});
    }
    return a;
}

static uint8_t parse_expr(parser *p) {
    p->in_expression = true;
    uint8_t result = expression(p, 1, 0);
    p->in_expression = false;
    return result;
}

static bool parse_projection(parser *p, query *q) {
    teal_aggregate op = take_aggregate(p);
    if (op) return aggregates(p, q, op, SCALAR);

    /* A grouped select starts with a key, then an aggregate. Look ahead
     * without consuming expressions that happen to start with a column. */
    parser look = *p;
    look.error = NULL;
    key_expr key = {0};
    if (p->current.kind == ID && parse_key(&look, &key) && look.current.kind == ',') {
        advance(&look);
        op = take_aggregate(&look);
        if (op) {
            look.error = p->error;
            *p = look;
            q->projection = key;
            return aggregates(p, q, op, GROUPED);
        }
    }
    q->kind = JOIN_ROWS;
    for (;;) {
        if (q->field_count == TEAL_MAX_COLUMNS) return fail(p, p->current, "at most four columns");
        uint8_t id = parse_expr(p);
        if (!id) return false;
        q->roots[q->field_count] = id;
        if (p->tree->nodes[id].op == EX_FIELD) q->fields[q->field_count] = p->tree->fields[id];
        else q->kind = PROJECT;
        ++q->field_count;
        if (p->current.kind != ',') return true;
        advance(p);
    }
}

static bool parse_alias(parser *p, tok *alias) {
    if (!take(p, "as") && (p->current.kind != ID || word(p->current, "inner") || word(p->current, "left") ||
                           word(p->current, "join") || word(p->current, "on") || word(p->current, "where") ||
                           word(p->current, "group") || word(p->current, "order") || word(p->current, "having") ||
                           word(p->current, "limit")))
        return true;
    *alias = p->current;
    return expect(p, ID, "expected table alias");
}

static bool parse_from(parser *p, query *q) {
    q->table = p->current;
    if (!expect(p, ID, "expected a table") || !parse_alias(p, &q->alias)) return false;
    q->left_join = take(p, "left");
    if (q->left_join) take(p, "outer");
    else if (!take(p, "inner") && !word(p->current, "join")) {
        if (q->kind == JOIN_ROWS) q->kind = q->field_count == 1 ? PROJECT : TOP_K;
        return true;
    }
    if (!keyword(p, "join", "expected JOIN")) return false;
    q->lookup = p->current;
    if (q->kind == SCALAR) q->kind = JOIN_AGG;
    return expect(p, ID, "expected lookup table") && parse_alias(p, &q->right_alias) &&
           keyword(p, "on", "expected ON") && parse_field(p, &q->on[0]) && expect(p, '=', "expected '='") &&
           parse_field(p, &q->on[1]);
}

static bool parse_value(parser *p, tok *out) {
    tok t = p->current;
    if (t.kind != '?' && t.kind != NUM) return fail(p, t, "expected a parameter or signed integer");
    if (t.kind == '?') {
        if (t.p[0] == '$') {
            if (p->numbered < 0 || t.n != 2 || t.p[1] != '1' + p->numbered)
                return fail(p, t, "expected consecutive parameters starting at $1");
            ++p->numbered;
        } else if (p->numbered > 0) {
            return fail(p, t, "cannot mix parameter styles");
        } else {
            p->numbered = -1; /* Anonymous parameters exclude numbered ones. */
        }
    }
    *out = t;
    advance(p);
    return true;
}

/* Commit the lookahead only once a parameter or a complete range prefix
 * selects this grammar. Ordinary comparisons still use the expression parser. */
static bool parse_range(parser *p, query *q) {
    parser scan = *p;
    scan.error = NULL;
    field lo = {0}, hi = {0};
    if (!parse_field(&scan, &lo) || scan.current.kind != GE) return true;
    advance(&scan);
    tok lower = scan.current;
    if (lower.kind == '?') {
        scan.error = p->error;
        if (!parse_value(&scan, &lower) || !keyword(&scan, "and", "expected AND") || !parse_field(&scan, &hi))
            return false;
    } else {
        if (lower.kind != NUM || !word(lo.name, "event_id")) return true;
        advance(&scan);
        if (!take(&scan, "and") || !parse_field(&scan, &hi) || !word(hi.name, "event_id") ||
            scan.current.kind != '<')
            return true;
        scan.error = p->error;
    }
    q->keys[0] = lo;
    q->keys[1] = hi;
    q->bounds[0] = lower;
    *p = scan;
    return expect(p, '<', "expected '<'") && parse_value(p, &q->bounds[1]);
}

static bool descending(parser *p) {
    if (take(p, "desc")) return true;
    take(p, "asc");
    return false;
}

static bool parse_order(parser *p, query *q) {
    if (!keyword(p, "order", "expected ORDER BY") || !keyword(p, "by", "expected BY") || !parse_key(p, &q->order))
        return false;
    q->descending = descending(p);
    if (take(p, "nulls")) {
        q->explicit_nulls = true;
        q->nulls_first = take(p, "first");
        if (!q->nulls_first && !keyword(p, "last", "expected FIRST or LAST")) return false;
    }
    if (q->kind == TOP_K && p->current.kind == ',') {
        advance(p);
        if (!parse_field(p, &q->tie)) return false;
        q->tie_descending = descending(p);
    }
    return true;
}

static bool parse_having(parser *p, query *q) {
    if (!parse_aggregate(p, &q->having, take_aggregate(p))) return false;
    q->comparison = sql_comparison(p->current.kind);
    if (!q->comparison) return fail(p, p->current, "expected a comparison after HAVING aggregate");
    advance(p);
    return parse_value(p, &q->threshold);
}

static bool parse_query(parser *p, query *q) {
    advance(p);
    if (!keyword(p, "select", "expected SELECT") || !parse_projection(p, q) ||
        !keyword(p, "from", "expected FROM") || !parse_from(p, q))
        return false;
    if (take(p, "where")) {
        if (!parse_range(p, q)) return false;
        bool range = q->keys[0].name.p != NULL;
        if (!range || take(p, "and")) {
            /* A leading range cannot be pushed below an unparenthesized OR. */
            p->in_expression = true;
            q->predicate = expression(p, range ? 2 : 1, 0);
            p->in_expression = false;
            if (!q->predicate) return false;
        }
        if (q->kind == TOP_K && !word(p->current, "order")) q->kind = PROJECT;
    }
    if (q->kind == GROUPED) {
        if (!keyword(p, "group", "expected GROUP BY") || !keyword(p, "by", "expected BY") ||
            !parse_key(p, &q->group))
            return false;
        if (take(p, "having") && !parse_having(p, q)) return false;
        if (word(p->current, "order") && !parse_order(p, q)) return false;
    } else if (q->kind == TOP_K) {
        if (!parse_order(p, q) || !keyword(p, "limit", "expected LIMIT") || !parse_value(p, &q->limit))
            return false;
    }
    if (p->current.kind == ';') advance(p);
    return p->current.kind == 0 || fail(p, p->current, "unexpected trailing input");
}

static bool same_name(tok a, tok b) { return a.p && b.p && a.n == b.n && !strncasecmp(a.p, b.p, a.n); }

static bool resolve(parser *p, const query *q, field f, field_id *out) {
    bool right = false;
    if (!f.qualifier.p) {
        if (q->lookup.p) return fail(p, f.name, "ambiguous column, qualify with the table or alias");
    } else if (!same_name(f.qualifier, q->alias.p ? q->alias : q->table)) {
        if (!same_name(f.qualifier, q->right_alias.p ? q->right_alias : q->lookup))
            return fail(p, f.qualifier, "unknown table or alias");
        right = true;
    }
    if (word(f.name, "event_id")) *out = right ? LOOKUP_ID : EVENT_ID;
    else if (word(f.name, "amount")) *out = right ? LOOKUP_AMOUNT : EVENT_AMOUNT;
    else return fail(p, f.name, "unknown column");
    return true;
}

static bool bind_filter(parser *p, const query *q, teal_statement *s) {
    if (!q->keys[0].name.p) return true;
    s->filtered = true;
    if (q->bounds[0].kind != q->bounds[1].kind)
        return fail(p, q->bounds[1], "cannot mix a literal and a placeholder");
    s->parameters = q->bounds[0].kind == '?' ? 2 : 0;
    for (size_t i = 0; i < 2; ++i) {
        field_id id;
        if (!resolve(p, q, q->keys[i], &id)) return false;
        if (id != EVENT_ID) return fail(p, q->keys[i].name, "expected events.event_id filter");
        tok bound = q->bounds[i];
        if (!s->parameters && !teal_parse_i64(bound.p, bound.n, &s->bounds[i]))
            return fail(p, bound, "integer literal outside BIGINT range");
    }
    return true;
}

static bool bind_group(parser *p, const query *q, teal_statement *s) {
    const key_expr clauses[] = {q->projection, q->group, q->order};
    for (size_t i = 0; i < 3; ++i) {
        field f = clauses[i].column;
        if (!f.name.p) continue;
        field_id id;
        if (!resolve(p, q, f, &id)) return false;
        int64_t divisor = 0;
        tok n = clauses[i].divisor;
        if (n.p && (!teal_parse_i64(n.p, n.n, &divisor) || divisor <= 0))
            return fail(p, n, "divisor must be a positive BIGINT");
        if (i == 0) {
            s->group_field = id;
            s->divisor = divisor;
        } else if (id != s->group_field || divisor != s->divisor) {
            return fail(p, f.name, "expected the selected grouping expression");
        }
    }
    return true;
}

static bool bind_top(parser *p, const query *q, teal_statement *s) {
    if (q->field_count != 2 || s->projection[0] != EVENT_ID || s->projection[1] != EVENT_AMOUNT)
        return fail(p, q->fields[0].name, "expected event_id, amount");
    field_id id;
    if (!resolve(p, q, q->order.column, &id)) return false;
    if (id != EVENT_AMOUNT || q->order.divisor.p) return fail(p, q->order.column.name, "expected ORDER BY amount");
    if (q->tie.name.p) {
        if (!resolve(p, q, q->tie, &id)) return false;
        if (id != EVENT_ID) return fail(p, q->tie.name, "expected event_id as tie breaker");
    }
    s->tie_descending = q->tie_descending;
    s->tie_nulls_first = q->tie_descending && p->dialect == TEAL_POSTGRES_18;
    if (q->limit.kind == '?') {
        ++s->parameters;
        s->limit_parameter = true;
    } else if (!teal_parse_i64(q->limit.p, q->limit.n, &s->limit) || s->limit < 0) {
        return fail(p, q->limit, "LIMIT must be a nonnegative BIGINT");
    }
    return true;
}

static teal_type field_type(const teal_statement *s, field_id id) {
    if (id == EVENT_AMOUNT) return s->plan.table->amount_type;
    if (id == LOOKUP_AMOUNT) return s->lookup->amount_type;
    return TEAL_BIGINT;
}

static bool literal_value(parser *p, teal_statement *s, teal_node *n, tok t) {
    size_t length = t.n - 2;
    const char *data = t.p + 1;
    if (n->op != EX_TEXT) {
        teal_type type = n->op == EX_DATE ? TEAL_DATE : TEAL_TIMESTAMP;
        if (teal_parse_temporal(type, data, length, &n->integer) != TEAL_OK)
            return fail(p, t, "invalid calendar literal");
        return true;
    }
    if (length > 2 * TEAL_MAX_TEXT) return fail(p, t, "text literal too long");
    char *copy = malloc(length + 1);
    if (!copy) {
        p->memory_failure = true;
        return false;
    }
    size_t used = 0;
    for (size_t j = 0; j < length; ++j) {
        copy[used++] = data[j];
        if (data[j] == 39) ++j;
    }
    teal_status rc =
        teal_valid_text(copy, used) ? teal_save_text(&s->texts, copy, used, SIZE_MAX, &n->integer) : TEAL_INVALID;
    free(copy);
    if (rc == TEAL_NO_MEMORY) {
        p->memory_failure = true;
        return false;
    }
    return rc == TEAL_OK || fail(p, t, "invalid UTF-8 or oversized literal");
}

static bool bind_query(parser *p, const query *q, const teal_table *lookup, teal_statement *s) {
    if (!word(q->table, "events")) return fail(p, q->table, "expected table events");
    if (q->lookup.p) {
        if (!word(q->lookup, "lookup")) return fail(p, q->lookup, "expected table lookup");
        if (!lookup) return fail(p, q->lookup, "missing lookup input");
        if (same_name(q->alias.p ? q->alias : q->table, q->right_alias.p ? q->right_alias : q->lookup))
            return fail(p, q->lookup, "duplicate table alias");
        field_id a, b;
        if (!resolve(p, q, q->on[0], &a) || !resolve(p, q, q->on[1], &b)) return false;
        if (!((a == EVENT_ID && b == LOOKUP_ID) || (a == LOOKUP_ID && b == EVENT_ID)))
            return fail(p, q->on[0].name, "expected events.event_id = lookup.event_id");
        s->lookup = lookup;
        s->left_join = q->left_join;
    } else if (lookup) {
        return fail(p, q->table, "unused lookup input");
    }
    s->kind = q->kind;
    s->aggregate_count = q->aggregate_count;
    s->aggregate_field = EVENT_AMOUNT;
    bool have_field = false;
    s->comparison = q->comparison;
    for (size_t i = 0; i < q->aggregate_count + (q->comparison != CMP_NONE); ++i) {
        bool predicate = i == q->aggregate_count;
        aggregate_expr a = predicate ? q->having : q->aggregates[i];
        if (predicate && a.aggregate == TEAL_AVG_AMOUNT)
            return fail(p, a.argument.name, "HAVING requires a BIGINT aggregate");
        if (predicate) s->having = a.aggregate;
        else s->aggregates[i] = a.aggregate;
        s->aggregate_mask |= TEAL_AGG_BIT(a.aggregate);
        if (a.aggregate == TEAL_COUNT_ALL) continue;
        field_id id;
        if (!resolve(p, q, a.argument, &id)) return false;
        if (!s->lookup && id != EVENT_AMOUNT) return fail(p, a.argument.name, "expected aggregate column amount");
        teal_type type = field_type(s, id);
        if (a.aggregate == TEAL_SUM_DOUBLE && type != TEAL_DOUBLE)
            return fail(p, a.argument.name, "BIGINT sums require an explicit cast");
        if (a.aggregate == TEAL_SUM_AMOUNT && type != TEAL_BIGINT)
            return fail(p, a.argument.name, "casted sum requires a BIGINT argument");
        if (a.aggregate == TEAL_AVG_AMOUNT && type >= TEAL_BOOLEAN)
            return fail(p, a.argument.name, "AVG requires a numeric argument");
        if (p->dialect == TEAL_POSTGRES_18 && type == TEAL_BIGINT && a.aggregate == TEAL_AVG_AMOUNT)
            return fail(p, a.argument.name, "PostgreSQL AVG(BIGINT) requires unsupported NUMERIC");
        if (p->dialect == TEAL_POSTGRES_18 && type == TEAL_BOOLEAN &&
            (a.aggregate == TEAL_MIN_AMOUNT || a.aggregate == TEAL_MAX_AMOUNT))
            return fail(p, a.argument.name, "PostgreSQL MIN and MAX do not accept BOOLEAN");
        if (predicate && type != TEAL_BIGINT && a.aggregate != TEAL_COUNT_AMOUNT)
            return fail(p, a.argument.name, "HAVING requires a BIGINT aggregate");
        if (type == TEAL_DOUBLE && (a.aggregate == TEAL_AVG_AMOUNT || a.aggregate == TEAL_SUM_DOUBLE))
            s->aggregate_mask |= TEAL_FLOATING_SUM;
        if (type == TEAL_TEXT && (a.aggregate == TEAL_MIN_AMOUNT || a.aggregate == TEAL_MAX_AMOUNT))
            s->aggregate_mask |= TEAL_TEXT_EXTREMA;
        if (have_field && id != s->aggregate_field)
            return fail(p, a.argument.name, "aggregates must reference the same column");
        have_field = true;
        s->aggregate_field = id;
    }
    if (!bind_filter(p, q, s)) return false;
    if (q->comparison != CMP_NONE) {
        if (q->threshold.kind == '?') {
            ++s->parameters;
            s->threshold_parameter = true;
        } else if (!teal_parse_i64(q->threshold.p, q->threshold.n, &s->threshold)) {
            return fail(p, q->threshold, "HAVING threshold outside BIGINT range");
        }
    }
    s->descending = q->descending;
    s->nulls_first = q->explicit_nulls ? q->nulls_first : q->descending && p->dialect == TEAL_POSTGRES_18;
    if (q->kind == PROJECT || q->predicate) {
        expr_tree *tree = p->tree;
        for (size_t i = 1; i <= tree->used; ++i) {
            teal_node *n = &tree->nodes[i];
            if (n->op == EX_FIELD) {
                field_id column;
                if (!resolve(p, q, tree->fields[i], &column)) return false;
                n->integer = column;
                n->type = field_type(s, column);
            }
            if ((n->op == EX_TEXT || n->op == EX_DATE || n->op == EX_TIMESTAMP) &&
                !literal_value(p, s, n, tree->locations[i]))
                return false;
            if (!teal_infer(tree->nodes, i, p->dialect))
                return fail(p, tree->locations[i], "incompatible expression types");
        }
        if (q->predicate && tree->nodes[q->predicate].type != TEAL_BOOLEAN &&
            tree->nodes[q->predicate].op != EX_NULL)
            return fail(p, tree->locations[q->predicate], "WHERE requires BOOLEAN");
    }
    if (q->kind == PROJECT) {
        s->projection_count = q->field_count;
        return true;
    }
    if (q->kind == GROUPED) {
        if (!bind_group(p, q, s)) return false;
        if (s->divisor && field_type(s, s->group_field) != TEAL_BIGINT)
            return fail(p, q->projection.divisor, "remainder requires a BIGINT key");
        return true;
    }
    if (q->projection.divisor.p) return fail(p, q->projection.divisor, "remainder requires GROUP BY");
    s->projection_count = q->field_count;
    for (size_t i = 0; i < q->field_count; ++i)
        if (!resolve(p, q, q->fields[i], &s->projection[i])) return false;
    return q->kind != TOP_K || bind_top(p, q, s);
}

static void result_types(teal_statement *s, const query *q, const expr_tree *tree) {
    if (s->kind == TOP_K) s->types[1] = s->plan.table->amount_type;
    if (s->kind == GROUPED) s->types[0] = field_type(s, s->group_field);
    for (size_t i = 0; i < s->projection_count; ++i) {
        s->types[i] = s->kind == PROJECT ? tree->nodes[q->roots[i]].type : field_type(s, s->projection[i]);
    }
    for (size_t i = 0; i < s->aggregate_count; ++i) {
        teal_aggregate op = s->aggregates[i];
        teal_type type = TEAL_BIGINT;
        if (op == TEAL_AVG_AMOUNT || op == TEAL_SUM_DOUBLE) type = TEAL_DOUBLE;
        if (op == TEAL_MIN_AMOUNT || op == TEAL_MAX_AMOUNT) type = field_type(s, s->aggregate_field);
        s->types[i + (s->kind == GROUPED)] = type;
    }
}

teal_status teal_prepare_ex(const teal_table *events, const teal_table *lookup, teal_dialect dialect,
                            const char *sql, size_t length, teal_statement **out, teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!events || events->disk || !sql ||
        (dialect != TEAL_NATIVE && dialect != TEAL_DUCKDB_2 && dialect != TEAL_POSTGRES_18))
        return TEAL_INVALID;
    expr_tree tree;
    tree.used = 0;
    tree.nodes[0] = (teal_node){.op = EX_NULL};
    parser p = {.sql = sql, .cursor = sql, .end = sql + length, .error = error, .dialect = dialect, .tree = &tree};
    query q = {0};
    if (!parse_query(&p, &q)) return TEAL_SYNTAX;

    /* The bounded parse tree tells us the final statement size. Keep the
     * optional expression and its nodes in the same owned allocation. */
    _Static_assert(_Alignof(teal_statement) >= _Alignof(struct teal_expression), "expression alignment");
    size_t bytes = (tree.used + 1) * sizeof(teal_node);
    size_t extra = q.kind == PROJECT || q.predicate ? sizeof(struct teal_expression) + bytes : 0;
    teal_statement *s = calloc(1, sizeof(*s) + extra);
    if (!s) return TEAL_NO_MEMORY;
    s->plan.table = events;
    if (!bind_query(&p, &q, lookup, s)) {
        teal_release(s);
        return p.memory_failure ? TEAL_NO_MEMORY : TEAL_BINDING;
    }
    result_types(s, &q, &tree);
    if (q.kind == SCALAR && s->types[0] == TEAL_BIGINT) {
        teal_status rc = teal_prepare_range(events, s->aggregates[0], &s->plan);
        if (rc) {
            teal_release(s);
            return rc;
        }
    }
    if (extra) {
        s->expr = (struct teal_expression *)(s + 1);
        memcpy(s->expr->nodes, tree.nodes, bytes);
        memcpy(s->expr->columns, q.roots, sizeof(q.roots));
        s->expr->predicate = q.predicate;
    }
    *out = s;
    return TEAL_OK;
}

teal_status teal_prepare(const teal_table *table, const char *sql, size_t length, teal_statement **out,
                         teal_error *error) {
    return teal_prepare_ex(table, NULL, TEAL_NATIVE, sql, length, out, error);
}

teal_status teal_execute(const teal_statement *statement, const int64_t *values, size_t count, bool prune,
                         teal_result *out) {
    if (!statement || statement->kind != SCALAR || statement->aggregate_count != 1 ||
        statement->types[0] != TEAL_BIGINT || !out)
        return TEAL_INVALID;
    if (count != statement->parameters) return TEAL_ARGUMENT_COUNT;
    if (count && !values) return TEAL_INVALID;
    const int64_t *bounds = count ? values : statement->bounds;
    if (!statement->expr) return teal_scalar(&statement->plan, statement->filtered, bounds, prune, out);
    teal_total total = {0};
    teal_result r = {0};
    teal_status rc = teal_expression_total(statement, statement->plan.table, bounds, prune, &total, &r);
    if (rc == TEAL_OK) rc = teal_final_value(&total, statement->aggregates[0], &r.value, &r.is_null);
    if (rc == TEAL_OK) *out = r;
    return rc;
}

void teal_release(teal_statement *statement) {
    if (statement) teal_free_texts(statement->texts);
    free(statement);
}
