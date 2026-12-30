#ifndef TEAL_EXPR_H
#define TEAL_EXPR_H

#include "internal.h"

/* One-based node numbers, children before parents. Zero means absent. */
enum { TEAL_EXPR_MAX = 96, TEAL_EXPR_DEPTH = 32 };

typedef enum {
    EX_TEXT,
    EX_DATE,
    EX_TIMESTAMP,
    EX_INTEGER,
    EX_REAL,
    EX_BOOL,
    EX_NULL,
    EX_FIELD,
    EX_NEG,
    EX_ADD,
    EX_SUB,
    EX_MUL,
    EX_DIV,
    EX_IDIV,
    EX_MOD,
    EX_EQ,
    EX_NE,
    EX_LT,
    EX_LE,
    EX_GT,
    EX_GE,
    EX_IS_NULL,
    EX_IS_NOT_NULL,
    EX_AND,
    EX_OR,
    EX_NOT,
    EX_CASE,
    EX_COALESCE,
    EX_DOUBLE,
    EX_BOOLEAN,
    EX_BIGINT
} teal_opcode;

typedef struct {
    int64_t integer;
    double real;
    teal_opcode op;
    teal_type type;
    uint8_t a, b, c;
} teal_node;

struct teal_expression {
    uint8_t columns[TEAL_MAX_COLUMNS];
    uint8_t predicate;
    teal_node nodes[];
};

typedef struct {
    int64_t values[4];
    bool nulls[4];
} teal_fields;

static inline teal_value teal_decode_slot(teal_type type, int64_t slot) {
    teal_value value = {.type = type};
    switch (type) {
    case TEAL_DOUBLE: value.as.real = decode_double(slot); break;
    case TEAL_BOOLEAN: value.as.boolean = slot != 0; break;
    case TEAL_TEXT: value.as.text = slot_text(slot); break;
    case TEAL_DATE: value.as.days = slot; break;
    case TEAL_TIMESTAMP: value.as.micros = slot; break;
    case TEAL_BIGINT: value.as.bigint = slot; break;
    }
    return value;
}

bool teal_infer(teal_node *nodes, size_t i, teal_dialect dialect);
teal_status teal_predicate(const teal_statement *s, const teal_fields *fields, bool *match);
teal_status teal_project(const teal_statement *s, const teal_fields *fields, teal_row *out);
teal_status teal_expression_total(const teal_statement *s, const teal_table *t, const int64_t *bounds, bool prune,
                                  teal_total *total, teal_result *metrics);

#endif
