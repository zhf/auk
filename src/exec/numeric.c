#include "catalog.h"
#include "integer.h"
#include <inttypes.h>
#include <math.h>
#include <float.h>

/* Keep the external 16-byte slot ABI. HUGEINT uses one canonical signed
 * decimal span, so hashing, sorting and packed records agree on equality. */
bool r_parse_wide(const char *s, size_t length, __int128 *out) {
    if (!s || !length || length > 40) return false;
    bool neg = s[0] == '-';
    if (length == (size_t)neg || (s[neg] == '0' && length != 1)) return false;
    __int128 value = 0;
    for (size_t i = neg; i < length; ++i) {
        int digit = s[i] - '0';
        if (digit < 0 || digit > 9 || __builtin_mul_overflow(value, (__int128)10, &value) ||
            __builtin_add_overflow(value, (__int128)(neg ? -digit : digit), &value))
            return false;
    }
    *out = value;
    return true;
}

__int128 r_wide(cell v, dtype t) {
    if (t.id != TEAL_HUGEINT && !r_wide_decimal(t)) return v.as.i;
    __int128 result = 0;
    /* External spans have already passed r_valid. */
    r_parse_wide(v.as.text, v.length, &result);
    return result;
}

void r_wide_cell(__int128 value, cell *v, char *buffer) {
    char *end = buffer + 40, *p = end;
    *end = 0;
    bool neg = value < 0;
    unsigned __int128 magnitude = neg ? 0 - (unsigned __int128)value : (unsigned __int128)value;
    do {
        *--p = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    if (neg) *--p = '-';
    *v = (cell){.as.text = p, .length = (uint32_t)(end - p)};
}

teal_status r_narrow(__int128 value, dtype t, cell *v, char *buf) {
    if (t.id == TEAL_HUGEINT || r_wide_decimal(t)) {
        if (r_wide_decimal(t)) {
            __int128 limit = r_pow128(t.precision);
            if (value <= -limit || value >= limit) return TEAL_OVERFLOW;
        }
        r_wide_cell(value, v, buf);
        return TEAL_OK;
    }
    if (value < INT64_MIN || value > INT64_MAX) return TEAL_OVERFLOW;
    *v = (cell){.as.i = (int64_t)value};
    return r_valid(t, *v);
}

/* Print the shortest significant-digit count that round trips to
 * this binary32. Retain a fractional part for integral values. */
static int format_float(char *buf, double value) {
    int n = 0;
    for (int digits = 1; digits <= FLT_DECIMAL_DIG; ++digits) {
        n = snprintf(buf, R_SCRATCH, "%.*g", digits, value);
        if (n < 0 || n >= R_SCRATCH) return -1;
        if (strtof(buf, NULL) == (float)value) break;
    }
    /* Expand the chosen digits, not the widened approximation. */
    char *exponent = strchr(buf, 'e');
    if (exponent && fabs(value) >= 1 && fabs(value) < 1e16) {
        int pos = (int)(exponent - buf);
        int end = (value < 0) + 1 + atoi(exponent + 1);
        char *dot = strchr(buf, '.');
        if (dot) {
            memmove(dot, dot + 1, (size_t)(exponent - dot - 1));
            --pos;
        }
        while (pos < end) buf[pos++] = '0';
        buf[pos] = 0;
        n = pos;
    }
    if (!strpbrk(buf, ".e") && n < R_SCRATCH - 2) {
        memcpy(buf + n, ".0", 3);
        n += 2;
    }
    return n;
}

/* Reduce extended SQL years to a Gregorian cycle in the strict native
 * calendar. Keep the file parser, including its range checks, unchanged. */
#define CYCLE_US INT64_C(12622780800000000)
static teal_status extended_stamp(int64_t micros, bool zoned, cell *out, char *buf) {
    int64_t cycles = micros / CYCLE_US;
    int64_t rest = micros % CYCLE_US;
    char local[40];
    TRY(teal_format_temporal(TEAL_TIMESTAMP, rest, local, sizeof(local)));
    int year = teal_calendar_year(TEAL_TIMESTAMP, rest) + (int)cycles * 400;
    size_t end = strlen(local) - 1;
    while (local[end - 1] == '0') --end;
    if (local[end - 1] == '.') --end;
    local[10] = local[end] = 0;
    int n = snprintf(buf, R_SCRATCH, "%04d%s%s %s%s", year <= 0 ? 1 - year : year, local + 4,
                     year <= 0 ? " (BC)" : "", local + 11, zoned ? "+00" : "");
    if (n < 0 || n >= R_SCRATCH) return TEAL_CONVERSION;
    *out = (cell){.as.text = buf, .length = (uint32_t)n};
    return TEAL_OK;
}

static teal_status format_text(cell x, dtype a, cell *out, char *buf) {
    if (a.id == TEAL_HUGEINT) {
        *out = x;
        return TEAL_OK;
    }
    int n;
    if (a.id == TEAL_TIME || a.id == TEAL_TIMESTAMP_NS) {
        char stamp[40];
        int64_t divisor = a.id == TEAL_TIME ? 1000000 : 1000000000;
        int64_t seconds = x.as.i / divisor, fraction = x.as.i % divisor;
        if (fraction < 0) {
            --seconds;
            fraction += divisor;
        }
        TRY(teal_format_temporal(TEAL_TIMESTAMP, seconds * 1000000, stamp, sizeof(stamp)));
        stamp[10] = ' ';
        stamp[19] = 0;
        n = snprintf(buf, R_SCRATCH, "%s.%0*" PRId64, stamp + (a.id == TEAL_TIME ? 11 : 0),
                     a.id == TEAL_TIME ? 6 : 9, fraction);
        while (n > 0 && buf[n - 1] == '0') --n;
        if (n > 0 && buf[n - 1] == '.') --n;
        if (n < 0) return TEAL_CONVERSION;
        buf[n] = 0;
        *out = (cell){.as.text = buf, .length = (uint32_t)n};
        return TEAL_OK;
    }
    if (r_timestamp(a) && !teal_valid_time(TEAL_TIMESTAMP, x.as.i))
        return extended_stamp(x.as.i, a.id == TEAL_TIMESTAMP_TZ, out, buf);
    if (r_timestamp(a) || a.id == TEAL_DATE) {
        TRY(teal_format_temporal(a.id == TEAL_DATE ? TEAL_DATE : TEAL_TIMESTAMP, x.as.i, buf, R_SCRATCH));
        n = (int)strlen(buf);
        if (r_timestamp(a)) {
            buf[10] = ' ';
            --n;
            while (buf[n - 1] == '0') --n;
            if (buf[n - 1] == '.') --n;
            if (a.id == TEAL_TIMESTAMP_TZ) {
                memcpy(buf + n, "+00", 3);
                n += 3;
            }
            buf[n] = 0;
        }
    } else if (r_wide_decimal(a)) {
        bool neg = x.as.text[0] == '-';
        const char *digits = x.as.text + neg;
        int count = (int)x.length - neg;
        int point = count - a.scale;
        char value[R_SCRATCH];
        n = 0;
        if (neg) value[n++] = '-';
        if (point > 0) {
            memcpy(value + n, digits, (size_t)point);
            n += point;
        } else if (a.precision != a.scale) value[n++] = '0';
        if (a.scale) {
            value[n++] = '.';
            for (int i = point; i < count; ++i) value[n++] = i < 0 ? '0' : digits[i];
        }
        value[n] = 0;
        memcpy(buf, value, (size_t)n + 1);
    } else if (a.id == TEAL_DECIMAL && a.scale) {
        int64_t v = x.as.i < 0 ? -x.as.i : x.as.i, scale = r_power(a.scale);
        if (a.precision == a.scale)
            n = snprintf(buf, R_SCRATCH, "%s.%0*" PRId64, x.as.i < 0 ? "-" : "", (int)a.scale, v);
        else
            n = snprintf(buf, R_SCRATCH, "%s%" PRId64 ".%0*" PRId64, x.as.i < 0 ? "-" : "", v / scale,
                         (int)a.scale, v % scale);
    } else if (a.id == TEAL_BOOLEAN) n = snprintf(buf, R_SCRATCH, "%s", x.as.i ? "true" : "false");
    else if (a.id == TEAL_FLOAT) n = format_float(buf, x.as.real);
    else if (a.id == TEAL_DOUBLE) n = snprintf(buf, R_SCRATCH, "%.17g", x.as.real);
    else n = snprintf(buf, R_SCRATCH, "%" PRId64, x.as.i);
    if (n < 0 || n >= R_SCRATCH) return TEAL_CONVERSION;
    *out = (cell){.as.text = buf, .length = (uint32_t)n};
    return TEAL_OK;
}

/* Explicit DuckDB decimal casts round the first discarded digit, with
 * ties away from zero. Ordinary CSV conversion remains exact. */
static teal_status parse_decimal(const char *p, dtype t, cell *out, char *buf) {
    bool neg = *p == '-';
    if (neg || *p == '+') ++p;
    int frac = -1;
    __int128 value = 0, limit = r_pow128(t.precision);
    bool any = false;
    for (; *p; p++) {
        if (*p == '.' && frac < 0) {
            frac = 0;
            continue;
        }
        int digit = *p - '0';
        if (digit < 0 || digit > 9) return TEAL_CONVERSION;
        any = true;
        if (frac == t.scale) {
            if (digit >= 5) ++value;
        } else if (frac < t.scale) {
            if (value >= limit / 10) return TEAL_CONVERSION;
            value = value * 10 + digit;
        }
        if (frac >= 0) ++frac;
    }
    if (!any) return TEAL_CONVERSION;
    if (frac < 0) frac = 0;
    while (frac++ < t.scale) {
        if (value >= limit / 10) return TEAL_CONVERSION;
        value *= 10;
    }
    if (value >= limit) return TEAL_CONVERSION;
    return r_narrow(neg ? -value : value, t, out, buf);
}

teal_status r_convert(cell x, dtype a, dtype t, cell *out, char *buf) {
    if (x.is_null || r_same(a, t)) {
        *out = x;
        return TEAL_OK;
    }
    if (r_real(t)) {
        double d = r_real(a) ? x.as.real : (double)r_wide(x, a) / (double)r_pow128(a.scale);
        if (t.id == TEAL_FLOAT) return r_float(d, out);
        *out = (cell){.as.real = d};
        return TEAL_OK;
    }
    __int128 value = r_wide(x, a);
    if (t.scale >= a.scale) {
        if (__builtin_mul_overflow(value, r_pow128(t.scale - a.scale), &value)) return TEAL_OVERFLOW;
    } else {
        __int128 factor = r_pow128(a.scale - t.scale);
        if (value % factor) return TEAL_NUMERIC_RANGE;
        value /= factor;
    }
    return r_narrow(value, t, out, buf);
}

/* The DuckDB profile accepts surrounding space and an omitted seconds
 * component in SQL timestamp input. Keep the file format grammar strict. */
static teal_status timestamp_value(char *text, cell *out, bool zoned) {
    size_t n = strlen(text);
    const char *year_end = text + (*text == '-');
    year_end += strspn(year_end, "0123456789");
    int64_t year, cycles = 0;
    if (*year_end != '-' || strlen(year_end) < 6 || !teal_parse_i64(text, (size_t)(year_end - text), &year) ||
        year < -300000 || year > 300000)
        return TEAL_CONVERSION;
    bool bc = !strncasecmp(year_end + 6, " (BC)", 5);
    if (bc) {
        if (year <= 0) return TEAL_CONVERSION;
        year = 1 - year;
    }
    if (bc || year <= 0 || year > 9999 || year_end != text + 4) {
        cycles = (year - 2000) / 400;
        char local[R_SCRATCH];
        int bytes = snprintf(local, sizeof(local), "%04d%.6s%s", (int)(year - cycles * 400), year_end,
                             year_end + (bc ? 11 : 6));
        if (bytes < 0 || bytes >= R_SCRATCH) return TEAL_CONVERSION;
        memcpy(text, local, (size_t)bytes + 1);
        n = (size_t)bytes;
    }
    if (n > 10 && text[10] == ' ') {
        size_t skip = 11;
        while (text[skip] == ' ') skip++;
        memmove(text + 11, text + skip, n - skip + 1);
        n -= skip - 11;
    }
    if (n >= 16 && n + 3 < R_SCRATCH && (n == 16 || text[16] == 'Z' || text[16] == '+' || text[16] == '-')) {
        memmove(text + 19, text + 16, n - 16 + 1);
        memcpy(text + 16, ":00", 3);
    }
    if (zoned) {
        n = strlen(text);
        if (n == 10) memcpy(text + n, " 00:00:00", 10);
        else if (n >= 22 && n + 3 < R_SCRATCH && (text[n - 3] == '+' || text[n - 3] == '-'))
            memcpy(text + n, ":00", 4);
        else if (n >= 24 && n + 1 < R_SCRATCH && (text[n - 5] == '+' || text[n - 5] == '-')) {
            memmove(text + n - 1, text + n - 2, 3);
            text[n - 2] = ':';
        }
    }
    if (teal_datum_parse(KIND(TEAL_TIMESTAMP), text, out)) return TEAL_CONVERSION;
    __int128 micros = (__int128)cycles * CYCLE_US + out->as.i;
    if (micros <= INT64_MIN + 1 || micros >= INT64_MAX) return TEAL_CONVERSION;
    out->as.i = (int64_t)micros;
    return TEAL_OK;
}
teal_status r_cast(cell x, dtype a, dtype t, cell *out, char *buf, bool duck) {
    if (x.is_null || r_same(a, t)) {
        *out = x;
        return TEAL_OK;
    }
    if (t.id == TEAL_TEXT) return format_text(x, a, out, buf);
    if (a.id == TEAL_TEXT) {
        size_t len = x.length;
        const char *s = x.as.text;
        while (len && (*s == ' ' || *s == '\t')) {
            s++;
            len--;
        }
        while (len && (s[len - 1] == ' ' || s[len - 1] == '\t')) len--;
        if (len >= R_SCRATCH || memchr(s, 0, len)) return TEAL_CONVERSION;
        memcpy(buf, s, len);
        buf[len] = 0;
        if (duck && t.id == TEAL_DECIMAL) return parse_decimal(buf, t, out, buf);
        if (duck && t.id == TEAL_TIME) {
            if (len >= R_SCRATCH - 11) return TEAL_CONVERSION;
            memmove(buf + 11, buf, len + 1);
            memcpy(buf, "1970-01-01 ", 11);
            TRY(timestamp_value(buf, out, false));
            return r_valid(t, *out) ? TEAL_CONVERSION : TEAL_OK;
        }
        if (duck && r_timestamp(t)) return timestamp_value(buf, out, t.id == TEAL_TIMESTAMP_TZ);
        return teal_datum_parse(t, buf, out) == TEAL_OK ? TEAL_OK : TEAL_CONVERSION;
    }
    const int64_t day = INT64_C(86400000000);
    if (r_timestamp(a) && r_timestamp(t)) {
        *out = x;
        return TEAL_OK;
    }
    if (r_timestamp(a) && t.id == TEAL_TIME) {
        out->as.i = x.as.i % day;
        if (out->as.i < 0) out->as.i += day;
        return TEAL_OK;
    }
    if (r_timestamp(a) && t.id == TEAL_DATE) {
        out->as.i = x.as.i / day - (x.as.i % day < 0);
        return TEAL_OK;
    }
    if (a.id == TEAL_DATE && r_timestamp(t)) {
        out->as.i = x.as.i * day;
        return TEAL_OK;
    }
    if (a.id == TEAL_FLOAT && !r_real(t)) {
        double d = round(x.as.real * (double)r_pow128(t.scale));
        if (d < -0x1p127 || d >= 0x1p127) return TEAL_CONVERSION;
        return r_narrow((__int128)d, t, out, buf) ? TEAL_CONVERSION : TEAL_OK;
    }
    if (duck && a.scale > t.scale && !r_real(t)) {
        __int128 factor = r_pow128(a.scale - t.scale);
        __int128 v = r_wide(x, a);
        v += v < 0 ? -(factor / 2) : factor / 2;
        return r_narrow(v / factor, t, out, buf) == TEAL_OK ? TEAL_OK : TEAL_CONVERSION;
    }
    teal_status rc = r_convert(x, a, t, out, buf);
    return duck && rc == TEAL_OVERFLOW ? TEAL_CONVERSION : rc;
}
