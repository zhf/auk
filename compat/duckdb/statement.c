#include "adapter.h"
#include "integer.h"
#include "lex.h"

/* Only placeholder tokens change. Actual parameter bytes never enter SQL. */
typedef struct {
    const char *at[R_PARAMS];
    enum { NONE, POSITIONAL, NUMBERED, NAMED } style;
} tokens;

static auk_status fail(auk_error *e, auk_status status, const char *message) {
    e->message = message;
    return status;
}
static const char *space(const char *p) {
    while (sql_space((unsigned char)*p)) ++p;
    return p;
}
static bool keyword(const char **cursor, const char *s) {
    const char *p = space(*cursor);
    size_t n = strlen(s);
    if (strncasecmp(p, s, n) || sql_part(p[n])) return false;
    *cursor = space(p + n);
    return true;
}
static bool punct(const char **cursor, char ch) {
    const char *p = space(*cursor);
    if (*p != ch) return false;
    *cursor = space(p + 1);
    return true;
}
static bool identifier(const char **cursor, char *name) {
    const char *p = space(*cursor);
    size_t n = 0;
    if (*p == '"') {
        p++;
        for (;;) {
            if (!*p) return false;
            if (*p == '"') {
                p++;
                if (*p != '"') break;
            }
            if (n + 1 >= AUK_NAME) return false;
            name[n++] = *p++;
        }
    } else {
        if (!sql_letter(*p)) return false;
        while (sql_part(*p)) {
            if (n + 1 >= AUK_NAME) return false;
            name[n++] = *p++;
        }
    }
    if (!n) return false;
    name[n] = 0;
    *cursor = space(p);
    return true;
}
static bool parse_type(const char **cursor, dtype *t, bool compact) {
    const char *p = *cursor;
    char name[AUK_NAME];
    if (!identifier(&p, name)) return false;
    if (!strcasecmp(name, "decimal") || !strcasecmp(name, "numeric")) {
        int64_t width = 18, scale = 3;
        if (punct(&p, '(')) {
            size_t n = strspn(p, "0123456789");
            if (!auk_parse_i64(p, n, &width)) return false;
            p += n;
            scale = 0;
            if (punct(&p, ',')) {
                n = strspn(p, "0123456789");
                if (!auk_parse_i64(p, n, &scale)) return false;
                p += n;
            }
            if (!punct(&p, ')')) return false;
        }
        if (width < 1 || width > (compact ? 18 : 38) || scale > width) return false;
        *t = (dtype){AUK_DECIMAL, (uint8_t)width, (uint8_t)scale};
    } else if (!strcasecmp(name, "bool")) *t = KIND(AUK_BOOLEAN);
    else if (!strcasecmp(name, "time")) *t = KIND(AUK_TIME);
    else if (!strcasecmp(name, "smallint")) *t = KIND(AUK_SMALLINT);
    else if (auk_dtype_parse(name, t)) return false;
    if (t->id == AUK_TIMESTAMP && keyword(&p, "with")) {
        if (!keyword(&p, "time") || !keyword(&p, "zone")) return false;
        *t = KIND(AUK_TIMESTAMP_TZ);
    }
    *cursor = p;
    return true;
}

static bool parameter(dc_statement *s, tokens *ts, const char **cursor) {
    if (s->slots == R_PARAMS) return false;
    const char *p = *cursor;
    bool positional = *p++ == '?';
    const char *begin = p;
    if (!positional)
        while (sql_part(*p)) p++;
    size_t n = (size_t)(p - begin);
    if (!positional && (!n || n >= AUK_NAME)) return false;
    unsigned index = s->count;
    if (positional) {
        if (ts->style != NONE && ts->style != POSITIONAL) return false;
        ts->style = POSITIONAL;
    } else if (sql_digit((unsigned char)*begin)) {
        if (ts->style != NONE && ts->style != NUMBERED) return false;
        ts->style = NUMBERED;
        int64_t v;
        if (!auk_parse_i64(begin, n, &v) || v < 1 || v > R_PARAMS) return false;
        index = (unsigned)v - 1;
    } else {
        if (ts->style != NONE && ts->style != NAMED) return false;
        ts->style = NAMED;
        for (unsigned i = 0; i < s->count; i++)
            if (strlen(s->param[i].name) == n && !strncasecmp(s->param[i].name, begin, n)) {
                index = i;
                break;
            }
    }
    if (index >= R_PARAMS) return false;
    if (index >= s->count) s->count = (uint8_t)(index + 1);
    if (positional) snprintf(s->param[index].name, AUK_NAME, "%u", index + 1);
    else {
        memcpy(s->param[index].name, begin, n);
        s->param[index].name[n] = 0;
    }
    s->map[s->slots++] = (uint8_t)index;
    *cursor = p;
    return true;
}

static auk_status normalize(dc_statement *s, tokens *ts, const char *sql, auk_error *e) {
    size_t len = strlen(sql);
    if (len > 1024 * 1024) return AUK_RESOURCE_LIMIT;
    s->sql = malloc(len + 1);
    if (!s->sql) return AUK_NO_MEMORY;
    char *dst = s->sql;
    bool ended = false;
    for (const char *p = sql; *p;) {
        if (p[0] == '-' && p[1] == '-') {
            while (*p && *p != '\n') p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            const char *end = strstr(p + 2, "*/");
            if (!end) return fail(e, AUK_SYNTAX, "unterminated block comment");
            *dst++ = ' ';
            p = end + 2;
            continue;
        }
        if (sql_space((unsigned char)*p)) {
            *dst++ = *p++;
            continue;
        }
        if (ended) return fail(e, AUK_SYNTAX, "expected a single statement");
        if (*p == ';') {
            ended = true;
            p++;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            const char *end = sql_quote_end(p, sql + len);
            if (!end) return fail(e, AUK_SYNTAX, "unterminated quoted value");
            size_t bytes = (size_t)(end - p);
            memcpy(dst, p, bytes);
            dst += bytes;
            p = end;
        } else if (*p == '?' || *p == '$') {
            if (!parameter(s, ts, &p)) return fail(e, AUK_SYNTAX, "invalid or mixed parameter style");
            ts->at[s->slots - 1] = dst;
            *dst++ = '?';
        } else *dst++ = *p++;
    }
    *dst = 0;
    for (unsigned i = 0; i < s->count; i++)
        if (!s->param[i].name[0]) return fail(e, AUK_ARGUMENT_COUNT, "parameter numbering has a gap");
    return AUK_OK;
}

/* Cast constraints apply to occurrences, not to every use of a
 * parameter. Conflicts leave the parameter type unresolved, while
 * each cast continues to determine its own result type. */
static void constrain(dc_param *param, dtype type) {
    if (param->typed) param->conflicting |= !r_same(param->hint, type);
    else {
        param->hint = type;
        param->typed = true;
    }
}

/* Assign defaults only where the query gives a direct type constraint.
 * In other cases execution specializes the native program to the bind types. */
static void hints(dc_statement *s, const tokens *ts) {
    for (unsigned i = 0; i < s->slots; i++) {
        dc_param *param = s->param + s->map[i];
        const char *p = space(ts->at[i] + 1);
        dtype type;
        const char *q = ts->at[i];
        while (q > s->body && sql_space((unsigned char)q[-1])) q--;
        if (!strncmp(p, "::", 2) || (q > s->body && q[-1] == '(' && keyword(&p, "AS"))) {
            if (*p == ':') p += 2;
            const char *name = space(p);
            if (parse_type(&p, &type, s->db->options.sql.compact_decimals)) {
                /* DuckDB stops publishing parameter types at the first
                 * unresolved expression. Keep later casts available for
                 * Auk's binder without advertising them as resolved. */
                if (!s->unknown_columns) constrain(param, type);
                else if (!param->typed) param->hint = type;
                if ((type.id == AUK_TEXT && !strncasecmp(name, "text", 4)) ||
                    (type.id == AUK_TIMESTAMP_TZ && !strncasecmp(name, "timestamptz", 11)))
                    s->cast_name[i] = name;
            }
            continue;
        }
        if (q <= s->body || !strchr("=<>!", q[-1])) {
            if (s->kind == DUCKDB_STATEMENT_TYPE_SELECT) s->unknown_columns = true;
            continue;
        }
        while (q > s->body && strchr("=<>!", q[-1])) q--;
        while (q > s->body && sql_space((unsigned char)q[-1])) q--;
        const char *end = q;
        while (q > s->body && sql_part(q[-1])) q--;
        if (end == q) continue;
        const auk_field *match = NULL;
        unsigned matches = 0;
        for (int j = 0; j < dc_view(s->session)->n; j++) {
            const auk_schema *schema = &dc_view(s->session)->entries[j].spec.schema;
            for (unsigned k = 0; k < schema->count; k++) {
                const auk_field *f = &schema->fields[k];
                if (strlen(f->name) == (size_t)(end - q) && !strncasecmp(q, f->name, end - q)) {
                    match = f;
                    matches++;
                }
            }
        }
        if (matches == 1 && !s->unknown_columns) constrain(param, match->type);
    }
}

static auk_status insert_target(dc_statement *s, const char **cursor, const tokens *ts, auk_error *e) {
    const char *p = *cursor;
    if (!keyword(&p, "into") || !identifier(&p, s->target))
        return fail(e, AUK_SYNTAX, "expected INSERT INTO table");
    source *table = r_find(dc_view(s->session), s->target);
    if (!table) return fail(e, AUK_CATALOG_ERROR, "unknown insertion target");
    if (table->kind != R_STORED) return fail(e, AUK_READ_ONLY, "registered files are immutable");
    s->schema = table->spec.schema;
    if (punct(&p, '(')) {
        uint32_t used = 0;
        do {
            char name[AUK_NAME];
            if (!identifier(&p, name)) return fail(e, AUK_SYNTAX, "expected column name");
            unsigned j = 0;
            while (j < s->schema.count && strcasecmp(s->schema.fields[j].name, name)) j++;
            if (j == s->schema.count || (used & (UINT32_C(1) << j)))
                return fail(e, AUK_BINDING, "unknown or repeated target column");
            used |= UINT32_C(1) << j;
            s->columns[s->width++] = (uint8_t)j;
        } while (punct(&p, ','));
        if (!punct(&p, ')')) return fail(e, AUK_SYNTAX, "expected )");
    } else {
        s->width = s->schema.count;
        for (unsigned j = 0; j < s->width; j++) s->columns[j] = (uint8_t)j;
    }
    *cursor = p;
    if (keyword(&p, "values")) {
        /* Direct placeholders inherit their destination type. */
        unsigned slot = 0;
        while (punct(&p, '(')) {
            unsigned col = 0;
            do {
                if (col >= s->width || *p != '?' || slot >= s->slots || p != ts->at[slot]) return AUK_OK;
                dc_param *param = s->param + s->map[slot++];
                constrain(param, s->schema.fields[s->columns[col++]].type);
                ++p;
            } while (punct(&p, ','));
            if (!punct(&p, ')')) break;
        }
    }
    return AUK_OK;
}

/* Split only at top-level DML delimiters. Expressions remain Auk SQL and
 * keep their original placeholder order. normalize() checked all quotes. */
static const char *boundary(const char *p, bool comma, bool from) {
    unsigned depth = 0;
    for (; *p; ++p) {
        if (*p == 39 || *p == '"') {
            char quote = *p++;
            while (*p != quote || p[1] == quote) p += *p == quote ? 2 : 1;
        } else if (*p == '(') ++depth;
        else if (*p == ')') {
            if (!depth) break;
            --depth;
        } else if (!depth && comma && *p == ',') break;
        else if (!depth && sql_letter(*p)) {
            const char *next = p;
            if (keyword(&next, "returning") || (from && (keyword(&next, "from") || keyword(&next, "where"))))
                break;
            while (sql_part(p[1])) ++p;
        }
    }
    return p;
}

static auk_status target_column(dc_statement *s, const char **p, auk_error *e) {
    char name[AUK_NAME];
    if (!identifier(p, name)) return fail(e, AUK_SYNTAX, "expected an assignment column");
    unsigned index = 0;
    while (index < s->schema.count && strcasecmp(name, s->schema.fields[index].name)) ++index;
    if (index == s->schema.count) return fail(e, AUK_BINDING, "unknown assignment column");
    for (unsigned i = 0; i < s->width; ++i)
        if (s->columns[i] == index) return fail(e, AUK_BINDING, "multiple assignments to one column");
    s->columns[s->width++] = (uint8_t)index;
    return AUK_OK;
}

static auk_status mutation(dc_statement *s, const char *p, const tokens *ts, auk_error *e) {
    bool update = s->kind == DUCKDB_STATEMENT_TYPE_UPDATE;
    if (!update && !keyword(&p, "from")) return fail(e, AUK_SYNTAX, "expected DELETE FROM");
    const char *target = p;
    if (!identifier(&p, s->target)) return fail(e, AUK_SYNTAX, "expected a table name");
    source *src = r_find(dc_view(s->session), s->target);
    if (!src) return fail(e, AUK_CATALOG_ERROR, "unknown modification target");
    if (src->kind != R_STORED) return fail(e, AUK_READ_ONLY, "registered files are immutable");
    s->schema = src->spec.schema;
    const char *look = p;
    bool as = keyword(&p, "as");
    if (as || (sql_letter(*p) && !keyword(&look, "set") && !keyword(&look, "using") && !keyword(&look, "where") &&
               !keyword(&look, "returning"))) {
        char alias[AUK_NAME];
        look = p;
        if (keyword(&look, "where") || keyword(&look, "set") || !identifier(&p, alias))
            return fail(e, AUK_SYNTAX, "expected target alias");
    }
    int length = (int)(p - target);
    size_t capacity = strlen(s->sql) + AUK_FIELDS * 32 + 64;
    char *sql = s->projection = malloc(capacity);
    if (!sql) return AUK_NO_MEMORY;
    size_t used = 0;
    unsigned exprs = 0;
    if (update) {
        if (!keyword(&p, "set")) return fail(e, AUK_SYNTAX, "expected SET");
        do {
            unsigned first = s->width;
            bool tuple = punct(&p, '(');
            do { TRY(target_column(s, &p, e)); } while (tuple && punct(&p, ','));
            if ((tuple && !punct(&p, ')')) || !punct(&p, '=')) return fail(e, AUK_SYNTAX, "expected assignment");
            bool list = tuple && punct(&p, '(');
            unsigned n = 0;
            do {
                const char *end = boundary(p, true, true);
                if (end == p || n >= s->width - first) return fail(e, AUK_SYNTAX, "invalid assignment list");
                const char *q = space(p + 1);
                if (*p == '?' && q == space(end))
                    for (unsigned i = 0; i < s->slots; i++)
                        if (ts->at[i] == p)
                            constrain(s->param + s->map[i], s->schema.fields[s->columns[first + n]].type);
                int bytes = snprintf(sql + used, capacity - used, "%s(%.*s) AS v%u ", exprs ? "," : "SELECT ",
                                     (int)(end - p), p, exprs);
                if (bytes < 0 || (size_t)bytes >= capacity - used) return AUK_RESOURCE_LIMIT;
                used += (size_t)bytes;
                s->expression[first + n++] = (uint8_t)exprs++;
                p = space(end);
            } while (list && punct(&p, ','));
            if (list && (!punct(&p, ')') || n != s->width - first))
                return fail(e, AUK_SYNTAX, "assignment column count mismatch");
            for (unsigned j = first + n; j < s->width; ++j) s->expression[j] = s->expression[first];
        } while (punct(&p, ','));
    } else {
        strcpy(sql, "SELECT 1 ");
        used = strlen(sql);
    }
    bool joined = keyword(&p, update ? "from" : "using");
    look = p;
    if (!joined && *p && !keyword(&look, "where") && !keyword(&look, "returning"))
        return fail(e, AUK_SYNTAX, "unexpected mutation clause");
    const char *end = boundary(p, false, false);
    int bytes = snprintf(sql + used, capacity - used, "FROM %.*s %s%.*s", length, target,
                         joined ? "CROSS JOIN " : "", (int)(end - p), p);
    if (bytes < 0 || (size_t)bytes >= capacity - used) return AUK_RESOURCE_LIMIT;
    if (*end) {
        if (!keyword(&end, "returning") || !*end) return fail(e, AUK_SYNTAX, "invalid RETURNING clause");
        s->return_sql = malloc(capacity);
        if (!s->return_sql) return AUK_NO_MEMORY;
        bytes = snprintf(s->return_sql, capacity, "SELECT %s FROM %.*s", end, length, target);
        if (bytes < 0 || (size_t)bytes >= capacity) return AUK_RESOURCE_LIMIT;
        for (unsigned i = 0; i < s->slots; ++i)
            if (ts->at[i] >= end) ++s->return_slots;
    }
    s->body = s->sql;
    hints(s, ts);
    s->body = s->projection;
    return dc_compile(s, true, e);
}

static bool projection_ok(const dc_statement *stmt, const auk_program *p, bool returning) {
    unsigned last = p->stages - 1;
    const stage *s = p->steps + last;
    return s->left && s->left < R_SOURCE && !strcasecmp(p->refs[s->left - 1].name, stmt->target) &&
           (!s->right ||
            (!returning && s->right < R_SOURCE && p->joins[last].nested && !p->joins[last].predicate)) &&
           !s->concat && !s->distinct && !s->ngroup && !s->having && !s->norder && !s->limit &&
           !p->options[last].offset && !p->window_count && !r_aggregate(p, s) && (!returning || !s->filter);
}

auk_status dc_bind_sql(dc_statement *s, const char *sql, auk_error *e) {
    tokens ts = {0};
    TRY(normalize(s, &ts, sql, e));
    const char *p = space(s->sql);
    if (!*p) return fail(e, AUK_SYNTAX, "empty query");
    const char *head = p;
    if (keyword(&head, "attach")) {
        if (s->count || r_attach_sql(p, s->sql, strlen(s->sql) + 1, s->target, NULL))
            return fail(e, AUK_SYNTAX, "expected ATTACH 'file.duckdb' AS name (READ_ONLY)");
        s->command = DC_ATTACH;
        s->kind = DUCKDB_STATEMENT_TYPE_ATTACH;
        return AUK_OK;
    }
    if (keyword(&head, "begin")) {
        s->command = DC_BEGIN;
        keyword(&head, "transaction");
    } else if (keyword(&head, "start")) {
        if (!keyword(&head, "transaction")) return fail(e, AUK_SYNTAX, "expected START TRANSACTION");
        s->command = DC_BEGIN;
    } else if (keyword(&head, "commit") || keyword(&head, "rollback")) {
        s->command = !strncasecmp(p, "commit", 6) ? DC_COMMIT : DC_ROLLBACK;
        keyword(&head, "transaction");
    } else if (keyword(&head, "checkpoint")) {
        s->command = DC_CHECKPOINT;
    } else if (keyword(&head, "set")) {
        if (keyword(&head, "immediate_transaction_mode")) s->command = DC_IMMEDIATE;
        else if (keyword(&head, "default_null_order")) s->command = DC_NULLS;
        else return fail(e, AUK_SYNTAX, "unknown setting");
        if (!punct(&head, '=') && !keyword(&head, "to")) return fail(e, AUK_SYNTAX, "expected = or TO");
        bool quote = punct(&head, 39);
        if (keyword(&head, s->command == DC_NULLS ? "nulls_first" : "true")) s->conditional = true;
        else if (!keyword(&head, s->command == DC_NULLS ? "nulls_last" : "false"))
            return fail(e, AUK_SYNTAX, "invalid setting");
        if (quote && !punct(&head, 39)) return fail(e, AUK_SYNTAX, "invalid setting");
    }
    if (s->command) {
        s->kind = s->command == DC_CHECKPOINT  ? DUCKDB_STATEMENT_TYPE_CALL
                  : s->command >= DC_IMMEDIATE ? DUCKDB_STATEMENT_TYPE_SET
                                               : DUCKDB_STATEMENT_TYPE_TRANSACTION;
        return *head ? fail(e, AUK_SYNTAX, "unexpected command suffix") : AUK_OK;
    }
    TRY(dc_pin(s->session));
    if (keyword(&p, "update") || keyword(&p, "delete")) {
        s->kind =
            !strncasecmp(space(s->sql), "update", 6) ? DUCKDB_STATEMENT_TYPE_UPDATE : DUCKDB_STATEMENT_TYPE_DELETE;
        return mutation(s, p, &ts, e);
    }
    if (keyword(&p, "create")) {
        s->kind = DUCKDB_STATEMENT_TYPE_CREATE;
        if (keyword(&p, "macro")) {
            s->command = DC_MACRO;
            return s->slots ? fail(e, AUK_SYNTAX, "unexpected placeholder in macro") : AUK_OK;
        }
        if (!keyword(&p, "table")) return fail(e, AUK_INCOMPATIBLE, "only CREATE TABLE is supported");
        if (keyword(&p, "if")) {
            if (!keyword(&p, "not") || !keyword(&p, "exists"))
                return fail(e, AUK_SYNTAX, "expected IF NOT EXISTS");
            s->conditional = true;
        }
        if (!identifier(&p, s->target)) return fail(e, AUK_SYNTAX, "missing table name");
        if (!keyword(&p, "as")) {
            if (!punct(&p, '(')) return fail(e, AUK_SYNTAX, "expected a column list or AS SELECT");
            do {
                if (s->schema.count == AUK_FIELDS) return AUK_RESOURCE_LIMIT;
                auk_field *f = s->schema.fields + s->schema.count++;
                if (!identifier(&p, f->name)) return fail(e, AUK_SYNTAX, "expected column name");
                if (!parse_type(&p, &f->type, s->db->options.sql.compact_decimals))
                    return fail(e, AUK_INCOMPATIBLE, "unsupported column type");
            } while (punct(&p, ','));
            if (!punct(&p, ')') || *p) return fail(e, AUK_SYNTAX, "unexpected column definition");
            if (!r_schema(&s->schema, true)) return fail(e, AUK_BINDING, "duplicate or invalid field");
            return AUK_OK;
        }
    } else if (keyword(&p, "drop")) {
        s->kind = DUCKDB_STATEMENT_TYPE_DROP;
        if (!keyword(&p, "table")) return fail(e, AUK_INCOMPATIBLE, "only DROP TABLE is supported");
        if (keyword(&p, "if")) {
            if (!keyword(&p, "exists")) return fail(e, AUK_SYNTAX, "expected IF EXISTS");
            s->conditional = true;
        }
        if (!identifier(&p, s->target) || *p) return fail(e, AUK_SYNTAX, "expected table name");
        return AUK_OK;
    } else if (keyword(&p, "insert")) {
        s->kind = DUCKDB_STATEMENT_TYPE_INSERT;
        TRY(insert_target(s, &p, &ts, e));
    } else {
        const char *first = p;
        if (keyword(&first, "explain")) s->kind = DUCKDB_STATEMENT_TYPE_EXPLAIN;
        else if (keyword(&first, "select") || keyword(&first, "with") || keyword(&first, "values"))
            s->kind = DUCKDB_STATEMENT_TYPE_SELECT;
        else return fail(e, AUK_SYNTAX, "expected SELECT, WITH, VALUES, CREATE TABLE, INSERT or DROP TABLE");
    }
    if (s->kind == DUCKDB_STATEMENT_TYPE_INSERT || s->kind == DUCKDB_STATEMENT_TYPE_CREATE) {
        const char *head = p;
        if (!keyword(&head, "select") && !keyword(&head, "with") && !keyword(&head, "values"))
            return fail(e, AUK_SYNTAX, "expected SELECT, VALUES or WITH");
    }
    s->body = p;
    hints(s, &ts);
    return dc_compile(s, true, e);
}

/* The native binder already provides exact field names and aliases. Give
 * common unaliased scalar expressions their DuckDB display names without
 * modifying the bound program or changing SQL name resolution. */
static bool expression_label(const dc_statement *s, const auk_program *p, const stage *step, uint16_t id,
                             char label[AUK_NAME]) {
    const ins *n = &p->code[id];
    int len = -1;
    if (n->op == OP_LIT) {
        if (n->missing) len = snprintf(label, AUK_NAME, "NULL");
        else if (n->type.id == AUK_BOOLEAN) len = snprintf(label, AUK_NAME, "%s", n->val ? "true" : "false");
        else if (n->type.id == AUK_INTEGER || n->type.id == AUK_BIGINT)
            len = snprintf(label, AUK_NAME, "%" PRId64, n->val);
        else if (n->type.id == AUK_TEXT && n->length < AUK_NAME - 2) {
            size_t at = 0;
            label[at++] = 39;
            for (size_t j = 0; j < n->length; j++) {
                if (at > AUK_NAME - 4) return false;
                char c = p->literals[n->val + j];
                label[at++] = c;
                if (c == 39) label[at++] = c;
            }
            label[at++] = 39;
            label[at] = 0;
            return true;
        }
    } else if (n->op == OP_PARAM) {
        len = snprintf(label, AUK_NAME, "$%s", s->param[s->map[n->val]].name);
    } else if (n->op == OP_COUNT && !n->a) len = snprintf(label, AUK_NAME, "count_star()");
    else if (n->op == OP_FIELD) {
        const auk_schema *l = r_fields(p, step->left);
        if (!l) return false;
        int64_t index = n->val;
        if (index >= l->count) {
            index -= l->count;
            l = r_fields(p, step->right);
        }
        if (!l || index < 0 || index >= l->count) return false;
        const auk_field *f = l->fields + index;
        strcpy(label, f->name);
        return true;
    } else if (n->a &&
               (n->op == OP_NEG || n->op == OP_CAST || r_agg_op(n->op) || (n->op >= OP_PLUS && n->op <= OP_OR))) {
        char a[AUK_NAME], b[AUK_NAME];
        if (!expression_label(s, p, step, n->a, a)) return false;
        if (n->op == OP_NEG) len = snprintf(label, AUK_NAME, "-%s", a);
        else if (n->op == OP_CAST) {
            /* Preserve generated column names for casts without a compatibility alias. */
            const char *type = n->type.id <= AUK_TIMESTAMP_TZ ? r_type_name(n->type, NULL) : NULL;
            const ins *arg = p->code + n->a;
            const char *alias = arg->op == OP_PARAM ? s->cast_name[arg->val] : NULL;
            if (alias)
                len = snprintf(label, AUK_NAME, "CAST(%s AS %.*s)", a, n->type.id == AUK_TEXT ? 4 : 11, alias);
            else if (type) len = snprintf(label, AUK_NAME, "CAST(%s AS %s)", a, type);
        } else if (r_agg_op(n->op)) {
            const char *names[] = {"count", "sum", "min", "max", "avg"};
            const char *extra[] = {"first", "last", "stddev_samp", "stddev_pop"};
            const char *fn = n->op >= OP_FIRST ? extra[n->op - OP_FIRST] : names[n->op - OP_COUNT];
            len = snprintf(label, AUK_NAME, "%s(%s%s)", fn, n->val ? "DISTINCT " : "", a);
        } else if (n->op >= OP_PLUS && n->op <= OP_OR && expression_label(s, p, step, n->b, b)) {
            const char *ops[] = {"+", "-", "*", "/", "%", "=", "!=", "<", "<=", ">", ">=", "AND", "OR"};
            len = snprintf(label, AUK_NAME, "(%s %s %s)", a, ops[n->op - OP_PLUS], b);
        }
    }
    return len >= 0 && len < AUK_NAME;
}
static void describe(dc_statement *s, const auk_program *program) {
    const stage *step = program->steps + program->stages - 1;
    s->schema = step->schema;
    if (step->concat) return;
    for (unsigned i = 0; i < step->schema.count; i++) {
        char generated[AUK_NAME], label[AUK_NAME];
        snprintf(generated, sizeof(generated), "column%u", i + 1);
        if (strcmp(s->schema.fields[i].name, generated) || strstr(s->body, generated)) continue;
        if (step->values[i] && expression_label(s, program, step, step->values[i], label))
            strcpy(s->schema.fields[i].name, label);
    }
}

auk_status dc_compile(dc_statement *s, bool preparing, auk_error *e) {
    if (!s->body) return AUK_OK;
    dtype args[R_PARAMS] = {0};
    int slots = (int)(s->slots - s->return_slots);
    bool changed = !s->program || s->generation != s->db->generation;
    for (int i = 0; i < s->slots; i++) {
        dc_param *v = s->param + s->map[i];
        args[i] = v->bound && !v->value.is_null ? v->type : v->conflicting ? KIND(AUK_TEXT) : v->hint;
        if (!changed && !r_same(args[i], i < slots ? s->program->args[i] : s->returning->args[i - slots]))
            changed = true;
    }
    if (!changed) return AUK_OK;
    auk_program *program = NULL;
    auk_status rc =
        auk_compile_ex(dc_view(s->session), s->body, args, (size_t)slots, &s->db->options.sql, &program, e);
    if (preparing && rc == AUK_BINDING && s->slots) {
        /* All trials use Auk's binder. Never defer an invalid query to a different engine. */
        const dtype trials[] = {KIND(AUK_TEXT), KIND(AUK_BOOLEAN), KIND(AUK_DATE), KIND(AUK_TIMESTAMP),
                                KIND(AUK_DOUBLE)};
        for (size_t t = 0; t < sizeof(trials) / sizeof(*trials) && rc == AUK_BINDING; t++) {
            for (int i = 0; i < s->slots; i++)
                if (!s->param[s->map[i]].typed) args[i] = trials[t];
            rc = auk_compile_ex(dc_view(s->session), s->body, args, (size_t)slots, &s->db->options.sql, &program,
                                 e);
        }
    }
    if (rc) return rc;
    if (s->projection) {
        auk_program *ret = NULL;
        if (s->return_sql)
            rc = auk_compile_ex(dc_view(s->session), s->return_sql, args + slots, s->return_slots,
                                 &s->db->options.sql, &ret, e);
        if (!rc && (!projection_ok(s, program, false) || (ret && !projection_ok(s, ret, true))))
            rc = fail(e, AUK_BINDING, "expected scalar mutation expressions");
        if (rc) {
            auk_program_destroy(program);
            auk_program_destroy(ret);
            return rc;
        }
        auk_program_destroy(s->returning);
        s->returning = ret;
    }
    if (s->kind == DUCKDB_STATEMENT_TYPE_INSERT && dc_output_schema(program)->count != s->width) {
        auk_program_destroy(program);
        return fail(e, AUK_BINDING, "insertion column count mismatch");
    }
    if (s->kind == DUCKDB_STATEMENT_TYPE_CREATE || s->kind == DUCKDB_STATEMENT_TYPE_SELECT) describe(s, program);
    if (preparing) {
        for (int i = 0; i < s->slots; i++)
            if (!s->param[s->map[i]].typed) s->param[s->map[i]].hint = args[i];
    }
    auk_program_destroy(s->program);
    s->program = program;
    s->generation = s->db->generation;
    return AUK_OK;
}
