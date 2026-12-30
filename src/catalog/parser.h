#ifndef TEAL_PARSER_H
#define TEAL_PARSER_H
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
    char names[2][TEAL_FIELDS][TEAL_NAME];
    char origin[TEAL_FIELDS][TEAL_NAME];
    selection selected[R_STAGES][TEAL_FIELDS];
    int cte_labels[R_STAGES];
    int at, n, params, ctes, select_begin, select_end;
    bool outer_alias;
    char cte[R_STAGES][TEAL_NAME], alias[2][TEAL_NAME];
    int result[R_STAGES];
    const teal_catalog *cat;
    const r_macro *macro;
    unsigned expanding;
    uint16_t arguments[R_MACRO_ARGS];
    teal_program *plan;
    stage *s;
    teal_error *error;
    teal_compile_options options;
    int aggregate_depth;
    bool filtering, inside_cte, grouping, having, windowing, binding_on;
    bool named[TEAL_FIELDS];
} parser;
static inline bool duck(const parser *p) { return p->options.dialect == TEAL_DUCKDB_2; }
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
static inline teal_status fail(parser *p, teal_status rc, const char *message) {
    if (p->error) {
        p->error->message = message;
        p->error->offset = (size_t)(current(p).p - p->sql);
    }
    return rc;
}
#define NEED(x, m)                                \
    do {                                          \
        if (!(x)) return fail(p, TEAL_SYNTAX, m); \
    } while (0)
static inline bool ident(tok t) { return t.kind == ID || t.kind == QID; }

teal_status sql_name(parser *p, char *dst);
teal_status sql_node(parser *p, ins n, uint16_t *out);
int sql_resolve(const parser *p, const char *prefix, const char *col, dtype *type);
teal_status sql_copy_tok(tok t, char *dst, size_t cap);
teal_status sql_lex(parser *p);
teal_status sql_nested(parser *p, bool allow_outer, bool values, uint16_t *id);
bool sql_nested_start(tok t);
bool sql_clause(tok t);
teal_status sql_relation_id(parser *p, int side, uint16_t *id);
teal_status sql_field_name(parser *p, char *prefix, char *col);
teal_status sql_field(parser *p, int *slot);
teal_status sql_project(parser *p, uint16_t id, bool alias);
teal_status sql_start(parser *p);
teal_status sql_expr(parser *p, int min, int depth, uint16_t *out);
teal_status sql_condition_type(parser *p, uint16_t *id);
teal_status sql_literal(parser *p, dtype type, uint16_t *out);
int sql_aggregate_op(tok t);
teal_status sql_primary(parser *p, int depth, uint16_t *out);
teal_status sql_filter_right(parser *p, stage *input, unsigned width, bool *on);
bool sql_equality_prefix(parser *p, stage *s, int width);
void sql_reverse_join(parser *p, stage *s, uint8_t *slots, unsigned left, unsigned total);
teal_status sql_bind_on(parser *p, join_clause *join);
teal_status sql_join_list(parser *, stage *, int, int, unsigned *, uint8_t *, bool *);
#endif
