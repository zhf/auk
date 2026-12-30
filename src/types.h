#ifndef TEAL_TYPES_H
#define TEAL_TYPES_H

#include "teal.h"
#include <string.h>

#define TEAL_MAX_TEXT (1024u * 1024u)

static inline const char *slot_text(int64_t slot) { return (const char *)(intptr_t)slot; }

static inline int slot_order(int64_t a, int64_t b, bool text) {
    if (text) return strcmp(slot_text(a), slot_text(b));
    return (a > b) - (a < b);
}

static inline int teal_month_days(int year, int month) {
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return days[month - 1] + (month == 2 && leap);
}

/* The caller has at least ten bytes. Four-digit AD years permit
 * unsigned Gregorian arithmetic, including full leap-century checks. */
static inline bool teal_iso_day(const char *p, int64_t *out) {
    if (p[4] != '-' || p[7] != '-') return false;
    unsigned y = 0;
    for (int i = 0; i < 4; i++) {
        if ((unsigned)(p[i] - '0') > 9) return false;
        y = y * 10 + (p[i] - '0');
    }
    if (!y || (unsigned)(p[5] - '0') > 9 || (unsigned)(p[6] - '0') > 9 || (unsigned)(p[8] - '0') > 9 ||
        (unsigned)(p[9] - '0') > 9)
        return false;
    int m = (p[5] - '0') * 10 + p[6] - '0', day = (p[8] - '0') * 10 + p[9] - '0';
    if (m < 1 || m > 12 || day < 1 || day > teal_month_days(y, m)) return false;
    static const int preceding[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    unsigned a = y - 1;
    int before = (int)(365 * a + a / 4 - a / 100 + a / 400);
    /* 719162 days precede the Unix epoch in this calendar. */
    *out = before - 719162 + preceding[m - 1] + day - 1 + (m > 2 && teal_month_days(y, 2) == 29);
    return true;
}

bool teal_valid_utf8(const char *text, size_t n);
bool teal_valid_text(const char *text, size_t n);
int teal_calendar_year(teal_type type, int64_t value);
bool teal_valid_time(teal_type type, int64_t v);
teal_status teal_save_text(void **pool, const char *text, size_t n, size_t limit, int64_t *out);
size_t teal_text_bytes(const void *pool);
void teal_free_texts(void *pool);

#endif
