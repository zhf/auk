#ifndef AUK_EXPR_H
#define AUK_EXPR_H

#include "internal.h"

/* One-based node numbers, children before parents. Zero means absent. */
enum { AUK_EXPR_MAX = 96, AUK_EXPR_DEPTH = 32 };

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
} auk_opcode;

typedef struct {
    int64_t integer;
    double real;
    auk_opcode op;
    auk_type type;
    uint8_t a, b, c;
} auk_node;

struct auk_expression {
    uint8_t columns[AUK_MAX_COLUMNS];
    uint8_t predicate;
    auk_node nodes[];
};

typedef struct {
    int64_t values[4];
    bool nulls[4];
} auk_fields;

static inline auk_value auk_decode_slot(auk_type type, int64_t slot) {
    auk_value value = {.type = type};
    switch (type) {
    case AUK_DOUBLE: value.as.real = decode_double(slot); break;
    case AUK_BOOLEAN: value.as.boolean = slot != 0; break;
    case AUK_TEXT: value.as.text = slot_text(slot); break;
    case AUK_DATE: value.as.days = slot; break;
    case AUK_TIMESTAMP: value.as.micros = slot; break;
    case AUK_BIGINT: value.as.bigint = slot; break;
    }
    return value;
}

bool auk_infer(auk_node *nodes, size_t i, auk_dialect dialect);
auk_status auk_predicate(const auk_statement *s, const auk_fields *fields, bool *match);
auk_status auk_project(const auk_statement *s, const auk_fields *fields, auk_row *out);
auk_status auk_expression_total(const auk_statement *s, const auk_table *t, const int64_t *bounds, bool prune,
                                  auk_total *total, auk_result *metrics);

#endif
