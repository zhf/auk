#include "agent.h"

/* Prefer close spellings. Only names visible to the binder are candidates. */
static unsigned distance(tok token, const char *name) {
    if (token.n >= AUK_NAME) return AUK_NAME;
    unsigned d[AUK_NAME], n = (unsigned)strlen(name);
    for (unsigned j = 0; j <= n; j++) d[j] = j;
    for (unsigned i = 1; i <= token.n; i++) {
        unsigned prev = d[0];
        d[0] = i;
        for (unsigned j = 1; j <= n; j++) {
            unsigned x = d[j], v = (x < d[j - 1] ? x : d[j - 1]) + 1;
            prev += strncasecmp(token.p + i - 1, name + j - 1, 1) != 0;
            d[j] = prev < v ? prev : v;
            prev = x;
        }
    }
    return d[n];
}

static void offer(problem *d, const char *name) {
    unsigned score = distance(d->token, name), i = 0;
    while (i < d->count && distance(d->token, d->names[i]) <= score) {
        if (!strcmp(name, d->names[i])) return;
        i++;
    }
    if (i == AG_NAMES) return;
    if (d->count < AG_NAMES) d->count++;
    for (unsigned k = d->count - 1; k > i; k--) strcpy(d->names[k], d->names[k - 1]);
    strcpy(d->names[i], name);
}

void ag_issue(const char *code, tok t, const auk_schema *left, const auk_schema *right, const char *table) {
    agent *a = ag_current();
    if (a->errors >= AG_ERRORS) return;
    problem *d = a->problems + a->errors++;
    d->code = code;
    d->token = t;
    if (!strcmp(code, "UNSUPPORTED_FUNCTION")) {
        if (word(t, "date_format")) d->hint = "Use strftime(date, '%Y-%m') for a year and month";
        return;
    }
    if (!strcmp(code, "UNKNOWN_TABLE")) {
        d->hint = "Use inspect to list granted files";
        for (unsigned i = 0; i < a->available; i++) offer(d, a->names[i]);
    }
    if (table) strcpy(d->table, table);
    for (unsigned j = 0; left && j < left->count; j++) offer(d, left->fields[j].name);
    for (unsigned j = 0; right && j < right->count; j++) offer(d, right->fields[j].name);
}

static cell text(const char *s) { return (cell){.as.text = s, .length = (uint32_t)strlen(s)}; }

auk_status ag_metadata(const source *src, visitor emit, void *ctx) {
    agent *a = ag_current();
    for (unsigned k = 0; k < a->count; k++) {
        const relation *r = &a->tables[k].src->spec;
        cell row[5] = {text("main"), text(r->name)};
        if (src->spec.schema.count == 3) {
            row[2] = text("BASE TABLE");
            TRY(emit(ctx, row));
        } else
            for (unsigned i = 0; i < r->schema.count; i++) {
                char buf[32];
                row[2] = text(r->schema.fields[i].name);
                row[3] = text(r_type_name(r->schema.fields[i].type, buf));
                row[4].as.i = i + 1;
                TRY(emit(ctx, row));
            }
    }
    return AUK_OK;
}

static auk_status metadata(agent *a, bool columns) {
    const char *name = columns ? "information_schema.columns" : "information_schema.tables";
    if (r_find(a->cat, name)) return ag_fail(a, "DUPLICATE_TABLE", "Reserved metadata name");
    const char *fields[] = {"table_schema", "table_name", columns ? "column_name" : "table_type", "data_type",
                            "ordinal_position"};
    source s = {.kind = R_META};
    s.spec.schema.count = columns ? 5 : 3;
    for (unsigned i = 0; i < s.spec.schema.count; i++) {
        strcpy(s.spec.schema.fields[i].name, fields[i]);
        s.spec.schema.fields[i].type = KIND(i == 4 ? AUK_BIGINT : AUK_TEXT);
    }
    return r_register(a->cat, name, &s);
}

static auk_status describe(agent *a, const char *p, const char *end, char *sql, size_t size) {
    tok name, next;
    p = sql_token(&name, p, end, AUK_DUCKDB_2, true, false);
    p = sql_token(&next, p, end, AUK_DUCKDB_2, true, false);
    if (next.kind == ';') sql_token(&next, p, end, AUK_DUCKDB_2, true, false);
    if ((name.kind != ID && name.kind != QID) || next.kind)
        return ag_fail(a, "SYNTAX_ERROR", "Expected DESCRIBE table");
    for (unsigned i = 0; i < a->count; i++) {
        const char *s = a->tables[i].src->spec.name;
        if (strlen(s) != name.n || strncasecmp(name.p, s, name.n)) continue;
        char literal[2 * AUK_NAME];
        unsigned j = 0;
        for (; *s; s++) {
            if (*s == 39) literal[j++] = 39;
            literal[j++] = *s;
        }
        literal[j] = 0;
        int n = snprintf(sql, size,
                         "SELECT column_name,data_type AS column_type FROM information_schema.columns WHERE "
                         "table_name='%s' ORDER BY ordinal_position",
                         literal);
        return n < 0 || (size_t)n >= size ? AUK_RESOURCE_LIMIT : AUK_OK;
    }
    ag_issue("UNKNOWN_TABLE", name, NULL, NULL, NULL);
    return AUK_CATALOG_ERROR;
}

static auk_status execute(agent *a, auk_program *p) {
    if (a->request->plan) p->explain = true;
    if (p->explain && a->task->name) return ag_fail(a, "INVALID_REQUEST", "Cannot keep an execution plan");
    for (unsigned i = 0; i < p->stages && !p->explain; i++) {
        const stage *s = p->steps + i;
        if (s->right && !s->concat && p->joins[i].nested && !p->joins[i].predicate && !s->filter)
            return ag_fail(a, "ROW_BUDGET",
                           "Unrestricted Cartesian product. Add a join predicate or inspect the plan");
    }
    a->last = p->steps + p->stages - 1;
    const stage *last = a->last;
    if (last->left && !last->right && last->left < R_SOURCE && last->filter) {
        const ins *test = p->code + last->filter;
        const ins *col = p->code + test->a;
        if (test->op == OP_EQ && col->op == OP_FIELD && col->type.id == AUK_TEXT &&
            p->code[test->b].op == OP_LIT) {
            a->filter_index = (int)col->val;
            a->filter_field = r_fields(p, last->left)->fields[col->val].name;
        }
    }
    auk_run_options opts = {.max_bytes = a->policy->memory_bytes,
                            .no_prune = a->request->no_prune,
                            .spill = a->policy->scratch_bytes > 0};
    if (a->assertion && p->explain) return ag_fail(a, "ASSERT_SHAPE", "An assertion must return a single boolean");
    if (a->task->name || (a->assertion && a->store >= 0)) TRY(ag_trace_start(a, p));
    auk_output *out = NULL;
    auk_status rc = auk_run(a->cat, p, NULL, 0, &opts, &out, &a->error);
    if (!rc) rc = a->assertion ? ag_check_assertion(a, out) : ag_result(a, p, out);
    auk_output_destroy(out);
    return rc;
}

auk_status ag_query(agent *a) {
    const char *sql = a->request->sql;
    if (!sql || !*sql) return ag_fail(a, "INVALID_REQUEST", "Provide one read-only SQL statement");
    size_t len = strlen(sql);
    if (len > 1024 * 1024) return AUK_RESOURCE_LIMIT;
    if (!auk_valid_text(sql, len)) return ag_fail(a, "INVALID_INPUT", "SQL must be UTF-8");
    const char *end = sql + len;
    tok first;
    const char *p = sql_token(&first, sql, end, AUK_DUCKDB_2, true, false);
    bool desc = word(first, "describe");
    if (!desc && !word(first, "select") && !word(first, "with") && !word(first, "values") &&
        !word(first, "explain"))
        return ag_fail(a, "READ_ONLY", "Use SELECT, WITH, VALUES, DESCRIBE or EXPLAIN");
    bool tables = false, columns = desc;
    tok prev = first;
    for (const char *q = p; q < end;) {
        tok t;
        q = sql_token(&t, q, end, AUK_DUCKDB_2, true, false);
        if ((word(prev, "from") || word(prev, "join")) && t.kind == STR)
            return ag_fail(a, "ACCESS_DENIED", "Use a registered table name instead of a path");
        if (t.kind == '.' && word(prev, "information_schema")) {
            tok next;
            sql_token(&next, q, end, AUK_DUCKDB_2, true, false);
            tables |= word(next, "tables");
            columns |= word(next, "columns");
        }
        prev = t;
    }
    TRY(ag_discover(a));
    if (tables) TRY(metadata(a, false));
    if (columns) TRY(metadata(a, true));
    char generated[384];
    if (desc) {
        TRY(describe(a, p, end, generated, sizeof(generated)));
        sql = generated;
    }
    auk_program *program = NULL;
    auk_compile_options opts = {.dialect = AUK_DUCKDB_2};
    auk_status rc = auk_compile_ex(a->cat, sql, NULL, 0, &opts, &program, &a->error);
    if (a->errors) rc = AUK_BINDING;
    if (!rc) rc = execute(a, program);
    auk_program_destroy(program);
    return rc;
}
