#define _POSIX_C_SOURCE 200809L
#include "catalog/parser.h"
#ifdef AUK_AGENT
#include "agent/agent.h"
#endif

auk_status sql_lex(parser *p) {
    const char *cursor = p->sql, *end = cursor + strlen(cursor);
    for (;;) {
        tok *t = p->tokens + p->n;
        cursor = sql_token(t, cursor, end, p->options.dialect, true, false);
        if (!t->kind) return AUK_OK;
        if (p->n >= TOKENS - 2) return AUK_RESOURCE_LIMIT;
        if (t->kind == '?') t->slot = p->params++;
        if (t->kind == BAD) {
            p->at = p->n;
            return fail(p, AUK_SYNTAX, "unterminated quoted value");
        }
        ++p->n;
    }
}

auk_status sql_copy_tok(tok t, char *dst, size_t cap) {
    if (!cap) return AUK_RESOURCE_LIMIT;
    size_t n = 0;
    for (size_t i = 0; i < t.n; i++) {
        if (n + 1 >= cap) return AUK_RESOURCE_LIMIT;
        dst[n++] = t.p[i];
        if ((t.kind == STR && t.p[i] == '\'') || (t.kind == QID && t.p[i] == '"')) i++;
    }
    dst[n] = 0;
    return auk_valid_text(dst, n) ? AUK_OK : AUK_INPUT;
}
auk_status sql_name(parser *p, char *dst) {
    tok t = current(p);
    NEED(ident(t) && t.n, "expected identifier");
    TRY(sql_copy_tok(t, dst, AUK_NAME));
    p->at++;
    return AUK_OK;
}

/* Only explicit host entry points may process ATTACH. Compiling an
 * arbitrary SELECT (including an agent request) never opens a path. */
auk_status r_attach_sql(const char *sql, char *path, size_t capacity, char *alias, const char **query) {
    const char *end = sql + strlen(sql);
    tok tokens[8];
    for (unsigned i = 0; i < 8; ++i) {
        sql = sql_token(tokens + i, sql, end, AUK_NATIVE, true, false);
        if (!i && !word(tokens[0], "attach")) return query ? AUK_OK : AUK_SYNTAX;
    }
    if (tokens[1].kind != STR || !tokens[1].n || !word(tokens[2], "as") || !ident(tokens[3]) ||
        tokens[4].kind != '(' || !word(tokens[5], "read_only") || tokens[6].kind != ')' ||
        tokens[7].kind != (query ? ';' : 0))
        return AUK_SYNTAX;
    TRY(sql_copy_tok(tokens[3], alias, AUK_NAME));
    TRY(sql_copy_tok(tokens[1], path, capacity));
    if (query) *query = sql;
    return AUK_OK;
}
static auk_status query_block(parser *p);
static auk_status values_query(parser *p);
bool sql_nested_start(tok t) { return word(t, "select") || word(t, "with") || word(t, "values"); }

/* Compile nested statements first so both saved plans and in-process
 * programs form a sequence of validated stages. Tokens and parameter
 * numbers are shared, but each SELECT owns its own name bindings. */
auk_status sql_nested(parser *p, bool allow_outer, bool values, uint16_t *id) {
    if (p->nesting >= R_STAGES - 1) return AUK_RESOURCE_LIMIT;
    parser *child = malloc(sizeof(*child));
    if (!child) return AUK_NO_MEMORY;
    *child = *p;
    child->s = NULL;
    child->outer = allow_outer ? p : NULL;
    child->nesting++;
    child->aggregate_depth = 0;
    child->filtering = child->grouping = child->having = child->windowing = false;
    int start = p->plan->stages;
    auk_status rc = values ? values_query(child) : query_block(child);
    if (!rc) {
        *id = (uint16_t)(R_SOURCE + p->plan->stages - 1);
        for (unsigned j = (unsigned)start; j < p->plan->stages; ++j)
            memcpy(p->selected[j], child->selected[j], sizeof(p->selected[j]));
        p->at = child->at;
        for (int i = start; i < (int)p->plan->stages; i++) {
            if (p->plan->options[i].parent == UINT16_MAX && i != (int)p->plan->stages - 1)
                rc = fail(p, AUK_BINDING, "correlated set operations are unsupported");
        }
    }
    free(child);
    return rc;
}
static auk_status column_labels(parser *p, char labels[][AUK_NAME], unsigned count) {
    NEED(pop(p, '('), "expected (");
    unsigned i = 0;
    do {
        if (i == count) return fail(p, AUK_BINDING, "too many column aliases");
        TRY(sql_name(p, labels[i++]));
    } while (pop(p, ','));
    NEED(pop(p, ')'), "expected ) after column aliases");
    return AUK_OK;
}
bool sql_clause(tok t) {
    return word(t, "from") || word(t, "on") || word(t, "where") || word(t, "join") || word(t, "left") ||
           word(t, "inner") || word(t, "right") || word(t, "cross") || word(t, "group") || word(t, "having") ||
           word(t, "union") || word(t, "order") || word(t, "limit") || word(t, "offset") || word(t, "qualify") ||
           word(t, "except") || word(t, "intersect");
}
static auk_status series_input(parser *, uint16_t *, bool);
auk_status sql_relation_id(parser *p, int side, uint16_t *id) {
    char n[AUK_NAME] = {0};
    size_t qualifier = 0;
    *id = 0;
    int labels = 0;
    if ((word(current(p), "range") || word(current(p), "generate_series")) && p->tokens[p->at + 1].kind == '(') {
        bool inclusive = word(current(p), "generate_series");
        strcpy(n, inclusive ? "generate_series" : "range");
        TRY(series_input(p, id, inclusive));
    } else if (pop(p, '(')) {
        NEED(sql_nested_start(current(p)), "expected SELECT, WITH or VALUES in derived table");
        TRY(sql_nested(p, false, word(current(p), "values"), id));
        NEED(pop(p, ')'), "expected ) after derived table");
    } else if (word(current(p), "values") && p->tokens[p->at + 1].kind == '(') {
        TRY(sql_nested(p, false, true, id));
    } else {
        TRY(sql_name(p, n));
#ifdef AUK_AGENT
        if (ag_active() && !strcasecmp(n, "information_schema") && pop(p, '.')) {
            if (take(p, "tables")) strcpy(n, "information_schema.tables");
            else if (take(p, "columns")) strcpy(n, "information_schema.columns");
            else return fail(p, AUK_BINDING, "expected information_schema.tables or information_schema.columns");
        }
#endif
        /* Resolve only registered DuckDB names. Keep the last component
         * as the implicit table alias for column references. */
        while (pop(p, '.')) {
            char part[AUK_NAME];
            TRY(sql_name(p, part));
            qualifier = strlen(n) + 1;
            if (qualifier + strlen(part) >= AUK_NAME) return AUK_RESOURCE_LIMIT;
            n[qualifier - 1] = '.';
            strcpy(n + qualifier, part);
        }
        for (int i = p->ctes - 1; i >= 0; i--)
            if (!qualifier && !strcasecmp(n, p->cte[i])) {
                *id = (uint16_t)(R_SOURCE + p->result[i]);
                labels = p->cte_labels[i];
                break;
            }
        auk_program *a = p->plan;
        if (!*id) {
            source *s = r_find(p->cat, n);
            if (!s || (qualifier && !s->duck)) {
                if (p->inside_cte && p->ctes < R_STAGES && !strcasecmp(n, p->cte[p->ctes]))
                    return fail(p, AUK_BINDING, "Circular reference to CTE");
#ifdef AUK_AGENT
                if (ag_active()) ag_issue("UNKNOWN_TABLE", p->tokens[p->at - 1], NULL, NULL, NULL);
#endif
                return duck(p) ? fail(p, AUK_CATALOG_ERROR, r_detail("Table with name %s does not exist!", n))
                               : fail(p, AUK_BINDING, "unknown table");
            }
            for (unsigned i = 0; i < a->tables; i++)
                if (!strcasecmp(n, a->refs[i].name)) *id = (uint16_t)(i + 1);
            if (!*id) {
                if (a->tables == R_TABLES) return AUK_RESOURCE_LIMIT;
                a->refs[a->tables++] = s->spec;
                *id = (uint16_t)a->tables;
            }
        }
    }
    strcpy(p->alias[side], n + qualifier);
    tok t = current(p);
    /* Do not consume a join modifier as an implicit alias. Also leave
     * unsupported joins for the parser to reject at the keyword. */
    bool modifier = (word(t, "full") || word(t, "semi") || word(t, "anti") || word(t, "natural") ||
                     word(t, "asof") || word(t, "positional") || word(t, "outer") || word(t, "lateral")) &&
                    (word(p->tokens[p->at + 1], "join") || word(p->tokens[p->at + 1], "outer"));
    bool alias = take(p, "as") || (ident(t) && !sql_clause(t) && !modifier);
    if (alias) TRY(sql_name(p, p->alias[side]));
    if (side && *p->alias[side] && !strcasecmp(p->alias[0], p->alias[1]))
        return fail(p, AUK_BINDING, "duplicate table alias");
    const auk_schema *schema = r_fields(p->plan, *id);
    for (unsigned j = 0; j < schema->count; j++) strcpy(p->names[side][j], schema->fields[j].name);
    if (labels) {
        int after = p->at;
        p->at = labels;
        TRY(column_labels(p, p->names[side], schema->count));
        p->at = after;
    }
    if (alias && current(p).kind == '(') TRY(column_labels(p, p->names[side], schema->count));
    return AUK_OK;
}
int sql_resolve(const parser *p, const char *prefix, const char *col, dtype *type) {
    int base = 0, slot = -1;
    for (int side = 0; side < 2; side++) {
        if (side && p->s->outer >= R_SEMI && !p->binding_on) break;
        const auk_schema *s = r_fields(p->plan, side ? p->s->right : p->s->left);
        if (!s) break;
        for (unsigned i = 0; i < s->count; i++) {
            const char *alias = !side && *p->origin[i] ? p->origin[i] : p->alias[side];
            if ((!*prefix || !strcasecmp(prefix, alias)) && !strcasecmp(col, p->names[side][i])) {
                if (slot != -1) return -2;
                slot = base + (int)i;
                *type = s->fields[i].type;
            }
        }
        base += (int)s->count;
    }
    return slot;
}
auk_status sql_field_name(parser *p, char *prefix, char *col) {
    TRY(sql_name(p, col));
    if (duck(p) && p->at + 2 < p->n && current(p).kind == '.' && p->tokens[p->at + 2].kind == '(') return AUK_OK;
    if (pop(p, '.')) {
        strcpy(prefix, col);
        TRY(sql_name(p, col));
    }
    return AUK_OK;
}
auk_status sql_field(parser *p, int *slot) {
    char col[AUK_NAME], prefix[AUK_NAME] = {0};
    dtype type;
    TRY(sql_field_name(p, prefix, col));
    *slot = sql_resolve(p, prefix, col, &type);
    return *slot >= 0 ? AUK_OK : fail(p, AUK_BINDING, *slot == -2 ? "ambiguous column" : "unknown column");
}
auk_status sql_node(parser *p, ins n, uint16_t *out) {
    auk_program *a = p->plan;
    if (a->nodes >= R_NODES) return AUK_RESOURCE_LIMIT;
    auk_status rc = r_infer(a, p->s, &n);
    if (rc) return fail(p, rc, "invalid operand or parameter type");
    *out = (uint16_t)++a->nodes;
    a->code[*out] = n;
    return AUK_OK;
}
auk_status sql_project(parser *p, uint16_t id, bool alias) {
    stage *s = p->s;
    unsigned idx = s->schema.count;
    if (idx >= AUK_FIELDS) return AUK_RESOURCE_LIMIT;
    auk_field *f = &s->schema.fields[idx];
    ins n = p->plan->code[id];
    if (alias && (take(p, "as") || (duck(p) && ident(current(p)) && !sql_clause(current(p))))) {
        p->named[idx] = true;
        TRY(sql_name(p, f->name));
    } else if (n.op == OP_FIELD) {
        const auk_schema *l = r_fields(p->plan, s->left);
        int side = n.val >= l->count;
        strcpy(f->name, p->names[side][n.val - (side ? l->count : 0)]);
    } else snprintf(f->name, sizeof(f->name), "column%u", idx + 1);
    if ((p->plan->features & R_DUCK_TYPES) && n.op == OP_LIT && n.missing)
        p->plan->code[id].type = n.type = KIND(AUK_SQLNULL);
    f->type = n.type;
    s->values[idx] = id;
    s->schema.count++;
    return AUK_OK;
}
auk_status sql_start(parser *p) {
    if (p->plan->stages >= R_STAGES) return AUK_RESOURCE_LIMIT;
    p->s = p->plan->steps + p->plan->stages++;
    p->s->lo = (uint16_t)(p->plan->nodes + 1);
    return AUK_OK;
}
/* A generator owns only its argument expressions. The consumer streams
 * its BIGINT values, so no catalog registration or temporary table is needed. */
static auk_status series_input(parser *p, uint16_t *id, bool inclusive) {
    stage *parent = p->s;
    TRY(sql_start(p));
    stage *s = p->s;
    p->at += 2;
    uint16_t args[3] = {0};
    int count = 0;
    do {
        if (count == 3 || current(p).kind == ')')
            return fail(p, AUK_BINDING, "expected one to three integer bounds");
        TRY(sql_expr(p, 1, 0, &args[count++]));
    } while (pop(p, ','));
    NEED(pop(p, ')'), "expected ) after series bounds");
    if (count == 3) {
        const ins *step = p->plan->code + args[2];
        if (p->plan->code[args[0]].op == OP_LIT && !p->plan->code[args[0]].missing &&
            p->plan->code[args[1]].op == OP_LIT && !p->plan->code[args[1]].missing && step->op == OP_LIT &&
            !step->missing && !step->val && (step->type.id == AUK_INTEGER || step->type.id == AUK_BIGINT))
            return fail(p, AUK_BINDING, "interval cannot be 0!");
    }
    TRY(sql_node(p, (ins){.op = OP_SERIES, .val = inclusive, .a = args[0], .b = args[1], .c = args[2]},
                 s->values));
    s->schema.count = 1;
    s->schema.fields[0].type = KIND(AUK_BIGINT);
    strcpy(s->schema.fields[0].name, inclusive ? "generate_series" : "range");
    s->hi = p->plan->nodes + 1;
    *id = R_SOURCE + (uint16_t)(s - p->plan->steps);
    p->s = parent;
    return AUK_OK;
}
static auk_status append_union(parser *p, int left, int right, bool all) {
    TRY(sql_start(p));
    stage *s = p->s;
    s->left = (uint16_t)left;
    s->right = (uint16_t)right;
    s->concat = 1;
    s->distinct = !all;
    if (r_union_schema(p->plan, s, &s->schema)) return fail(p, AUK_BINDING, "incompatible UNION columns");
    s->hi = s->lo;
    return AUK_OK;
}

static auk_status values_query(parser *p) {
    NEED(take(p, "values"), "expected VALUES");
    TRY(sql_start(p));
    stage *s = p->s;
    stage_options *opt = p->plan->options + (s - p->plan->steps);
    unsigned at = s->lo, width = 0;
    do {
        NEED(pop(p, '('), "expected ( after VALUES");
        unsigned count = 0;
        do {
            if (count == AUK_FIELDS || at > R_NODES) return AUK_RESOURCE_LIMIT;
            uint16_t id;
            TRY(sql_expr(p, 1, 0, &id));
            p->plan->tuples[at++] = id;
            ++count;
        } while (pop(p, ','));
        NEED(pop(p, ')'), "expected ) after VALUES row");
        if (width && count != width) return fail(p, AUK_BINDING, "VALUES rows must have the same width");
        width = count;
        ++opt->value_rows;
    } while (pop(p, ','));
    s->hi = p->plan->nodes + 1;
    s->schema.count = width;
    for (unsigned j = 0; j < width; j++) {
        auk_field *field = s->schema.fields + j;
        bool untyped;
        TRY(r_values_type(p->plan, s, j, &field->type, &untyped));
        snprintf(field->name, AUK_NAME, "col%u", j);
    }
    return AUK_OK;
}

/* Replace each nested SELECT with a token pointing to its result stage.
 * Its closing token remains in the original array for diagnostics. */
static auk_status children(parser *p, int begin, int end) {
    int save = p->at, depth = 0;
    for (p->at = begin; p->at < end; p->at++) {
        tok *t = p->tokens + p->at;
        if (!depth && (word(*t, "union") || t->kind == ';' || t->kind == ')')) break;
        if (t->kind == '(' && sql_nested_start(p->tokens[p->at + 1])) {
            ++p->at;
            uint16_t ref;
            TRY(sql_nested(p, true, word(current(p), "values"), &ref));
            NEED(pop(p, ')'), "expected ) after subquery");
            t->kind = SUBQUERY;
            t->slot = ref - R_SOURCE;
            t->n = p->at;
            p->at--;
        } else if (t->kind == '(') ++depth;
        else if (t->kind == ')') --depth;
    }
    p->at = save;
    return AUK_OK;
}
static auk_status group_term(parser *p) {
    stage *s = p->s;
    if (s->ngroup == R_KEYS) return AUK_RESOURCE_LIMIT;
    tok t = current(p), next = p->tokens[p->at + 1];
    if (word(t, "default")) return fail(p, AUK_BINDING, "GROUP BY clause cannot contain DEFAULT");
    bool alone = !next.kind || next.kind == ',' || next.kind == ')' || next.kind == ';' || sql_clause(next);
    uint16_t id = 0;
    if (t.kind == NUM && alone && !memchr(t.p, '.', t.n)) {
        int64_t pos;
        if (!auk_parse_i64(t.p, t.n, &pos) || pos < 1 || pos > s->schema.count)
            return fail(p, AUK_BINDING,
                        r_detail("GROUP BY term out of range - should be between 1 and %u", s->schema.count));
        id = s->values[pos - 1];
        p->at++;
    } else if (ident(t) && next.kind != '.' && next.kind != '(') {
        char label[AUK_NAME];
        dtype type;
        TRY(sql_copy_tok(t, label, sizeof(label)));
        if (sql_resolve(p, "", label, &type) == -1) {
            for (unsigned i = 0; i < s->schema.count; i++)
                if (!strcasecmp(label, s->schema.fields[i].name)) {
                    if (!alone)
                        return fail(p, AUK_BINDING,
                                    "aliases cannot be used as part of an expression in the GROUP BY");
                    if (id) return fail(p, AUK_BINDING, "ambiguous grouping alias");
                    id = s->values[i];
                }
            if (id) p->at++;
        }
    }
    if (!id) {
        p->grouping = true;
        TRY(sql_expr(p, 1, 0, &id));
        p->grouping = false;
    }
    if (r_agg_op(p->plan->code[id].op)) return fail(p, AUK_BINDING, "GROUP BY clause cannot contain aggregates");
    if (p->plan->code[id].op == OP_FIELD) s->groups[s->ngroup] = (uint8_t)p->plan->code[id].val;
    else p->plan->options[s - p->plan->steps].group[s->ngroup] = id;
    s->ngroup++;
    return AUK_OK;
}

/* An aggregate whose only column references are to the enclosing
 * SELECT belongs to that SELECT. Children are bound first, so move the
 * expression tree when its parent's instruction interval opens. The
 * original result slot remains a typed reference for the child. */
static auk_status move_outer(parser *p, unsigned id, unsigned depth, uint16_t *dest) {
    if (!id) return AUK_OK;
    if (depth > R_DEPTH) return AUK_RESOURCE_LIMIT;
    ins *original = p->plan->code + id;
    ins copy = *original;
    if (copy.op == OP_OUTER) copy.op = OP_FIELD;
    TRY(move_outer(p, copy.a, depth + 1, &copy.a));
    TRY(move_outer(p, copy.b, depth + 1, &copy.b));
    TRY(move_outer(p, copy.c, depth + 1, &copy.c));
    TRY(sql_node(p, copy, dest));
    *original = (ins){.op = OP_LIT, .type = KIND(AUK_BIGINT)};
    return AUK_OK;
}

static auk_status lift_aggregates(parser *p, unsigned child) {
    const stage *s = p->plan->steps + child;
    enum { LOCAL = 1, OUTER = 2 };
    uint8_t scope[R_NODES + 1] = {0};
    for (unsigned i = s->lo; i < s->hi; i++) {
        ins *n = p->plan->code + i;
        if (n->op == OP_OUTER) scope[i] = OUTER;
        else if (n->op == OP_FIELD || n->op == OP_PARENT_AGG || (n->op >= OP_SCALAR && n->op <= OP_WINDOW))
            scope[i] = LOCAL;
        else scope[i] = scope[n->a] | scope[n->b] | scope[n->c];
        if (r_agg_op(n->op) && scope[i] == OUTER) {
            dtype type = n->type;
            uint16_t target;
            TRY(move_outer(p, i, 1, &target));
            *n = (ins){.op = OP_PARENT_AGG, .type = type, .val = target};
        }
    }
    return AUK_OK;
}

static auk_status select_part(parser *p) {
    NEED(take(p, "select"), "expected SELECT");
    stage input = {0};
    bool on = false, cross = false;
    stage *s = p->s = &input;
    memset(p->alias, 0, sizeof(p->alias));
    memset(p->origin, 0, sizeof(p->origin));
    memset(p->named, 0, sizeof(p->named));
    s->distinct = take(p, "distinct");
    int begin = p->at, level = 0;
    /* Only a top-level FROM starts an input clause. Stop before the next
     * CTE or set-operation branch and preserve FROM inside comparisons. */
    while (p->at < p->n) {
        tok t = current(p);
        if (!level) {
            if (t.kind == ')' || t.kind == ';' || word(t, "where") || word(t, "group") || word(t, "having") ||
                word(t, "order") || word(t, "limit") || word(t, "offset") || word(t, "qualify") ||
                word(t, "union") || word(t, "except") || word(t, "intersect"))
                break;
            if (word(t, "from") && (p->at == begin || !word(p->tokens[p->at - 1], "distinct"))) break;
        }
        if (t.kind == '(') level++;
        if (t.kind == ')') level--;
        p->at++;
    }
    int end = p->at;
    NEED(end != begin, "SELECT clause without selection list");
    unsigned width = 0;
    uint8_t star_slots[AUK_FIELDS];
    for (unsigned i = 0; i < AUK_FIELDS; i++) star_slots[i] = (uint8_t)i;
    if (take(p, "from")) {
        TRY(sql_relation_id(p, 0, &s->left));
        const auk_schema *l = r_fields(p->plan, s->left);
        width = l->count;
        if (current(p).kind == ',') {
            TRY(sql_join_list(p, s, begin, end, &width, star_slots, &cross));
        } else if (word(current(p), "left") || word(current(p), "inner") || word(current(p), "right") ||
                   word(current(p), "cross") || word(current(p), "join") || word(current(p), "full") ||
                   word(current(p), "semi") || word(current(p), "anti")) {
            bool reverse = take(p, "right");
            if (reverse || take(p, "left")) s->outer = R_LEFT;
            else if (take(p, "full")) s->outer = R_FULL;
            else if (take(p, "semi")) s->outer = R_SEMI;
            else if (take(p, "anti")) s->outer = R_ANTI;
            else if (!take(p, "inner")) cross = take(p, "cross");
            if (s->outer == R_LEFT || s->outer == R_FULL) take(p, "outer");
            NEED(take(p, "join"), "expected JOIN");
            TRY(sql_relation_id(p, 1, &s->right));
            if (s->outer < R_SEMI) width += r_fields(p->plan, s->right)->count;
            if (reverse) sql_reverse_join(p, s, star_slots, l->count, width);
            if (!cross) {
                NEED(take(p, "on"), "expected ON");
                unsigned left = r_fields(p->plan, s->left)->count;
                int condition = p->at;
                if (s->outer >= R_FULL || !sql_equality_prefix(p, s, (int)left)) on = true;
                else if (take(p, "and")) {
                    TRY(sql_filter_right(p, s, left, &on));
                    if (on) p->at = condition;
                }
            }
        }
    }
    int after = p->at;
    unsigned first = p->plan->stages;
    p->select_begin = begin;
    p->select_end = end;
    TRY(children(p, begin, end));
    TRY(children(p, after, p->n));
    TRY(sql_start(p));
    s = p->s;
    uint16_t lo = s->lo;
    *s = input;
    s->lo = lo;
    for (unsigned j = first; j + 1 < p->plan->stages; j++)
        if (p->plan->options[j].parent == UINT16_MAX) {
            p->plan->options[j].parent = p->plan->stages;
            TRY(lift_aggregates(p, j));
        }
    join_clause *join = p->plan->joins + (s - p->plan->steps);
    join->nested = cross;
    if (on) {
        p->at = after;
        p->binding_on = true;
        TRY(sql_bind_on(p, join));
        p->binding_on = false;
        after = p->at;
    }
    p->at = begin;
    do {
        if (pop(p, '*')) {
            if (!width) return fail(p, AUK_BINDING, "SELECT * requires a table");
            if (width > AUK_FIELDS) return AUK_RESOURCE_LIMIT;
            for (unsigned i = 0; i < width; i++) {
                uint16_t id;
                TRY(sql_node(p, (ins){.op = OP_FIELD, .val = star_slots[i]}, &id));
                TRY(sql_project(p, id, false));
            }
        } else {
            uint16_t id;
            int first_token = p->at;
            TRY(sql_expr(p, 1, 0, &id));
            int length = p->at - first_token;
            TRY(sql_project(p, id, true));
            p->selected[s - p->plan->steps][s->schema.count - 1] =
                (selection){(uint16_t)first_token, (uint16_t)length};
        }
    } while (pop(p, ','));
    NEED(p->at == end, "expected comma or AS in select list");
    p->at = after;
    if (take(p, "where")) {
        p->filtering = true;
        TRY(sql_expr(p, 1, 0, &s->filter));
        TRY(sql_condition_type(p, &s->filter));
        p->filtering = false;
    }
    if (take(p, "group")) {
        NEED(take(p, "by"), "expected BY");
#ifdef AUK_AGENT
        if (ag_active() && take(p, "all")) {
            bool contains[R_NODES + 1] = {0}, fields[R_NODES + 1] = {0};
            for (unsigned i = s->lo; i <= p->plan->nodes; i++) {
                const ins *x = p->plan->code + i;
                contains[i] = r_agg_op(x->op) || contains[x->a] || contains[x->b] || contains[x->c];
                fields[i] = x->op == OP_FIELD || fields[x->a] || fields[x->b] || fields[x->c];
            }
            for (unsigned i = 0; i < s->schema.count; i++) {
                unsigned id = s->values[i];
                const ins *x = p->plan->code + id;
                if (contains[id] || !fields[id]) continue;
                if (s->ngroup >= R_KEYS) return AUK_RESOURCE_LIMIT;
                if (x->op == OP_FIELD) s->groups[s->ngroup] = (uint8_t)x->val;
                else p->plan->options[s - p->plan->steps].group[s->ngroup] = id;
                s->ngroup++;
            }
        } else
#endif
            do { TRY(group_term(p)); } while (pop(p, ','));
    }
    if (take(p, "having")) {
        p->having = true;
        TRY(sql_expr(p, 1, 0, &s->having));
        TRY(sql_condition_type(p, &s->having));
        p->having = false;
    }
    s->hi = (uint16_t)(p->plan->nodes + 1);
    if (take(p, "qualify")) {
        bool window = false;
        for (unsigned i = 0; i < s->schema.count; i++)
            if (p->plan->code[s->values[i]].op == OP_WINDOW) window = true;
        if (!window) return fail(p, AUK_BINDING, "QUALIFY requires a projected window function");
        /* Lower the post-window predicate to a filter over the projection.
         * DISTINCT, final sorting and limits belong to the outer stage. */
        int inner = (int)p->plan->stages - 1;
        TRY(sql_start(p));
        p->s->left = (uint16_t)(R_SOURCE + inner);
        p->s->distinct = s->distinct;
        s->distinct = 0;
        p->alias[0][0] = 0;
        memset(p->origin, 0, sizeof(p->origin));
        for (unsigned i = 0; i < s->schema.count; i++) {
            strcpy(p->names[0][i], s->schema.fields[i].name);
            uint16_t id;
            TRY(sql_node(p, (ins){.op = OP_FIELD, .val = i}, &id));
            TRY(sql_project(p, id, false));
        }
        p->filtering = true;
        TRY(sql_expr(p, 1, 0, &p->s->filter));
        p->filtering = false;
        p->s->hi = p->plan->nodes + 1;
    }
    return AUK_OK;
}
/* A set result can be ordered by a name or projected expression from
 * either branch. Match a complete key, including literal contents. */
static int union_key(parser *p, unsigned at, unsigned end, const stage *s) {
    if (s->concat) {
        int a = union_key(p, at, end, p->plan->steps + (s->left - R_SOURCE));
        int b = union_key(p, at, end, p->plan->steps + (s->right - R_SOURCE));
        return a == -1 ? b : b == -1 || b == a ? a : -2;
    }
    int found = -1;
    for (unsigned j = 0; j < s->schema.count; ++j) {
        selection v = p->selected[s - p->plan->steps][j];
        bool match = end == at + 1 && sql_name_is(p->tokens[at], s->schema.fields[j].name);
        if (!match && v.length && v.length == end - at) {
            match = true;
            for (unsigned i = 0; i < v.length; ++i) {
                tok x = p->tokens[v.start + i], y = p->tokens[at + i];
                if (x.kind != y.kind || x.n != y.n || x.kind == SUBQUERY || (x.kind == '?' && x.slot != y.slot) ||
                    (x.kind == ID ? strncasecmp(x.p, y.p, x.n) : memcmp(x.p, y.p, x.n))) {
                    match = false;
                    break;
                }
            }
        }
        if (match) {
            if (found >= 0) return -2;
            found = (int)j;
        }
    }
    return found;
}

static int union_order(parser *p, const stage *s) {
    int end = p->at, depth = 0;
    while (end < p->n) {
        tok t = p->tokens[end];
        if (!depth && (t.kind == ',' || t.kind == ')' || t.kind == ';' || word(t, "desc") || word(t, "asc") ||
                       word(t, "nulls") || word(t, "limit") || word(t, "offset")))
            break;
        depth += (t.kind == '(') - (t.kind == ')');
        ++end;
    }
    int pos = union_key(p, (unsigned)p->at, (unsigned)end, s);
    if (pos >= 0) p->at = end;
    return pos;
}

static auk_status query(parser *p) {
    TRY(select_part(p));
    while (take(p, "union")) {
        bool all = take(p, "all");
        if (!all) take(p, "distinct");
        int left = R_SOURCE + (int)p->plan->stages - 1;
        if (pop(p, '(')) {
            uint16_t branch;
            TRY(sql_nested(p, false, word(current(p), "values"), &branch));
            NEED(pop(p, ')'), "expected ) after UNION branch");
        } else TRY(select_part(p));
        int right = R_SOURCE + (int)p->plan->stages - 1;
        TRY(append_union(p, left, right, all));
    }
    stage *s = p->s;
    if (take(p, "order")) {
        NEED(take(p, "by"), "expected BY");
        const stage *combined = NULL;
        if (duck(p) && s->concat) {
            combined = s;
            TRY(sql_start(p));
            s = p->s;
            s->left = (uint16_t)(R_SOURCE + (combined - p->plan->steps));
            memset(p->alias, 0, sizeof(p->alias));
            memset(p->origin, 0, sizeof(p->origin));
            memset(p->named, 0, sizeof(p->named));
            for (unsigned i = 0; i < combined->schema.count; ++i) {
                strcpy(p->names[0][i], combined->schema.fields[i].name);
                uint16_t id;
                TRY(sql_node(p, (ins){.op = OP_FIELD, .val = i}, &id));
                TRY(sql_project(p, id, false));
            }
        }
        if (duck(p) && take(p, "all")) {
            sort_key k = {.first = p->options.nulls_first, .desc = take(p, "desc")};
            if (!k.desc) take(p, "asc");
            if (take(p, "nulls")) {
                k.first = take(p, "first");
                NEED(k.first || take(p, "last"), "expected FIRST or LAST");
            }
            for (unsigned j = 0; j < s->schema.count; j++) {
                k.index = (uint8_t)j;
                s->order[s->norder++] = k;
            }
        } else do {
                if (s->norder == R_KEYS) return AUK_RESOURCE_LIMIT;
                sort_key *k = &s->order[s->norder++];
                int pos = -1;
                k->first = p->options.nulls_first;
                tok t = current(p);
                tok after = p->tokens[p->at + 1];
                bool standalone = !after.kind || after.kind == ',' || after.kind == ')' || after.kind == ';' ||
                                  word(after, "asc") || word(after, "desc") || word(after, "nulls") ||
                                  word(after, "limit") || word(after, "offset");
                if (t.kind == NUM && standalone) {
                    int64_t v;
                    NEED(auk_parse_i64(t.p, t.n, &v) && v >= 1 && v <= s->schema.count,
                         "invalid ORDER BY number");
                    pos = (int)v - 1;
                    p->at++;
                } else if (ident(t) && standalone) {
                    char key[AUK_NAME];
                    TRY(sql_copy_tok(t, key, sizeof(key)));
                    for (unsigned i = 0; i < s->schema.count; i++)
                        if (!strcasecmp(key, s->schema.fields[i].name)) {
                            if (pos != -1) {
                                if (s->concat || p->named[pos] == p->named[i])
                                    return fail(p, AUK_BINDING, "ambiguous ORDER BY name");
                                if (p->named[pos]) continue;
                            }
                            pos = (int)i;
                        }
                    if (pos != -1) p->at++;
                }
                if (pos < 0 && combined) {
                    pos = union_order(p, combined);
                    if (pos == -2) return fail(p, AUK_BINDING, "ambiguous UNION ordering");
                }
                if (pos < 0) {
                    if (s->concat) return fail(p, AUK_BINDING, "UNION ordering requires an output column");
                    uint16_t id;
                    TRY(sql_expr(p, 1, 0, &id));
                    ins n = p->plan->code[id];
                    if (duck(p) && !p->options.allow_non_integer_order && n.op == OP_LIT &&
                        (n.missing || !r_integer(n.type)))
                        return fail(p, AUK_BINDING, "ORDER BY non-integer literal has no effect");
                    if (n.op == OP_FIELD)
                        for (unsigned i = 0; i < s->schema.count; i++) {
                            ins selected = p->plan->code[s->values[i]];
                            if (selected.op == OP_FIELD && selected.val == n.val) pos = (int)i;
                        }
                    if (pos < 0) {
                        pos = (int)s->schema.count + s->hidden;
                        s->extra[s->hidden++] = id;
                    }
                }
                k->index = (uint8_t)pos;
                k->desc = take(p, "desc");
                if (!k->desc) take(p, "asc");
                if (take(p, "nulls")) {
                    k->first = take(p, "first");
                    NEED(k->first || take(p, "last"), "expected FIRST or LAST");
                }
            } while (pop(p, ','));
    }
    bool has_limit = take(p, "limit");
    if (has_limit || word(current(p), "offset")) {
        if (has_limit) {
            if (sql_aggregate_op(current(p)))
                return fail(p, AUK_BINDING, "Aggregate functions are not supported here");
            if (word(current(p), "row_number"))
                return fail(p, AUK_BINDING, "Window functions are not supported here");
            if (word(current(p), "date"))
                return fail(p, AUK_CONVERSION, "Unimplemented type for cast (DATE -> BIGINT)");
            if (ident(current(p))) return fail(p, AUK_BINDING, "Referenced column not found in the LIMIT scope");
            NEED(current(p).kind == NUM || current(p).kind == '?' || current(p).kind == SUBQUERY,
                 "expected LIMIT value");
            if (duck(p) && !s->concat) TRY(sql_expr(p, 1, 0, &s->limit));
            else TRY(sql_primary(p, 0, &s->limit));
        }
        if (take(p, "offset")) {
            NEED(current(p).kind == NUM || current(p).kind == '?' || current(p).kind == SUBQUERY,
                 "expected OFFSET value");
            TRY(sql_primary(p, 0, &p->plan->options[s - p->plan->steps].offset));
        }
    }
    s->hi = (uint16_t)(p->plan->nodes + 1);
    return AUK_OK;
}
static auk_status query_block(parser *p) {
    int local = p->ctes;
    if (take(p, "with")) {
        if (duck(p)) take(p, "recursive"); /* Acyclic entries are still ordinary CTEs. */
        do {
            if (p->ctes >= R_STAGES) return AUK_RESOURCE_LIMIT;
            char *label = p->cte[p->ctes];
            TRY(sql_name(p, label));
            for (int i = local; i < p->ctes; i++)
                if (!strcasecmp(label, p->cte[i]))
                    return fail(p, AUK_SYNTAX, r_detail("Duplicate CTE name \"%s\"", label));
            int labels = 0;
            unsigned count = 0;
            if (current(p).kind == '(') {
                labels = p->at++;
                do {
                    char column[AUK_NAME];
                    TRY(sql_name(p, column));
                    count++;
                } while (pop(p, ','));
                NEED(pop(p, ')'), "expected ) after CTE column names");
            }
            NEED(take(p, "as") && pop(p, '('), "expected AS (");
            p->inside_cte = true;
            uint16_t ref;
            TRY(sql_nested(p, false, word(current(p), "values"), &ref));
            p->inside_cte = false;
            NEED(pop(p, ')'), "expected ) after CTE");
            if (count > r_fields(p->plan, ref)->count) return fail(p, AUK_BINDING, "too many CTE column names");
            p->cte_labels[p->ctes] = labels;
            p->result[p->ctes++] = ref - R_SOURCE;
        } while (pop(p, ','));
    }
    return word(current(p), "values") ? values_query(p) : query(p);
}
static auk_status parse(parser *p) {
    TRY(sql_lex(p));
    if ((unsigned)p->params != p->plan->params) return AUK_ARGUMENT_COUNT;
    p->plan->explain = take(p, "explain");
    TRY(query_block(p));
    pop(p, ';');
    NEED(!current(p).kind, "unexpected token");
    const char *reason = NULL;
    auk_status rc = r_check_program(p->cat, p->plan, &reason);
    return rc ? fail(p, rc, reason ? reason : "incompatible query types, grouping or sort keys") : AUK_OK;
}
auk_status auk_compile_ex(const auk_catalog *catalog, const char *sql, const dtype *args, size_t n,
                            const auk_compile_options *options, auk_program **out, auk_error *error) {
    if (error) *error = (auk_error){0};
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!catalog || !sql || n > R_PARAMS || (n && !args)) return AUK_INVALID;
    for (size_t i = 0; i < n; i++)
        if (!r_type(args[i])) return AUK_INVALID;
    if (options && options->dialect != AUK_NATIVE && options->dialect != AUK_DUCKDB_2) return AUK_INVALID;
    parser *p = calloc(1, sizeof(*p));
    if (!p) return AUK_NO_MEMORY;
    p->tokens = calloc(TOKENS, sizeof(tok));
    if (!p->tokens) {
        free(p);
        return AUK_NO_MEMORY;
    }
    p->plan = calloc(1, sizeof(auk_program));
    if (!p->plan) {
        free(p->tokens);
        free(p);
        return AUK_NO_MEMORY;
    }
    if (options) p->options = *options;
    p->plan->features =
        (duck(p) ? R_DUCK | R_DUCK_TYPES : 0) | (p->options.null_on_division_by_zero ? R_NULL_DIV : 0);
    if (duck(p) && p->options.scalar_subquery_first) p->plan->features |= R_SCALAR_FIRST;
    if (duck(p) && !p->options.compact_decimals) p->plan->features |= R_WIDE_DECIMAL;
    p->sql = sql;
    p->cat = catalog;
    p->error = error;
    p->plan->params = (uint32_t)n;
    if (n) memcpy(p->plan->args, args, n * sizeof(*args));
    auk_status rc = parse(p);
    if (!rc) *out = p->plan;
    else free(p->plan);
    free(p->tokens);
    free(p);
    return rc;
}

auk_status auk_compile(const auk_catalog *c, const char *sql, const dtype *args, size_t n, auk_program **out,
                         auk_error *error) {
    return auk_compile_ex(c, sql, args, n, NULL, out, error);
}
