#include "types.h"

#include <stdio.h>
#include <stdlib.h>

const char *auk_type_name(auk_type type) {
    switch (type) {
    case AUK_BIGINT: return "bigint";
    case AUK_DOUBLE: return "double";
    case AUK_BOOLEAN: return "boolean";
    case AUK_TEXT: return "text";
    case AUK_DATE: return "date";
    case AUK_TIMESTAMP: return "timestamp";
    default: return "unknown";
    }
}

/* Reject overlong forms, surrogate code points and values
 * above U+10FFFF. The byte order of valid UTF-8 preserves code point order. */
static bool valid_utf8(const char *text, size_t n, bool allow_zero) {
    if (!text || n > AUK_MAX_TEXT) return false;
    const unsigned char *p = (const unsigned char *)text;
    for (size_t i = 0; i < n;) {
        /* An ASCII word with no zero or high bit is already valid. */
        if (n - i >= sizeof(uint64_t)) {
            uint64_t word;
            memcpy(&word, p + i, sizeof(word));
            if (!((word | (word - UINT64_C(0x0101010101010101))) & UINT64_C(0x8080808080808080))) {
                i += sizeof(word);
                continue;
            }
        }
        unsigned c = p[i++];
        if (!c && !allow_zero) return false;
        if (c < 128) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        unsigned extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (extra > n - i) return false;
        if ((c == 0xe0 && p[i] < 0xa0) || (c == 0xed && p[i] >= 0xa0) || (c == 0xf0 && p[i] < 0x90) ||
            (c == 0xf4 && p[i] >= 0x90))
            return false;
        while (extra--)
            if ((p[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

/* Counted strings may contain U+0000. NUL-terminated interfaces cannot. */
bool auk_valid_utf8(const char *text, size_t n) { return valid_utf8(text, n, true); }

bool auk_valid_text(const char *text, size_t n) { return valid_utf8(text, n, false); }

/* Stable addresses for an input batch, native block, plan or result.
 * Only duplicate strings in the same owner share storage. */
typedef struct entry {
    struct entry *next;
    uint64_t hash;
    size_t length;
    char text[];
} entry;

typedef struct {
    entry **heads;
    size_t capacity, used, bytes;
} strings;

size_t auk_text_bytes(const void *pool) { return pool ? ((const strings *)pool)->bytes : 0; }

void auk_free_texts(void *pool) {
    strings *s = pool;
    if (!s) return;
    for (size_t i = 0; i < s->capacity; ++i) {
        entry *e = s->heads[i];
        while (e) {
            entry *next = e->next;
            free(e);
            e = next;
        }
    }
    free(s->heads);
    free(s);
}

auk_status auk_save_text(void **pool, const char *text, size_t n, size_t limit, int64_t *out) {
    if (n > AUK_MAX_TEXT) return AUK_RESOURCE_LIMIT;
    strings *s = *pool;
    if (!s) {
        if (limit < sizeof(*s) + 16 * sizeof(entry *)) return AUK_RESOURCE_LIMIT;
        s = calloc(1, sizeof(*s));
        if (!s) return AUK_NO_MEMORY;
        s->heads = calloc(16, sizeof(entry *));
        if (!s->heads) {
            free(s);
            return AUK_NO_MEMORY;
        }
        s->bytes = sizeof(*s) + 16 * sizeof(entry *);
        s->capacity = 16;
        *pool = s;
    }
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < n; ++i) hash = (hash ^ (unsigned char)text[i]) * UINT64_C(1099511628211);
    size_t index = (size_t)hash & (s->capacity - 1);
    for (entry *e = s->heads[index]; e; e = e->next) {
        if (e->hash == hash && e->length == n && !memcmp(e->text, text, n)) {
            *out = (int64_t)(intptr_t)e->text;
            return AUK_OK;
        }
    }
    size_t bytes = sizeof(entry) + n + 1;
    if (s->bytes > limit || bytes > limit - s->bytes) return AUK_RESOURCE_LIMIT;
    if (s->used >= s->capacity && s->capacity <= (limit - s->bytes - bytes) / sizeof(entry *) / 2) {
        size_t capacity = s->capacity * 2;
        entry **heads = calloc(capacity, sizeof(entry *));
        if (!heads) return AUK_NO_MEMORY;
        for (size_t i = 0; i < s->capacity; ++i) {
            entry *e = s->heads[i];
            while (e) {
                entry *next = e->next;
                size_t j = (size_t)e->hash & (capacity - 1);
                e->next = heads[j];
                heads[j] = e;
                e = next;
            }
        }
        free(s->heads);
        s->heads = heads;
        s->bytes += s->capacity * sizeof(entry *);
        s->capacity = capacity;
        index = (size_t)hash & (capacity - 1);
    }
    entry *e = malloc(bytes);
    if (!e) return AUK_NO_MEMORY;
    e->hash = hash;
    e->length = n;
    memcpy(e->text, text, n);
    e->text[n] = 0;
    e->next = s->heads[index];
    s->heads[index] = e;
    s->bytes += bytes;
    ++s->used;
    *out = (int64_t)(intptr_t)e->text;
    return AUK_OK;
}

/* Proleptic Gregorian calendar. The only time base is UTC. */
#define DAY_US INT64_C(86400000000)

static int before_year(int year) {
    int y = year - 1;
    /* Integer division must round down in the proleptic BC calendar. */
    return 365 * y + y / 4 - y / 100 + y / 400 - (y % 4 < 0) + (y % 100 < 0) - (y % 400 < 0);
}

bool auk_valid_time(auk_type type, int64_t v) {
    int64_t scale = type == AUK_DATE ? 1 : DAY_US;
    return v >= -before_year(1970) * scale && v < (before_year(10000) - before_year(1970)) * scale;
}

static int digits(const char *p, int n) {
    int v = 0;
    for (int i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9') return -1;
        v = 10 * v + p[i] - '0';
    }
    return v;
}

auk_status auk_parse_temporal(auk_type type, const char *p, size_t n, int64_t *out) {
    if (!p || !out || (type != AUK_DATE && type != AUK_TIMESTAMP)) return AUK_INVALID;
    int64_t day;
    if (n < 10 || !auk_iso_day(p, &day)) return AUK_INPUT;
    if (type == AUK_DATE) {
        if (n != 10) return AUK_INPUT;
        *out = day;
        return AUK_OK;
    }
    if (n < 19 || (p[10] != 'T' && p[10] != ' ') || p[13] != ':' || p[16] != ':') return AUK_INPUT;
    int h = digits(p + 11, 2), min = digits(p + 14, 2), sec = digits(p + 17, 2);
    if (h < 0 || h > 23 || min < 0 || min > 59 || sec < 0 || sec > 59) return AUK_INPUT;
    size_t i = 19;
    int fraction = 0, offset = 0;
    if (i < n && p[i] == '.') {
        size_t start = ++i;
        while (i < n && p[i] >= '0' && p[i] <= '9') ++i;
        size_t len = i - start;
        if (!len || len > 6) return AUK_INPUT;
        fraction = digits(p + start, (int)len);
        for (; len < 6; ++len) fraction *= 10;
    }
    if (n - i == 1 && p[i] == 'Z') ++i;
    else if (n - i == 6 && (p[i] == '+' || p[i] == '-') && p[i + 3] == ':') {
        int oh = digits(p + i + 1, 2), om = digits(p + i + 4, 2);
        if (oh < 0 || oh > 14 || om < 0 || om > 59 || (oh == 14 && om)) return AUK_INPUT;
        offset = (oh * 60 + om) * (p[i] == '-' ? -1 : 1);
        i += 6;
    }
    if (i != n) return AUK_INPUT;
    int64_t value = day * DAY_US + ((h * 60 + min - offset) * 60 + sec) * INT64_C(1000000) + fraction;
    if (!auk_valid_time(type, value)) return AUK_INPUT;
    *out = value;
    return AUK_OK;
}

/* 400 Gregorian years span 146097 days. Correct the estimate at
 * boundaries where the current cycle has an extra leap day. */
int auk_calendar_year(auk_type type, int64_t value) {
    int64_t day = type == AUK_DATE ? value : value / DAY_US - (value % DAY_US < 0);
    int ordinal = (int)day + before_year(1970);
    int year = 1 + (int)((int64_t)ordinal * 400 / 146097);
    if (before_year(year) > ordinal) --year;
    else if (before_year(year + 1) <= ordinal) ++year;
    return year;
}

auk_status auk_format_temporal(auk_type type, int64_t value, char *out, size_t capacity) {
    if (!out || !capacity || (type != AUK_DATE && type != AUK_TIMESTAMP) || !auk_valid_time(type, value))
        return AUK_INVALID;
    int64_t day = type == AUK_DATE ? value : value / DAY_US;
    int64_t rest = type == AUK_DATE ? 0 : value % DAY_US;
    if (rest < 0) {
        --day;
        rest += DAY_US;
    }
    int ordinal = (int)day + before_year(1970);
    int low = 1, high = 10000;
    while (low + 1 < high) {
        int mid = (low + high) / 2;
        if (before_year(mid) <= ordinal) low = mid;
        else high = mid;
    }
    int m = 1, d = ordinal - before_year(low);
    while (d >= auk_month_days(low, m)) {
        d -= auk_month_days(low, m);
        ++m;
    }
    int n;
    if (type == AUK_DATE) n = snprintf(out, capacity, "%04d-%02d-%02d", low, m, d + 1);
    else
        n = snprintf(out, capacity, "%04d-%02d-%02dT%02d:%02d:%02d.%06dZ", low, m, d + 1,
                     (int)(rest / 3600000000LL), (int)(rest / 60000000 % 60), (int)(rest / 1000000 % 60),
                     (int)(rest % 1000000));
    return n < 0 || (size_t)n >= capacity ? AUK_INVALID : AUK_OK;
}
