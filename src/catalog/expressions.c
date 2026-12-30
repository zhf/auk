#define _POSIX_C_SOURCE 200809L
#include "catalog/parser.h"
#ifdef AUK_AGENT
#include "agent/agent.h"
#endif

/* Register a bounded scalar macro definition. Argument expressions are bound
 * in the caller, and expansion emits ordinary nodes into its program. */
static auk_status define_macro(parser *p, auk_catalog *catalog) {
    TRY(sql_lex(p));
    NEED(take(p, "create") && take(p, "macro"), "expected CREATE MACRO");
    if (catalog->macro_count == R_MACROS) return AUK_RESOURCE_LIMIT;
    r_macro def = {0};
    if (current(p).kind != ID) return fail(p, AUK_SYNTAX, "expected macro name");
    TRY(sql_name(p, def.name));
    for (int i = 0; i < catalog->macro_count; ++i)
        if (!strcasecmp(catalog->macros[i].name, def.name))
            return fail(p, AUK_CATALOG_ERROR, "macro already exists");
    NEED(pop(p, '('), "expected macro arguments");
    if (!pop(p, ')')) {
        do {
            if (def.count == R_MACRO_ARGS) return AUK_RESOURCE_LIMIT;
            TRY(sql_name(p, def.args[def.count]));
            for (int i = 0; i < def.count; ++i)
                if (!strcasecmp(def.args[i], def.args[def.count]))
                    return fail(p, AUK_BINDING, "duplicate macro argument");
            ++def.count;
        } while (pop(p, ','));
        NEED(pop(p, ')'), "expected ) after arguments");
    }
    NEED(take(p, "as") && p->at < p->n && !p->params, "expected scalar expression");
    const char *start = current(p).p - (current(p).kind == STR || current(p).kind == QID);
    int depth = 0;
    while (p->at < p->n && current(p).kind != ';') {
        int k = current(p).kind;
        depth += (k == '(') - (k == ')');
        NEED(depth >= 0 && depth <= R_DEPTH && !sql_nested_start(current(p)), "invalid macro expression");
        p->at++;
    }
    size_t length = (size_t)(current(p).p - start);
    pop(p, ';');
    NEED(p->at == p->n && !depth && length, "invalid macro expression");
    if (length >= sizeof(def.body)) return AUK_RESOURCE_LIMIT;
    memcpy(def.body, start, length);
    catalog->macros[catalog->macro_count++] = def;
    return AUK_OK;
}

auk_status auk_catalog_macro(auk_catalog *catalog, const char *sql, auk_error *error) {
    if (!catalog || !sql) return AUK_INVALID;
    if (error) *error = (auk_error){0};
    parser p = {.sql = sql, .error = error, .options = {.dialect = AUK_DUCKDB_2}};
    p.tokens = calloc(TOKENS, sizeof(tok));
    if (!p.tokens) return AUK_NO_MEMORY;
    auk_status rc = define_macro(&p, catalog);
    free(p.tokens);
    return rc;
}

static auk_status expand_macro(parser *p, int index, int depth, uint16_t *out) {
    const r_macro *m = p->cat->macros + index;
    unsigned bit = 1u << index;
    if (p->expanding & bit) return fail(p, AUK_BINDING, "recursive scalar macro");
    p->at += 2;
    uint16_t args[R_MACRO_ARGS] = {0};
    for (int j = 0; j < m->count; ++j) {
        if (j && !pop(p, ',')) return fail(p, AUK_BINDING, "missing macro argument");
        TRY(sql_expr(p, 1, depth + 1, args + j));
    }
    NEED(pop(p, ')'), "expected ) after macro arguments");
    parser *body = malloc(sizeof(*body));
    if (!body) return AUK_NO_MEMORY;
    *body = *p;
    body->macro = m;
    body->expanding |= bit;
    memcpy(body->arguments, args, sizeof(args));
    body->tokens = calloc(TOKENS, sizeof(tok));
    body->at = body->n = body->params = 0;
    body->sql = m->body;
    auk_status rc = body->tokens ? sql_lex(body) : AUK_NO_MEMORY;
    if (!rc) rc = sql_expr(body, 1, depth + 1, out);
    if (!rc && body->at != body->n) rc = fail(p, AUK_SYNTAX, "unexpected tokens in macro body");
    free(body->tokens);
    free(body);
    return rc;
}

static auk_status describe_expr(parser *p, bool alias, int depth, uint16_t *out) {
    p->at += 2;
    uint16_t id;
    TRY(sql_expr(p, 1, depth + 1, &id));
    NEED(pop(p, ')'), "expected )");
    const ins *arg = p->plan->code + id;
    char label[AUK_NAME];
    if (alias) {
        bool named = word(current(p), "as");
        tok next = p->tokens[p->at + named];
        if (ident(next) && (named || !sql_clause(next))) TRY(sql_copy_tok(next, label, sizeof(label)));
        else if (arg->op == OP_FIELD) {
            unsigned width = r_fields(p->plan, p->s->left)->count;
            strcpy(label, arg->val < width ? p->names[0][arg->val] : p->names[1][arg->val - width]);
        } else return fail(p, AUK_BINDING, "computed alias requires an explicit name");
    } else if (arg->op == OP_LIT && arg->missing) strcpy(label, "\"NULL\"");
    else {
        const char *type = r_type_name(arg->type, label);
        if (!type) return AUK_INCOMPATIBLE;
        if (type != label) strcpy(label, type);
    }
    size_t n = strlen(label);
    if (n + 1 > R_BYTES - p->plan->bytes) return AUK_RESOURCE_LIMIT;
    uint32_t offset = p->plan->bytes;
    memcpy(p->plan->literals + offset, label, n + 1);
    p->plan->bytes += (uint32_t)n + 1;
    return sql_node(p, (ins){.op = OP_LIT, .type = KIND(AUK_TEXT), .val = offset, .length = (uint32_t)n}, out);
}

auk_status sql_literal(parser *p, dtype type, uint16_t *out) {
    tok t = current(p);
    NEED(t.kind == STR || t.kind == NUM, "expected literal");
    char *dst = p->plan->literals + p->plan->bytes;
    TRY(sql_copy_tok(t, dst, R_BYTES - p->plan->bytes));
    cell v;
    auk_status rc;
    if (duck(p) && (r_timestamp(type) || type.id == AUK_DATE || r_wide_decimal(type))) {
        char buf[R_SCRATCH];
        cell x = {.as.text = dst, .length = (uint32_t)strlen(dst)};
        rc = r_cast(x, KIND(AUK_TEXT), type, &v, buf, true);
        if (!rc && r_wide_decimal(type)) {
            memset(dst, 0, x.length);
            memcpy(dst, v.as.text, v.length);
        }
    } else rc = auk_datum_parse(type, dst, &v);
    if (rc)
        return fail(p, AUK_CONVERSION,
                    r_timestamp(type)     ? "invalid timestamp field format"
                    : type.id == AUK_DATE ? "invalid date field format"
                                          : "numeric literal outside supported range");
    if (duck(p) && type.id == AUK_BIGINT && v.as.i <= INT32_MAX) type = KIND(AUK_INTEGER);
    ins n = {.op = OP_LIT, .type = type};
    if (r_span(type)) {
        n.val = p->plan->bytes;
        n.length = v.length;
        p->plan->bytes += v.length + 1;
    } else {
        n.val = v.as.i;
        memset(dst, 0, strlen(dst));
    }
    p->at++;
    return sql_node(p, n, out);
}
static auk_status cast_type(parser *p, dtype *dest) {
    char buf[AUK_NAME];
    TRY(sql_name(p, buf));
    if (strcasecmp(buf, "decimal")) {
        if (duck(p) && !strcasecmp(buf, "time")) *dest = KIND(AUK_TIME);
        else if (duck(p) && !strcasecmp(buf, "smallint")) *dest = KIND(AUK_SMALLINT);
        else if (auk_dtype_parse(buf, dest)) return fail(p, AUK_BINDING, "unknown cast target");
        if (current(p).kind == '(') return fail(p, AUK_SYNTAX, "syntax error at or near \"(\"");
        if (dest->id == AUK_TIMESTAMP && take(p, "with")) {
            NEED(take(p, "time") && take(p, "zone"), "expected WITH TIME ZONE");
            *dest = KIND(AUK_TIMESTAMP_TZ);
        }
        return AUK_OK;
    }
    int64_t precision = 18, scale = 3;
    if (pop(p, '(')) {
        char descriptions[208] = {0};
        int n = 0;
        size_t used = 0;
        bool valid = true;
        scale = 0;
        do {
            bool parens = pop(p, '(');
            bool neg = pop(p, '-');
            tok a = current(p);
            const char *kind = "EXPRESSION";
            char decimal[48];
            int64_t value = 0;
            if (pop(p, NUM)) {
                const char *dot = memchr(a.p, '.', a.n);
                if (dot) {
                    snprintf(decimal, sizeof(decimal), "DECIMAL(%zu,%zu)", a.n - 1, a.n - (size_t)(dot - a.p) - 1);
                    kind = decimal;
                    valid = false;
                } else {
                    kind = "INTEGER";
                    valid &= auk_parse_i64(a.p, a.n, &value) && !neg && !parens;
                }
            } else {
                valid = false;
                if (pop(p, STR)) kind = "VARCHAR";
                else if (take(p, "true") || take(p, "false")) kind = "BOOLEAN";
                else return fail(p, AUK_BINDING, "invalid DECIMAL type parameter");
            }
            NEED(!parens || pop(p, ')'), "expected ) after type parameter");
            int count = snprintf(descriptions + used, sizeof(descriptions) - used, "%s%s", n ? ", " : "", kind);
            if (count < 0 || (size_t)count >= sizeof(descriptions) - used) return AUK_RESOURCE_LIMIT;
            used += (size_t)count;
            if (n++ == 0) precision = value;
            else scale = value;
        } while (pop(p, ','));
        NEED(pop(p, ')'), "expected ) after DECIMAL parameters");
        if (!valid || n > 2)
            return fail(p, AUK_BINDING,
                        r_detail("Type \"DECIMAL\" does not accept type parameters (%s)", descriptions));
    }
    if (p->plan->features & R_WIDE_DECIMAL) {
        if (!precision || precision > 38)
            return fail(p, AUK_BINDING, "DECIMAL type width must be between 1 and 38");
    } else if (!precision || precision > 18)
        return fail(p, AUK_BINDING, "DECIMAL precision must be between 1 and 18");
    if (scale > precision) return fail(p, AUK_BINDING, "DECIMAL type scale cannot be greater than width");
    *dest = (dtype){AUK_DECIMAL, (uint8_t)precision, (uint8_t)scale};
    return AUK_OK;
}

int sql_aggregate_op(tok t) {
    return word(t, "count")                              ? OP_COUNT
           : word(t, "sum")                              ? OP_SUM
           : word(t, "min")                              ? OP_MIN
           : word(t, "max")                              ? OP_MAX
           : word(t, "avg")                              ? OP_AVG
           : word(t, "first")                            ? OP_FIRST
           : word(t, "last")                             ? OP_LAST
           : word(t, "stddev") || word(t, "stddev_samp") ? OP_STDDEV_SAMP
           : word(t, "stddev_pop")                       ? OP_STDDEV_POP
                                                         : 0;
}

/* Reproduce an already bound scalar alias without introducing cycles or
 * shared mutable evaluation slots. The normal node/depth limits apply. */
static auk_status copy_expression(parser *p, uint16_t id, int depth, uint16_t *out) {
    if (depth >= R_DEPTH) return AUK_RESOURCE_LIMIT;
    ins n = p->plan->code[id];
    if (n.a) TRY(copy_expression(p, n.a, depth + 1, &n.a));
    if (n.b) TRY(copy_expression(p, n.b, depth + 1, &n.b));
    if (n.c) TRY(copy_expression(p, n.c, depth + 1, &n.c));
    return sql_node(p, n, out);
}

static int window_op(tok t) {
    if (word(t, "row_number")) return OP_ROW_NUMBER;
    if (word(t, "rank")) return OP_RANK;
    if (word(t, "dense_rank")) return OP_DENSE_RANK;
    if (word(t, "lag")) return OP_LAG;
    if (word(t, "lead")) return OP_LEAD;
    return 0;
}
static bool followed_by_over(parser *p) {
    int level = 1;
    for (int i = p->at; i < p->n; i++) {
        tok t = p->tokens[i];
        if (t.kind == SUBQUERY) i = (int)t.n - 1;
        else if (t.kind == '(') level++;
        else if (t.kind == ')' && !--level) return word(p->tokens[i + 1], "over");
    }
    return false;
}
static auk_status window_keys(parser *p, int depth, window_spec *w, bool ordering) {
    NEED(take(p, "by"), "expected BY inside window");
    do {
        if (w->keys >= R_KEYS) return AUK_RESOURCE_LIMIT;
        int i = w->keys++;
        TRY(sql_expr(p, 1, depth + 1, &w->roots[i]));
        if (ordering) {
            bool desc = take(p, "desc"), first = p->options.nulls_first;
            if (!desc) take(p, "asc");
            if (take(p, "nulls")) {
                first = take(p, "first");
                NEED(first || take(p, "last"), "expected FIRST or LAST");
            }
            w->flags[i] = (uint8_t)(desc | first << 1);
        }
    } while (pop(p, ','));
    return AUK_OK;
}
static auk_status distance(parser *p, uint32_t *value) {
    int64_t n;
    tok t = current(p);
    NEED(pop(p, NUM) && auk_parse_i64(t.p, t.n, &n) && n <= UINT32_MAX, "expected nonnegative integer offset");
    *value = (uint32_t)n;
    return AUK_OK;
}
static auk_status window_function(parser *p, int fn, int depth, uint16_t *out) {
    if (p->filtering || p->grouping || p->having || p->windowing || p->aggregate_depth)
        return fail(p, AUK_BINDING, "window functions belong in the select list");
    if (p->plan->window_count == R_WINDOWS) return AUK_RESOURCE_LIMIT;
    p->windowing = true;
    uint16_t arg = 0;
    if (r_agg_op(fn) || fn == OP_LAG || fn == OP_LEAD) {
        if (take(p, "distinct")) return fail(p, AUK_BINDING, "DISTINCT is unsupported inside a window");
        if (!(fn == OP_COUNT && pop(p, '*'))) TRY(sql_expr(p, 1, depth + 1, &arg));
    }
    unsigned id = p->plan->window_count++;
    window_spec *w = p->plan->windows + id;
    if (fn == OP_LAG || fn == OP_LEAD) {
        w->distance = 1;
        if (pop(p, ',')) TRY(distance(p, &w->distance));
    }
    NEED(pop(p, ')') && take(p, "over") && pop(p, '('), "expected ) OVER (");
    if (take(p, "partition")) TRY(window_keys(p, depth, w, false));
    w->partition = w->keys;
    if (take(p, "order")) TRY(window_keys(p, depth, w, true));
    w->frame = w->keys > w->partition ? FRAME_PEERS : FRAME_PARTITION;
    bool rows = take(p, "rows");
    if (rows || take(p, "range")) {
        bool between = take(p, "between");
        if (take(p, "unbounded")) {
            NEED(take(p, "preceding"), "expected PRECEDING");
            w->frame = rows ? FRAME_RUNNING : FRAME_PEERS;
        } else {
            NEED(rows, "a bounded frame requires ROWS");
            if (take(p, "current")) NEED(take(p, "row"), "expected ROW");
            else {
                TRY(distance(p, &w->preceding));
                NEED(take(p, "preceding"), "expected PRECEDING");
            }
            w->frame = FRAME_BOUNDED;
        }
        if (between) {
            NEED(take(p, "and"), "expected AND in window frame");
            if (take(p, "unbounded")) {
                NEED(w->frame != FRAME_BOUNDED && take(p, "following"), "expected UNBOUNDED PRECEDING start");
                w->frame = FRAME_PARTITION;
            } else if (w->frame == FRAME_BOUNDED && current(p).kind == NUM) {
                TRY(distance(p, &w->following));
                NEED(take(p, "following"), "expected FOLLOWING");
            } else NEED(take(p, "current") && take(p, "row"), "expected CURRENT ROW");
        }
    }
    NEED(pop(p, ')'), "expected ) after window specification");
    p->windowing = false;
    return sql_node(p, (ins){.op = OP_WINDOW, .a = arg, .val = fn, .length = id}, out);
}

/* DuckDB accepts integer conditions. Lower to a Boolean comparison so
 * CASE, WHERE and HAVING agree for NULLs and wide integers. */
auk_status sql_condition_type(parser *p, uint16_t *id) {
    if (duck(p) && r_integer(p->plan->code[*id].type)) {
        uint16_t zero;
        TRY(sql_node(p, (ins){.op = OP_LIT}, &zero));
        TRY(sql_node(p, (ins){.op = OP_NE, .a = *id, .b = zero}, id));
    }
    return AUK_OK;
}

static auk_status case_arm(parser *p, int depth, uint16_t base, uint16_t *out) {
    if (depth >= R_DEPTH) return AUK_RESOURCE_LIMIT;
    uint16_t condition, yes, no;
    NEED(take(p, "when"), "expected WHEN");
    TRY(sql_expr(p, 1, depth + 1, &condition));
    if (base) TRY(sql_node(p, (ins){.op = OP_EQ, .a = base, .b = condition}, &condition));
    else TRY(sql_condition_type(p, &condition));
    NEED(take(p, "then"), "expected THEN");
    TRY(sql_expr(p, 1, depth + 1, &yes));
    if (word(current(p), "when")) {
        if (base) TRY(copy_expression(p, base, depth + 1, &base));
        TRY(case_arm(p, depth + 1, base, &no));
    } else if (take(p, "else")) TRY(sql_expr(p, 1, depth + 1, &no));
    else TRY(sql_node(p, (ins){.op = OP_LIT, .missing = 1}, &no));
    return sql_node(p, (ins){.op = OP_CASE, .a = condition, .b = yes, .c = no}, out);
}

static bool local_alias(const parser *p, const char *name) {
    if (!strcasecmp(p->alias[0], name) || !strcasecmp(p->alias[1], name)) return true;
    for (unsigned i = 0; i < AUK_FIELDS; i++)
        if (!strcasecmp(p->origin[i], name)) return true;
    return false;
}

/* The SELECT list is bound after its subqueries. Bind a preceding
 * explicit scalar alias in its original scope when a child refers to it. */
static auk_status correlated_alias(parser *p, const char *col, int depth, uint16_t *out) {
    parser *parent = p->outer;
    int begin = parent->select_begin, found = -1, end = -1, level = 0;
    for (int i = begin; i < parent->select_end && i < parent->at; ++i) {
        tok t = p->tokens[i];
        if (t.kind == SUBQUERY) {
            i = (int)t.n - 1;
            continue;
        }
        level += (t.kind == '(') - (t.kind == ')');
        if (!level && t.kind == ',') begin = i + 1;
        if (!level && word(t, "as") && i + 1 < parent->at && sql_name_is(p->tokens[i + 1], col)) {
            if (found >= 0) return fail(p, AUK_BINDING, "ambiguous outer alias");
            found = begin;
            end = i;
        }
    }
    if (found < 0) return AUK_BINDING;
    int save = p->at;
    unsigned nodes = p->plan->nodes;
    p->outer_alias = true;
    p->at = found;
    auk_status rc = sql_expr(p, 1, depth + 1, out);
    p->outer_alias = false;
    if (!rc && p->at != end) rc = AUK_BINDING;
    p->at = save;
    for (unsigned i = nodes + 1; i <= p->plan->nodes; ++i) {
        int op = p->plan->code[i].op;
        if (r_agg_op(op) || op == OP_WINDOW || op == OP_SCALAR || op == OP_IN || op == OP_EXISTS)
            return fail(p, AUK_BINDING, "expected a scalar outer alias");
    }
    return rc;
}

auk_status sql_primary(parser *p, int depth, uint16_t *out) {
    tok t = current(p);
    uint16_t x = 0, y = 0;
    if (t.kind == SUBQUERY || (word(t, "exists") && p->tokens[p->at + 1].kind == SUBQUERY)) {
        bool exists = t.kind != SUBQUERY;
        if (exists) t = p->tokens[++p->at];
        p->at = (int)t.n;
        return sql_node(p, (ins){.op = exists ? OP_EXISTS : OP_SCALAR, .val = t.slot}, out);
    }
    if (pop(p, '(')) {
        TRY(sql_expr(p, 1, depth + 1, out));
        NEED(pop(p, ')'), "expected )");
        return AUK_OK;
    }
    if (pop(p, '?')) return sql_node(p, (ins){.op = OP_PARAM, .val = t.slot}, out);
    if (pop(p, '+')) return sql_expr(p, 7, depth + 1, out);
    if (pop(p, '-') || take(p, "not")) {
        tok digits = current(p);
        if (t.kind == '-' && duck(p) && digits.kind == NUM && digits.n == 39 &&
            !memcmp(digits.p, "170141183460469231731687303715884105728", 39)) {
            /* The positive magnitude of INT128_MIN cannot be represented. */
            if (R_BYTES - p->plan->bytes < 41) return AUK_RESOURCE_LIMIT;
            uint32_t offset = p->plan->bytes;
            p->plan->literals[offset] = '-';
            memcpy(p->plan->literals + offset + 1, digits.p, 39);
            p->plan->bytes += 41;
            p->at++;
            return sql_node(p, (ins){.op = OP_LIT, .type = KIND(AUK_HUGEINT), .val = offset, .length = 40}, out);
        }
        if (t.kind == '-' && current(p).kind == NUM && current(p).n == 19 &&
            !memcmp(current(p).p, "9223372036854775808", 19)) {
            p->at++;
            return sql_node(p, (ins){.op = OP_LIT, .val = INT64_MIN}, out);
        }
        TRY(sql_expr(p, t.kind == '-' ? 7 : 3, depth + 1, &x));
        return sql_node(p, (ins){.op = t.kind == '-' ? OP_NEG : OP_NOT, .a = x}, out);
    }
    if (t.kind == NUM) {
        const char *dot = memchr(t.p, '.', t.n);
        if (!dot) {
            int64_t value;
            dtype type = KIND(AUK_BIGINT);
            if (duck(p) && !auk_parse_i64(t.p, t.n, &value)) type = KIND(AUK_HUGEINT);
            return sql_literal(p, type, out);
        }
        size_t scale = t.n - (size_t)(dot - t.p) - 1;
        unsigned limit = p->plan->features & R_WIDE_DECIMAL ? 38 : 18;
        NEED(scale && scale <= limit, "decimal scale out of range");
        uint8_t precision = duck(p) && t.n <= limit + 1 ? (uint8_t)(t.n - 1) : 18;
        return sql_literal(p, (dtype){AUK_DECIMAL, precision, (uint8_t)scale}, out);
    }
    if (t.kind == STR) return sql_literal(p, KIND(AUK_TEXT), out);
    if (word(t, "timestamptz") && p->tokens[p->at + 1].kind == STR) {
        p->at++;
        return sql_literal(p, KIND(AUK_TIMESTAMP_TZ), out);
    }
    if ((word(t, "date") || word(t, "timestamp")) && p->tokens[p->at + 1].kind == STR) {
        p->at++;
        return sql_literal(p, KIND(word(t, "date") ? AUK_DATE : AUK_TIMESTAMP), out);
    }
    if (take(p, "null")) return sql_node(p, (ins){.op = OP_LIT, .missing = 1}, out);
    if (take(p, "true") || take(p, "false"))
        return sql_node(p, (ins){.op = OP_LIT, .type = KIND(AUK_BOOLEAN), .val = word(t, "true")}, out);
    if (take(p, "case")) {
        if (!word(current(p), "when")) TRY(sql_expr(p, 1, depth + 1, &x));
        TRY(case_arm(p, depth, x, out));
        NEED(take(p, "end"), "expected END");
        return AUK_OK;
    }
    if (t.kind == ID && p->tokens[p->at + 1].kind == '(') {
        for (int i = 0; i < p->cat->macro_count; ++i)
            if (sql_name_is(t, p->cat->macros[i].name)) return expand_macro(p, i, depth, out);
        if (duck(p) && (word(t, "typeof") || word(t, "alias")))
            return describe_expr(p, word(t, "alias"), depth, out);
#ifdef AUK_AGENT
        if (ag_active() && word(t, "round")) {
            p->at += 2;
            TRY(sql_expr(p, 1, depth + 1, &x));
            uint32_t digits = 0;
            if (pop(p, ',')) TRY(distance(p, &digits));
            NEED(pop(p, ')'), "expected ) after round");
            return sql_node(p, (ins){.op = OP_ROUND, .a = x, .val = digits}, out);
        }
        /* ISO dates have fixed positions. Lower supported formats into
         * existing typed operations, keeping the plan format unchanged. */
        if (ag_active() && word(t, "strftime")) {
            p->at += 2;
            TRY(sql_expr(p, 1, depth + 1, &x));
            NEED(pop(p, ','), "expected a format string");
            tok format = current(p);
            dtype type = p->plan->code[x].type;
            if (type.id != AUK_DATE && type.id != AUK_TIMESTAMP)
                return fail(p, AUK_BINDING, "strftime needs a DATE or TIMESTAMP");
            static const char *const patterns[] = {"%Y-%m-%d", "%Y-%m", "%Y", "%m", "%d"};
            const unsigned starts[] = {1, 1, 1, 6, 9}, sizes[] = {10, 7, 4, 2, 2};
            for (unsigned k = 0; k < 5; k++) {
                if (format.kind != STR || strlen(patterns[k]) != format.n ||
                    memcmp(format.p, patterns[k], format.n))
                    continue;
                p->at++;
                NEED(pop(p, ')'), "expected ) after strftime");
                TRY(sql_node(p, (ins){.op = OP_CAST, .a = x, .type = KIND(AUK_TEXT)}, &y));
                return sql_node(p, (ins){.op = OP_SUBSTRING, .a = y, .val = starts[k], .length = sizes[k]}, out);
            }
            return fail(p, AUK_BINDING, "supported strftime patterns are %Y-%m-%d, %Y-%m, %Y, %m and %d");
        }
#endif
        if (word(t, "substring") || word(t, "substr")) {
            p->at += 2;
            TRY(sql_expr(p, 1, depth + 1, &x));
            bool comma = pop(p, ',');
            NEED(comma || take(p, "from"), "expected FROM or comma in SUBSTRING");
            uint32_t pos, len = UINT32_MAX;
            TRY(distance(p, &pos));
            if (!pos) return fail(p, AUK_BINDING, "SUBSTRING requires a positive start");
            if (comma ? pop(p, ',') : take(p, "for")) TRY(distance(p, &len));
            NEED(pop(p, ')'), "expected ) after SUBSTRING");
            return sql_node(p, (ins){.op = OP_SUBSTRING, .a = x, .val = pos, .length = len}, out);
        }
        int op = sql_aggregate_op(t);
        int fn = window_op(t);
        if (fn || op) {
            p->at += 2;
            if (followed_by_over(p)) {
                if (op >= OP_FIRST) return fail(p, AUK_BINDING, "unsupported window function");
                return window_function(p, fn ? fn : op, depth, out);
            }
            p->at -= 2;
            if (fn) return fail(p, AUK_BINDING, "window function requires OVER");
        }
        bool extract = word(t, "extract");
        if (!op)
            op = word(t, "coalesce")                  ? OP_COALESCE
                 : word(t, "abs")                     ? OP_ABS
                 : word(t, "add")                     ? OP_PLUS
                 : word(t, "cast") || word(t, "date") ? OP_CAST
                 : word(t, "year") || extract         ? OP_YEAR
                                                      : 0;
#ifdef AUK_AGENT
        if (!op && ag_active()) ag_issue("UNSUPPORTED_FUNCTION", t, NULL, NULL, NULL);
#endif
        if (!op) return fail(p, AUK_BINDING, "unsupported function");
        p->at += 2;
        dtype dest = KIND(AUK_BIGINT);
        if (extract) NEED(take(p, "year") && take(p, "from"), "expected YEAR FROM");
        bool distinct = false;
        if (r_agg_op(op)) {
            if (p->grouping) return fail(p, AUK_BINDING, "GROUP BY clause cannot contain aggregates");
            if (p->filtering) return fail(p, AUK_BINDING, "WHERE clause cannot contain aggregates");
            if (p->aggregate_depth) return fail(p, AUK_BINDING, "aggregate function calls cannot be nested");
            p->aggregate_depth++;
            if (take(p, "distinct")) {
                NEED(current(p).kind != ')', "DISTINCT requires at least one argument");
                if (current(p).kind == '*')
                    return fail(p, AUK_BINDING, "STAR expression is only allowed as the root element");
                distinct = true;
            }
            if (!distinct && take(p, "all")) NEED(current(p).kind != ')', "ALL requires at least one argument");
            if (current(p).kind == ')') return fail(p, AUK_BINDING, "aggregate requires an argument");
        }
        if (!(op == OP_COUNT && pop(p, '*'))) TRY(sql_expr(p, 1, depth + 1, &x));
        if (r_agg_op(op)) {
            p->aggregate_depth--;
            if (current(p).kind == ',') return fail(p, AUK_BINDING, "aggregate takes one argument");
        }
        if (op == OP_COALESCE || op == OP_PLUS) {
            NEED(pop(p, ','), "expected second argument");
            TRY(sql_expr(p, 1, depth + 1, &y));
        }
        if (op == OP_CAST && word(t, "date")) dest = KIND(AUK_DATE);
        else if (op == OP_CAST) {
            NEED(take(p, "as"), "expected AS");
            TRY(cast_type(p, &dest));
        }
        NEED(pop(p, ')'), "expected )");
        if (r_agg_op(op) && word(current(p), "within") && word(p->tokens[p->at + 1], "group"))
            return fail(p, AUK_SYNTAX, r_detail("Unknown ordered aggregate \"%.*s\".", (int)t.n, t.p));
        if (r_agg_op(op) && take(p, "filter")) {
            NEED(pop(p, '('), "expected ( after FILTER");
            take(p, "where");
            if (!x) TRY(sql_node(p, (ins){.op = OP_LIT, .val = 1}, &x));
            p->aggregate_depth++;
            TRY(sql_expr(p, 1, depth + 1, &y));
            p->aggregate_depth--;
            TRY(sql_condition_type(p, &y));
            NEED(pop(p, ')'), "expected ) after FILTER");
        }
        return sql_node(p, (ins){.op = op, .a = x, .b = y, .type = dest, .val = distinct}, out);
    }
    char col[AUK_NAME], prefix[AUK_NAME] = {0};
    dtype type;
    TRY(sql_field_name(p, prefix, col));
    if (p->macro) {
        for (int j = 0; j < p->macro->count; ++j)
            if (!*prefix && !strcasecmp(col, p->macro->args[j])) {
                return copy_expression(p, p->arguments[j], depth + 1, out);
            }
        return fail(p, AUK_BINDING, "unknown macro argument");
    }
    if (p->outer_alias) {
        int field = sql_resolve(p->outer, prefix, col, &type);
        if (field < 0) return fail(p, AUK_BINDING, "invalid reference in outer alias");
        p->plan->options[p->s - p->plan->steps].parent = UINT16_MAX;
        return sql_node(p, (ins){.op = OP_OUTER, .type = type, .val = field}, out);
    }
    int f = sql_resolve(p, prefix, col, &type);
    if (f == -2)
        return fail(p, AUK_BINDING,
                    r_detail("Ambiguous reference to column name \"%s\" (use: '%s.%s' or '%s.%s')", col,
                             p->alias[0], col, p->alias[1], col));
    if (f >= 0) return sql_node(p, (ins){.op = OP_FIELD, .val = f}, out);
    if (!*prefix && (!p->s->left || p->having || p->filtering || (duck(p) && !p->grouping))) {
        int alias = -1;
        for (unsigned i = 0; i < p->s->schema.count; i++)
            if (!strcasecmp(col, p->s->schema.fields[i].name)) {
                if (alias >= 0) return fail(p, AUK_BINDING, "ambiguous alias");
                alias = (int)i;
            }
        if (alias >= 0) {
            uint16_t id = p->s->values[alias];
            if (p->plan->code[id].op == OP_WINDOW) return fail(p, AUK_BINDING, "window cannot be used here");
            if (p->filtering && r_agg_op(p->plan->code[id].op))
                return fail(p, AUK_BINDING, "WHERE clause cannot contain aggregates");
            return copy_expression(p, id, depth + 1, out);
        }
    }
    if (p->outer && (!*prefix || !local_alias(p, prefix))) {
        f = sql_resolve(p->outer, prefix, col, &type);
        if (f == -2) return fail(p, AUK_BINDING, "ambiguous outer column");
        if (f >= 0) {
            p->plan->options[p->s - p->plan->steps].parent = UINT16_MAX;
            return sql_node(p, (ins){.op = OP_OUTER, .type = type, .val = f}, out);
        }
    }
    if (p->outer && duck(p) && !*prefix) {
        unsigned before = p->plan->nodes;
        auk_status rc = correlated_alias(p, col, depth, out);
        if (rc != AUK_BINDING || before != p->plan->nodes) return rc;
    }
#ifdef AUK_AGENT
    if (ag_active()) {
        /* A placeholder allows independent SELECT items to bind. An
         * agent request with diagnostics never executes its program. */
        unsigned ref = p->s->left;
        ag_issue("UNKNOWN_COLUMN", p->tokens[p->at - 1], r_fields(p->plan, ref), r_fields(p->plan, p->s->right),
                 ref && ref < R_SOURCE && !p->s->right ? p->plan->refs[ref - 1].name : NULL);
        return sql_node(p, (ins){.op = OP_LIT, .missing = 1}, out);
    }
#endif
    if (duck(p) && !*prefix)
        return fail(p, AUK_BINDING,
                    r_detail(p->s->left
                                 ? "Referenced column \"%s\" not found in FROM clause!"
                                 : "Referenced column \"%s\" was not found because the FROM clause is missing",
                             col));
    return fail(p, AUK_BINDING,
                *prefix ? "qualified table does not have a column of that name" : "unknown column");
}
/* For a DuckDB-profile product wider than the coefficient limit, shed
 * only redundant fractional digits of decimal literals. This preserves
 * the exact value. A nonzero digit is never rounded away. */
static void fit_product(ins *a, ins *b, int limit) {
    if (a->type.id != AUK_DECIMAL || b->type.id != AUK_DECIMAL) return;
    int excess = a->type.precision + b->type.precision - limit;
    ins *terms[] = {b, a};
    for (int i = 0; i < 2; i++) {
        ins *n = terms[i];
        if (n->op != OP_LIT || n->missing || r_wide_decimal(n->type)) continue;
        while (excess > 0 && n->type.scale && n->type.precision > 1 && n->val % 10 == 0) {
            n->val /= 10;
            n->type.precision--;
            n->type.scale--;
            excess--;
        }
    }
}

auk_status sql_expr(parser *p, int min, int depth, uint16_t *out) {
    if (depth >= R_DEPTH) return AUK_RESOURCE_LIMIT;
    uint16_t x = 0;
    TRY(sql_primary(p, depth, &x));
    bool comparison = false;
    for (;;) {
        if (duck(p) && pop(p, '.')) {
            int op = take(p, "add") ? OP_PLUS : take(p, "subtract") ? OP_MINUS : take(p, "multiply") ? OP_MUL : 0;
            if (!op) return fail(p, AUK_BINDING, "unknown scalar method");
            NEED(pop(p, '('), "expected method argument");
            uint16_t rhs;
            TRY(sql_expr(p, 1, depth + 1, &rhs));
            NEED(pop(p, ')'), "expected )");
            TRY(sql_node(p, (ins){.op = op, .a = x, .b = rhs}, &x));
            continue;
        }
        if (pop(p, DCOLON)) {
            dtype dest;
            TRY(cast_type(p, &dest));
            TRY(sql_node(p, (ins){.op = OP_CAST, .type = dest, .a = x}, &x));
            continue;
        }
        tok t = current(p);
        bool negate = word(t, "not");
        tok test = negate ? p->tokens[p->at + 1] : t;
        if (min <= 3 && (word(test, "in") || word(test, "between") || word(test, "like"))) {
            NEED(!duck(p) || !comparison, "chained comparison");
            p->at += negate ? 2 : 1;
            if (word(test, "like")) {
                uint16_t y;
                TRY(sql_expr(p, 4, depth + 1, &y));
                TRY(sql_node(p, (ins){.op = OP_LIKE, .a = x, .b = y}, &x));
            } else if (word(test, "between")) {
                uint16_t lo, hi, other, left, right;
                TRY(sql_expr(p, 4, depth + 1, &lo));
                NEED(take(p, "and"), "expected AND in BETWEEN");
                TRY(sql_expr(p, 4, depth + 1, &hi));
                TRY(copy_expression(p, x, depth + 1, &other));
                TRY(sql_node(p, (ins){.op = OP_GE, .a = x, .b = lo}, &left));
                TRY(sql_node(p, (ins){.op = OP_LE, .a = other, .b = hi}, &right));
                TRY(sql_node(p, (ins){.op = OP_AND, .a = left, .b = right}, &x));
            } else if (current(p).kind == SUBQUERY) {
                tok sub = current(p);
                p->at = (int)sub.n;
                TRY(sql_node(p, (ins){.op = OP_IN, .val = sub.slot, .a = x}, &x));
            } else {
                NEED(pop(p, '('), "expected IN list or subquery");
                uint16_t source = x, terms[R_NODES];
                unsigned count = 0;
                do {
                    uint16_t key = source, value;
                    if (count) TRY(copy_expression(p, source, depth + 1, &key));
                    TRY(sql_expr(p, 1, depth + 1, &value));
                    TRY(sql_node(p, (ins){.op = OP_EQ, .a = key, .b = value}, &terms[count]));
                    ++count;
                } while (pop(p, ','));
                NEED(pop(p, ')'), "expected ) after IN list");
                /* Balanced OR preserves three-valued membership and keeps
                 * the expression depth logarithmic in the list length. */
                while (count > 1) {
                    unsigned next = 0;
                    for (unsigned i = 0; i < count; i += 2) {
                        uint16_t id = terms[i];
                        if (i + 1 < count) TRY(sql_node(p, (ins){.op = OP_OR, .a = id, .b = terms[i + 1]}, &id));
                        terms[next++] = id;
                    }
                    count = next;
                }
                x = terms[0];
            }
            if (negate) TRY(sql_node(p, (ins){.op = OP_NOT, .a = x}, &x));
            comparison = true;
            continue;
        }
        int op = word(t, "or")            ? OP_OR
                 : word(t, "and")         ? OP_AND
                 : word(t, "is")          ? OP_NULL
                 : sql_comparison(t.kind) ? OP_EQ + sql_comparison(t.kind) - CMP_EQ
                 : t.kind == '+'          ? OP_PLUS
                 : t.kind == '-'          ? OP_MINUS
                 : t.kind == '*'          ? OP_MUL
                 : t.kind == '/'          ? OP_DIV
                 : t.kind == IDIV         ? OP_IDIV
                 : t.kind == '%'          ? OP_MOD
                                          : 0;
        if (!op) break;
        int prec = op == OP_OR                                     ? 1
                   : op == OP_AND                                  ? 2
                   : op == OP_NULL || (op >= OP_EQ && op <= OP_GE) ? 3
                   : op == OP_PLUS || op == OP_MINUS               ? 4
                                                                   : 5;
        if (prec < min) break;
        if (prec == 3) {
            NEED(!duck(p) || !comparison, "Chained comparisons are not supported, use AND to combine comparisons");
            comparison = true;
        }
        p->at++;
        uint16_t y = 0;
        if (op == OP_NULL) {
            bool negate = take(p, "not");
            if (word(current(p), "true") || word(current(p), "false")) {
                op = negate ? OP_DISTINCT : OP_NOT_DISTINCT;
                TRY(sql_primary(p, depth + 1, &y));
            } else if (take(p, "distinct")) {
                NEED(take(p, "from"), "expected FROM after DISTINCT");
                op = negate ? OP_NOT_DISTINCT : OP_DISTINCT;
                TRY(sql_expr(p, 4, depth + 1, &y));
            } else {
                NEED(take(p, "null"), "expected NULL or DISTINCT FROM");
                op = negate ? OP_NONNULL : OP_NULL;
            }
        } else TRY(sql_expr(p, prec + 1, depth + 1, &y));
        if (duck(p) && op >= OP_EQ && op <= OP_GE) {
            ins left = p->plan->code[x], right = p->plan->code[y];
            if (left.type.id == AUK_TEXT && left.op == OP_LIT && right.type.id != AUK_TEXT && !right.missing)
                TRY(sql_node(p, (ins){.op = OP_CAST, .a = x, .type = right.type}, &x));
            if (right.type.id == AUK_TEXT && right.op == OP_LIT && left.type.id != AUK_TEXT && !left.missing)
                TRY(sql_node(p, (ins){.op = OP_CAST, .a = y, .type = left.type}, &y));
        }
        if (duck(p) && op == OP_MUL)
            fit_product(p->plan->code + x, p->plan->code + y, p->options.compact_decimals ? 18 : 38);
        TRY(sql_node(p, (ins){.op = op, .a = x, .b = y}, &x));
    }
    *out = x;
    return AUK_OK;
}
