#ifndef TEAL_LEX_H
#define TEAL_LEX_H
#include "internal.h"
#include <string.h>
#include <strings.h>

/* Single-character punctuation uses ASCII. The range API accepts a counted
 * buffer, including non-terminated input. All scans obey the same end pointer.
 * The catalog binds a token array, while the range parser needs one lookahead. */
enum { ID = 256, QID, NUM, STR, NE, LE, GE, DCOLON, IDIV, APPROX, BAD };
typedef struct {
    const char *p;
    size_t n;
    int kind, slot;
} tok;

/* SQL keywords use ASCII case folding, independent of the application's locale. */
static inline bool sql_digit(unsigned char c) { return (unsigned)(c - '0') < 10; }
static inline bool sql_letter(unsigned char c) { return (unsigned)((c | 32) - 'a') < 26 || c == '_'; }
static inline bool sql_part(unsigned char c) { return sql_letter(c) || sql_digit(c); }
static inline bool sql_space(unsigned char c) { return c == ' ' || (unsigned)(c - '\t') < 5; }
/* Keyword spellings are lowercase. Reject mismatches before walking the
 * rest of either string. User-provided names need two-sided case folding. */
static inline bool word(tok t, const char *lower) {
    if (t.kind != ID) return false;
    for (size_t i = 0; i < t.n; ++i) {
        unsigned c = (unsigned char)t.p[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != (unsigned char)lower[i]) return false;
    }
    return !lower[t.n];
}

static inline bool sql_name_is(tok t, const char *s) {
    return t.kind == ID && strlen(s) == t.n && !strncasecmp(t.p, s, t.n);
}

static inline teal_comparison sql_comparison(int kind) {
    switch (kind) {
    case '=': return CMP_EQ;
    case NE: return CMP_NE;
    case '<': return CMP_LT;
    case LE: return CMP_LE;
    case '>': return CMP_GT;
    case GE: return CMP_GE;
    default: return CMP_NONE;
    }
}

/* Return the character after the closing quote, ignoring doubled escapes. */
static inline const char *sql_quote_end(const char *p, const char *end) {
    char quote = *p++;
    while (p < end) {
        if (*p++ != quote) continue;
        if (p == end || *p != quote) return p;
        ++p;
    }
    return NULL;
}

static inline const char *sql_token(tok *t, const char *p, const char *end, teal_dialect dialect, bool catalog,
                                    bool signed_literal) {
    while (p < end && sql_space((unsigned char)*p)) ++p;
    if (catalog) {
        while (end - p >= 2 && p[0] == '-' && p[1] == '-') {
            while (p < end && *p != '\n') ++p;
            while (p < end && sql_space((unsigned char)*p)) ++p;
        }
    }
    if (p == end) {
        *t = (tok){.p = end};
        return p;
    }
    const char *first = p;
    int ch = (unsigned char)*p++;
    int kind = ch;
    if (sql_letter(ch)) {
        kind = ID;
        while (p < end && sql_part(*p)) ++p;
    } else if (sql_digit(ch) || (signed_literal && ch == '-' && p < end && sql_digit(*p))) {
        kind = NUM;
        while (p < end && sql_digit((unsigned char)*p)) ++p;
        if (p < end && *p == '.' && (catalog || (p + 1 < end && sql_digit((unsigned char)p[1])))) {
            if (!catalog) kind = APPROX;
            ++p;
            while (p < end && sql_digit((unsigned char)*p)) ++p;
        }
        if (!catalog && p < end && (*p == 'e' || *p == 'E')) {
            ++p;
            if (p < end && (*p == '-' || *p == '+')) ++p;
            kind = p < end && sql_digit((unsigned char)*p) ? APPROX : BAD;
            while (p < end && sql_digit((unsigned char)*p)) ++p;
        }
        if (!catalog && p < end && sql_letter(*p)) kind = BAD;
    } else if (ch == 39 || (catalog && ch == '"')) {
        p = sql_quote_end(first, end);
        t->p = first + catalog;
        t->kind = !p ? BAD : ch == 39 ? STR : QID;
        t->n = p ? (size_t)(p - first) - 2u * catalog : (size_t)(end - first);
        return p ? p : end;
    } else {
        int next = p < end ? (unsigned char)*p : 0;
        switch (ch) {
        case '$':
            if (!catalog && dialect != TEAL_NATIVE && sql_digit(next)) {
                while (p < end && sql_digit(*p)) ++p;
                kind = '?';
            }
            break;
        case 0: kind = BAD; break;
        case '-':
            if (next == '-') kind = BAD;
            break;
        case '?':
            if (dialect == TEAL_POSTGRES_18) kind = BAD;
            break;
        case ':':
            if (next == ':' && (catalog || dialect != TEAL_NATIVE)) kind = DCOLON;
            break;
        case '/':
            if (next == '/' && catalog) kind = IDIV;
            break;
        case '=':
            if (next == '=' && catalog && dialect == TEAL_DUCKDB_2) ++p;
            break;
        case '!':
            if (next == '=') kind = NE;
            break;
        case '<':
            if (next == '=') kind = LE;
            else if (next == '>') kind = NE;
            break;
        case '>':
            if (next == '=') kind = GE;
            break;
        }
        if (kind >= NE && kind <= IDIV) ++p;
    }
    t->p = first;
    t->n = (size_t)(p - first);
    t->kind = kind;
    return p;
}
#endif
