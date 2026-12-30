#ifndef TEAL_NUMBER_H
#define TEAL_NUMBER_H

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(double) == sizeof(int64_t), "DOUBLE requires binary64 storage");

/* Reversing the magnitude bits on the negative side gives finite binary64
 * values the same order as signed integers. Canonicalize both zero signs. */
static inline int64_t encode_double(double value) {
    if (value == 0) return 0;
    int64_t slot;
    memcpy(&slot, &value, sizeof(slot));
    return slot < 0 ? slot ^ INT64_MAX : slot;
}

static inline double decode_double(int64_t slot) {
    double value;
    if (slot < 0) slot ^= INT64_MAX;
    memcpy(&value, &slot, sizeof(value));
    return value;
}

static inline bool real_digits(const char *text, size_t n, size_t *pos) {
    size_t start = *pos;
    while (*pos < n && text[*pos] >= '0' && text[*pos] <= '9') ++*pos;
    return *pos != start;
}

static inline bool parse_real(const char *text, size_t n, double *out) {
    char buf[96];
    if (!n || n >= sizeof(buf)) return false;
    size_t i = text[0] == '-' ? 1 : 0;
    if (!real_digits(text, n, &i)) return false;
    if (i < n && text[i] == '.') {
        ++i;
        if (!real_digits(text, n, &i)) return false;
    }
    if (i < n && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < n && (text[i] == '+' || text[i] == '-')) ++i;
        if (!real_digits(text, n, &i)) return false;
    }
    if (i != n) return false;
    memcpy(buf, text, n);
    buf[n] = 0;
    char *end;
    errno = 0;
    double v = strtod(buf, &end);
    if (end != buf + n || !isfinite(v) || errno == ERANGE) return false;
    *out = v;
    return true;
}

#endif
