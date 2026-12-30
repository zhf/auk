#ifndef AUK_PARSER_H
#define AUK_PARSER_H
#include "catalog.h"
#include "integer.h"
#include "lex.h"

/* FROM binds before SELECT. Placeholder slots always follow the original SQL. */
enum { SUBQUERY = BAD + 1, TOKENS = 2048 };
typedef struct {
    uint16_t start, length;
} selection;
typedef struct parser {
    const char *sql;
    tok *tokens;
    struct parser *outer;
    unsigned nesting;
    char names[2][AUK_FIELDS][AUK_NAME];
    char origin[AUK_FIELDS][AUK_NAME];
    selection selected[R_STAGES][AUK_FIELDS];
    int cte_labels[R_STAGES];
    int at, n, params, ctes, select_begin, select_end;
    bool outer_alias;
    char cte[R_STAGES][AUK_NAME], alias[2][AUK_NAME];
    int result[R_STAGES];
    const auk_catalog *cat;
    const r_macro *macro;
    unsigned expanding;
    uint16_t arguments[R_MACRO_ARGS];
    auk_program *plan;
    stage *s;
    auk_error *error;
    auk_compile_options options;
    int aggregate_depth;
    bool filtering, inside_cte, grouping, having, windowing, binding_on;
    bool named[AUK_FIELDS];
} parser;
static inline bool duck(const parser *p) { return p->options.dialect == AUK_DUCKDB_2; }
static inline tok current(parser *p) { return p->tokens[p->at]; }
static inline bool take(parser *p, const char *s) {
    if (!word(current(p), s)) return false;
    ++p->at;
    return true;
}
static inline bool pop(parser *p, int k) {
    if (current(p).kind != k) return false;
    ++p->at;
    return true;
}
static inline auk_status fail(parser *p, auk_status rc, const char *message) {
    if (p->error) {
        p->error->message = message;
        p->error->offset = (size_t)(current(p).p - p->sql);
    }
    return rc;
}
#define NEED(x, m)                                \
    do {                                          \
        if (!(x)) return fail(p, AUK_SYNTAX, m); \
    } while (0)
static inline bool ident(tok t) { return t.kind == ID || t.kind == QID; }

auk_status sql_name(parser *p, char *dst);
auk_status sql_node(parser *p, ins n, uint16_t *out);
int sql_resolve(const parser *p, const char *prefix, const char *col, dtype *type);
auk_status sql_copy_tok(tok t, char *dst, size_t cap);
auk_status sql_lex(parser *p);
auk_status sql_nested(parser *p, bool allow_outer, bool values, uint16_t *id);
bool sql_nested_start(tok t);
bool sql_clause(tok t);
auk_status sql_relation_id(parser *p, int side, uint16_t *id);
auk_status sql_field_name(parser *p, char *prefix, char *col);
auk_status sql_field(parser *p, int *slot);
auk_status sql_project(parser *p, uint16_t id, bool alias);
auk_status sql_start(parser *p);
auk_status sql_expr(parser *p, int min, int depth, uint16_t *out);
auk_status sql_condition_type(parser *p, uint16_t *id);
auk_status sql_literal(parser *p, dtype type, uint16_t *out);
int sql_aggregate_op(tok t);
auk_status sql_primary(parser *p, int depth, uint16_t *out);
auk_status sql_filter_right(parser *p, stage *input, unsigned width, bool *on);
bool sql_equality_prefix(parser *p, stage *s, int width);
void sql_reverse_join(parser *p, stage *s, uint8_t *slots, unsigned left, unsigned total);
auk_status sql_bind_on(parser *p, join_clause *join);
auk_status sql_join_list(parser *, stage *, int, int, unsigned *, uint8_t *, bool *);
#endif
