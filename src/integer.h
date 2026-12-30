#ifndef AUK_INTEGER_H
#define AUK_INTEGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One decimal grammar for SQL literals, CLI bindings and streamed CSV fields.
 * An unsigned magnitude leaves room for the extra negative value. */
typedef struct {
    uint64_t magnitude;
    bool negative;
    bool digits;
} auk_integer;

/* Caller has already classified this character as an ASCII digit. */
static inline bool auk_integer_digit(auk_integer *n, unsigned digit) {
    const uint64_t cutoff = (uint64_t)INT64_MAX / 10;
    if (n->magnitude > cutoff || (n->magnitude == cutoff && digit > 7u + n->negative)) return false;
    n->magnitude = n->magnitude * 10 + digit;
    n->digits = true;
    return true;
}

static inline bool auk_integer_push(auk_integer *n, int c) {
    if (c == '-' && !n->negative && !n->digits) {
        n->negative = true;
        return true;
    }
    if (c < '0' || c > '9') return false;
    return auk_integer_digit(n, (unsigned)(c - '0'));
}

static inline int64_t auk_integer_value(auk_integer n) {
    if (n.magnitude > INT64_MAX) return INT64_MIN;
    return n.negative ? -(int64_t)n.magnitude : (int64_t)n.magnitude;
}

static inline bool auk_parse_i64(const char *text, size_t length, int64_t *out) {
    auk_integer n = {0};
    for (size_t i = 0; i < length; ++i) {
        if (!auk_integer_push(&n, text[i])) return false;
    }
    if (!n.digits) return false;
    *out = auk_integer_value(n);
    return true;
}

#endif
