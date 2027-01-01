#include "duckfile/reader.h"
#include "types.h"

/* All offsets are relative to the checked segment. Data may be unaligned. */
static uint64_t word(const uint8_t *p, unsigned w) {
    if (w == 8) return auk_le64(p);
    if (w == 4) return auk_le32(p);
    return w == 2 ? p[0] | (unsigned)p[1] << 8 : p[0];
}

static void number(cell *v, dtype t, unsigned w, uint64_t u) {
    if (t.id == AUK_DOUBLE) memcpy(&v->as.real, &u, 8);
    else if (t.id == AUK_FLOAT) {
        float f;
        uint32_t bits = (uint32_t)u;
        memcpy(&f, &bits, 4);
        v->as.real = f;
    } else {
        unsigned shift = 64 - 8 * w;
        v->as.i = (int64_t)(u << shift) >> shift;
    }
}

static size_t packed_bytes(uint32_t count, unsigned bits) {
    return (size_t)((count + 31) / 32) * 4 * bits;
}

/* Packed integers are little-endian bit slices padded to 32 values. */
static uint64_t unpack(const uint8_t *p, unsigned w, uint32_t i) {
    if (!w) return 0;
    size_t bit = (size_t)i * w;
    unsigned shift = bit % 8;
    p += bit / 8;
    uint64_t v = p[0] >> shift;
    for (unsigned n = 8 - shift; n < w; n += 8) v |= (uint64_t)*++p << n;
    return w == 64 ? v : v & ((UINT64_C(1) << w) - 1);
}

static auk_status integers(const uint8_t *p, size_t n, uint32_t count, dtype t, unsigned w, cell *out) {
    if (n < 8) return AUK_CORRUPT;
    uint64_t end = auk_le64(p);
    unsigned groups = (count + 2047) / 2048;
    if (end > n || end < 8 + groups * 4) return AUK_CORRUPT;
    size_t limit = (size_t)end - groups * 4;
    for (unsigned j = 0; j < groups; j++) {
        uint32_t meta = auk_le32(p + end - 4 * (j + 1));
        unsigned mode = meta >> 24, off = meta & 0xffffff;
        if (mode < 2 || mode > 5 || off < 8 || off > limit) return AUK_CORRUPT;
        size_t head = w * (mode == 2 ? 1 : mode == 4 ? 3 : 2);
        if (head > limit - off) return AUK_CORRUPT;
        uint64_t base = word(p + off, w);
        uint64_t arg = mode == 2 ? 0 : word(p + off + w, w);
        uint64_t last = mode == 4 ? word(p + off + 2 * w, w) : 0;
        uint32_t len = count > 2048 ? 2048 : count;
        if (mode >= 4 && (arg > w * 8 || packed_bytes(len, (unsigned)arg) > limit - off - head))
            return AUK_CORRUPT;
        for (uint32_t k = 0; k < len; ++k) {
            uint64_t value = base;
            if (mode == 3) value += arg * k;
            if (mode >= 4) value += unpack(p + off + head, (unsigned)arg, k);
            if (mode == 4) value = last = last + value;
            number(out++, t, w, value);
        }
        count -= len;
    }
    return AUK_OK;
}

/* ALP and ALPRD store independent vectors with offsets in reverse
 * order at the end. Read the compressed payload and exception arrays
 * inside each vector's extent, including the final partial vector. */
static auk_status floating(const uint8_t *p, size_t n, uint32_t count, dtype t, unsigned w, bool rd, cell *out) {
    if (n < 8) return AUK_CORRUPT;
    size_t end = auk_le32(p), vectors = (count + 1023) / 1024;
    unsigned right = rd ? p[4] : 0, left = rd ? p[5] : 0, entries = rd ? p[6] : 0;
    size_t header = rd ? 7 + entries * 2 : 4;
    if (end > n || end < header + 4 * vectors || entries > 8 || left > 3 || right >= w * 8)
        return AUK_CORRUPT;
    size_t limit = end - 4 * vectors;
    for (size_t j = 0; j < vectors; ++j) {
        uint32_t len = count < 1024 ? count : 1024;
        size_t start = auk_le32(p + end - 4 * (j + 1));
        size_t stop = j + 1 == vectors ? limit : auk_le32(p + end - 4 * (j + 2));
        if (start < header || stop > limit || start >= stop) return AUK_CORRUPT;
        const uint8_t *v = p + start;
        size_t bytes = stop - start;
        if (rd && bytes < 2) return AUK_CORRUPT;
        if (rd ? word(v, 2) == UINT16_MAX : v[0] == UINT8_MAX) {
            unsigned off = rd ? 2 : 1;
            if (bytes < off + len * w) return AUK_CORRUPT;
            for (unsigned i = 0; i < len; i++) number(out + i, t, w, word(v + off + i * w, w));
        } else {
            if (!rd && bytes < 13) return AUK_CORRUPT;
            unsigned exceptions = (unsigned)word(v + (rd ? 0 : 2), 2), stride = rd ? 2 : w;
            unsigned bits = rd ? right : v[12];
            if (bits > 64 || exceptions > len) return AUK_CORRUPT;
            size_t at = rd ? 2 : 13, skip = packed_bytes(len, left);
            size_t extra = at + skip + packed_bytes(len, bits);
            if (bytes < extra + exceptions * (stride + 2)) return AUK_CORRUPT;
            const uint8_t *data = v + at + skip;
            if (rd) {
                for (unsigned i = 0; i < len; i++) {
                    unsigned index = (unsigned)unpack(v + at, left, i);
                    uint64_t high = index < entries ? word(p + 7 + 2 * index, 2) : 0;
                    number(out + i, t, w, high << right | unpack(data, bits, i));
                }
            } else {
                if (v[0] > (w == 4 ? 10 : 18) || v[1] > v[0]) return AUK_CORRUPT;
                double factor = (double)r_power(v[1]), scale = 1.0 / (double)r_power(v[0]);
                uint64_t base = auk_le64(v + 4);
                for (unsigned i = 0; i < len; i++) {
                    int64_t x = (int64_t)(base + unpack(data, bits, i));
                    out[i].as.real = w == 4 ? (float)x * (float)factor * (float)scale : (double)x * factor * scale;
                }
            }
            for (unsigned i = 0; i < exceptions; i++) {
                unsigned k = (unsigned)word(v + extra + stride * exceptions + 2 * i, 2);
                if (k >= len) return AUK_CORRUPT;
                uint64_t x = word(v + extra + stride * i, stride);
                if (rd) x = (x << right) | unpack(data, bits, k);
                number(out + k, t, w, x);
            }
        }
        count -= len;
        out += len;
    }
    return AUK_OK;
}

static auk_status runs(const uint8_t *p, size_t n, uint32_t count, dtype t, unsigned w, cell *out) {
    if (n < 8) return AUK_CORRUPT;
    uint64_t off = auk_le64(p);
    if (off < 8 || off > n) return AUK_CORRUPT;
    for (uint32_t i = 0; count; ++i) {
        if (i >= (off - 8) / w || i >= (n - off) / 2) return AUK_CORRUPT;
        uint32_t len = (uint32_t)word(p + off + 2 * i, 2);
        if (!len || len > count) return AUK_CORRUPT;
        uint64_t v = word(p + 8 + i * w, w);
        for (uint32_t j = 0; j < len; j++) number(out++, t, w, v);
        count -= len;
    }
    return AUK_OK;
}

static void *retain(df_scan *s, size_t bytes) {
    if (s->remaining < sizeof(df_buffer) || bytes > s->remaining - sizeof(df_buffer)) {
        df_fail(&s->data, AUK_RESOURCE_LIMIT, "DuckDB row group exceeds decode limit");
        return NULL;
    }
    s->remaining -= sizeof(df_buffer) + bytes;
    df_buffer *b = malloc(sizeof(*b) + bytes);
    if (!b) return NULL;
    b->next = s->strings;
    s->strings = b;
    return b->data;
}

static auk_status plain_text(df_scan *s, const uint8_t *p, size_t n, uint32_t count, cell *out) {
    if (n < 8) return AUK_CORRUPT;
    uint32_t size = auk_le32(p), end = auk_le32(p + 4);
    if (end > n || size > end || end - size < 8 + count * 4) return AUK_CORRUPT;
    char *buf = retain(s, size);
    if (!buf) return s->data.status ? s->data.status : AUK_NO_MEMORY;
    memcpy(buf, p + end - size, size);
    uint32_t prev = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t at = auk_le32(p + 8 + 4 * i);
        if (at > INT32_MAX) return AUK_INCOMPATIBLE; /* overflow strings */
        if (at < prev || at > size) return AUK_CORRUPT;
        out[i].as.text = buf + (size - at);
        out[i].length = at - prev;
        prev = at;
    }
    return AUK_OK;
}

typedef struct {
    const uint8_t *symbol[255];
    unsigned char length[255];
} df_symbols;

static auk_status symbols(df_symbols *d, const uint8_t *p, size_t n) {
    if (n < 17 || auk_le32(p + 4) != 20190218 || p[8]) return AUK_INCOMPATIBLE;
    size_t pos = 17, k = 0;
    for (unsigned j = 1; j <= 8; j++) {
        unsigned length = j % 8 + 1;
        for (unsigned i = 0; i < p[9 + j % 8]; i++) {
            if (k >= 255 || length > n - pos) return AUK_CORRUPT;
            d->symbol[k] = p + pos;
            d->length[k++] = (unsigned char)length;
            pos += length;
        }
    }
    return AUK_OK;
}

static auk_status expand(const df_symbols *d, const uint8_t *p, size_t n, char **dst, cell *out) {
    out->as.text = *dst;
    for (size_t i = 0; i < n; ++i) {
        unsigned code = p[i];
        if (code == 255) {
            if (++i == n) return AUK_CORRUPT;
            *(*dst)++ = (char)p[i];
        } else {
            if (!d->length[code]) return AUK_CORRUPT;
            memcpy(*dst, d->symbol[code], d->length[code]);
            *dst += d->length[code];
        }
    }
    out->length = (uint32_t)(*dst - out->as.text);
    return AUK_OK;
}

static size_t align8(size_t n) { return (n + 7) & ~(size_t)7; }

static auk_status dictionary(df_scan *s, const uint8_t *p, size_t n, const df_segment *seg, cell *out) {
    if (n < 16) return AUK_CORRUPT;
    unsigned size = auk_le32(p), count = seg->count;
    if (size > n) return AUK_CORRUPT;
    unsigned dict_count, width, lengths_width = 0, mode = 0;
    const uint8_t *dict, *lengths, *indices = NULL;
    df_symbols d = {0};
    if (seg->codec == DF_DICT_FSST) {
        dict_count = auk_le32(p + 4);
        mode = p[8];
        lengths_width = p[9];
        width = p[10];
        uint32_t sym = auk_le32(p + 12);
        /* FSST-only maps row i directly to i+1, after the NULL entry. */
        if (mode > 2 || width > 32 || lengths_width > 32 || !dict_count || dict_count > count + 1 ||
            (mode == 2 && dict_count != count + 1) || size > n - 16)
            return AUK_CORRUPT;
        dict = p + 16;
        size_t at = align8(16 + size);
        if (at > n || sym > n - at) return AUK_CORRUPT;
        if (mode) TRY(symbols(&d, p + at, sym));
        at = align8(at + sym);
        if (at > n || packed_bytes(dict_count, lengths_width) > n - at) return AUK_CORRUPT;
        lengths = p + at;
        at = align8(at + packed_bytes(dict_count, lengths_width));
        if (mode != 2) {
            if (at > n || packed_bytes(count, width) > n - at) return AUK_CORRUPT;
            indices = p + at;
        }
    } else {
        unsigned end = auk_le32(p + 4);
        if (end > n || end < size) return AUK_CORRUPT;
        dict = p + end - size;
        if (seg->codec == DF_FSST) {
            unsigned at = auk_le32(p + 12);
            lengths_width = auk_le32(p + 8);
            dict_count = count;
            width = 0;
            mode = 2;
            if (lengths_width > 32 || at != 16 + packed_bytes(count, lengths_width) || at > end - size)
                return AUK_CORRUPT;
            lengths = p + 16;
            /* Legacy non-compacted FSST blocks leave dict_size at zero.
             * Lengths grow backward from dict_end, after the symbol table. */
            if (!size) {
                for (unsigned i = 0; i < count; ++i) {
                    unsigned len = (unsigned)unpack(lengths, lengths_width, i);
                    if (len > end - at - size) return AUK_CORRUPT;
                    size += len;
                }
                dict = p + end - size;
            }
            if (size) TRY(symbols(&d, p + at, end - size - at));
        } else {
            if (n < 20) return AUK_CORRUPT;
            unsigned at = auk_le32(p + 8);
            dict_count = auk_le32(p + 12);
            width = auk_le32(p + 16);
            if (!dict_count || dict_count > count + 1) return AUK_CORRUPT;
            unsigned bits = 0;
            for (unsigned last = dict_count - 1; last; last >>= 1) bits++;
            if (width != bits || at != 20 + packed_bytes(count, width) ||
                at > end - size || dict_count > (end - size - at) / 4) return AUK_CORRUPT;
            indices = p + 20;
            lengths = p + at;
        }
    }
    cell *items = calloc(dict_count, sizeof(cell));
    if (!items) return AUK_NO_MEMORY;
    char *dst = retain(s, (size_t)size * (mode ? 8 : 1));
    auk_status rc = dst ? AUK_OK : s->data.status ? s->data.status : AUK_NO_MEMORY;
    uint32_t pos = 0;
    for (unsigned i = 0; i < dict_count && !rc; ++i) {
        uint32_t len = seg->codec == DF_DICT ? auk_le32(lengths + 4 * i) - pos
                                      : (uint32_t)unpack(lengths, lengths_width, i);
        if (len > size - pos || (seg->codec != DF_FSST && !i && len)) {
            rc = AUK_CORRUPT;
            break;
        }
        const uint8_t *str = dict + (seg->codec == DF_DICT_FSST ? pos : size - pos - len);
        if (mode) rc = expand(&d, str, len, &dst, items + i);
        else {
            memcpy(dst, str, len);
            items[i] = (cell){.as.text = dst, .length = len};
            dst += len;
        }
        pos += len;
    }
    for (unsigned i = 0; i < count && !rc; i++) {
        unsigned k = indices ? (unsigned)unpack(indices, width, i) : i + (seg->codec == DF_DICT_FSST);
        if (k >= dict_count) rc = AUK_CORRUPT;
        else {
            out[i] = items[k];
            if (seg->codec == DF_DICT_FSST && !k) out[i].is_null = 1;
        }
    }
    free(items);
    return rc;
}

static auk_status roaring(const uint8_t *p, size_t bytes, uint32_t count, cell *out);

auk_status df_decode(df_scan *scan, const df_segment *seg, dtype t, unsigned w, cell *out) {
    if (seg->codec == DF_CONSTANT) {
        if (seg->has_value && (!seg->bounds || seg->min != seg->max || !w)) return AUK_INCOMPATIBLE;
        for (uint32_t i = 0; i < seg->count; i++) {
            if (w) number(out + i, t, w, seg->min);
            else out[i].as.text = "";
        }
        return AUK_OK;
    }
    const uint8_t *block = df_block(&scan->data, seg->block);
    if (!block) return scan->data.status;
    const uint8_t *p = block + seg->offset;
    if (t.id == AUK_TEXT) {
        if (seg->codec == DF_PLAIN) return plain_text(scan, p, seg->bytes, seg->count, out);
        if (seg->codec == DF_DICT || seg->codec == DF_FSST || seg->codec == DF_DICT_FSST)
            return dictionary(scan, p, seg->bytes, seg, out);
    } else if (seg->codec == DF_PLAIN) {
        if (seg->count > seg->bytes / w) return AUK_CORRUPT;
        for (uint32_t i = 0; i < seg->count; ++i) number(out + i, t, w, word(p + i * w, w));
        return AUK_OK;
    } else if (seg->codec == DF_ROARING && t.id == AUK_BOOLEAN) {
        /* Boolean data uses the same bits as validity. NULLs have their own stream. */
        TRY(roaring(p, seg->bytes, seg->count, out));
        for (uint32_t i = 0; i < seg->count; ++i) {
            out[i].as.i = !out[i].is_null;
            out[i].is_null = 0;
        }
        return AUK_OK;
    } else if (seg->codec == DF_RLE) return runs(p, seg->bytes, seg->count, t, w, out);
    else if (seg->codec == DF_BITPACK && !r_real(t)) return integers(p, seg->bytes, seg->count, t, w, out);
    else if ((seg->codec == DF_ALP || seg->codec == DF_ALPRD) && r_real(t))
        return floating(p, seg->bytes, seg->count, t, w, seg->codec == DF_ALPRD, out);
    df_fail(&scan->data, AUK_INCOMPATIBLE, "unsupported DuckDB column compression");
    return AUK_INCOMPATIBLE;
}

/* Each Roaring container describes 2048 rows. Runs encode NULL spans.
 * Arrays list whichever side of the validity mask is less frequent. */
static auk_status roaring(const uint8_t *p, size_t bytes, uint32_t count, cell *out) {
    if (bytes < 8 || auk_le64(p) > bytes - 8) return AUK_CORRUPT;
    unsigned size = (unsigned)auk_le64(p), groups = (count + 2047) / 2048;
    p += 8;
    const uint8_t *types = p + size;
    size_t meta = bytes - 8 - size, header = packed_bytes(groups, 2);
    if (header > meta) return AUK_CORRUPT;
    unsigned nruns = 0;
    for (unsigned i = 0; i < groups; ++i) nruns += (unsigned)unpack(types, 2, i) >> 1;
    const uint8_t *lengths = types + header;
    header += packed_bytes(nruns, 7);
    if (header + groups - nruns > meta) return AUK_CORRUPT;
    const uint8_t *cards = types + header;
    unsigned pos = 0, run = 0;
    for (unsigned j = 0; j < groups; j++) {
        unsigned len = count > 2048 ? 2048 : count;
        unsigned kind = (unsigned)unpack(types, 2, j);
        bool spans = kind >= 2, inverted = kind & 1;
        unsigned n = spans ? (unsigned)unpack(lengths, 7, run++) : *cards++;
        bool bitmap = !spans && n == 249;
        unsigned entries = spans ? n * 2 : n;
        bool compact = entries >= 8;
        unsigned align = bitmap ? 8 : compact ? 1 : spans ? 4 : 2;
        pos = (pos + align - 1) & ~(align - 1);
        unsigned need = bitmap ? (len + 7) / 8 : compact ? 8 + entries : 2 * entries;
        if (pos > size || need > size - pos) return AUK_CORRUPT;
        const uint8_t *values = p + pos;
        if (bitmap) {
            for (unsigned i = 0; i < len; i++) out[i].is_null = 1 - ((values[i / 8] >> (i % 8)) & 1u);
        } else {
            for (unsigned i = 0; i < len; i++) out[i].is_null = !spans && !inverted;
            unsigned group = 0, left = 0, last = 0, start = 0;
            for (unsigned i = 0; i < entries; ++i) {
                unsigned v;
                if (compact) {
                    while (!left && group < 8) left = values[group++];
                    if (!left) {
                        /* The exclusive endpoint 2048 lies just beyond the
                         * eight 256-value groups and has no count byte. */
                        if (!spans || i + 1 != entries || len != 2048 || values[8 + i]) return AUK_CORRUPT;
                        v = 2048;
                    } else {
                        --left;
                        v = (group - 1) * 256 + values[8 + i];
                    }
                } else v = (unsigned)word(values + i * 2, 2);
                if (spans && (i & 1)) {
                    unsigned end = compact ? v : start + 1 + v;
                    if (end <= start || end > len + (unsigned)(!compact && i + 1 == entries)) return AUK_CORRUPT;
                    for (unsigned k = start; k < end && k < len; k++) out[k].is_null = 1;
                    last = end;
                } else {
                    if (v < last || v >= len) return AUK_CORRUPT;
                    if (spans) start = v;
                    else {
                        out[v].is_null = inverted;
                        last = v + 1;
                    }
                }
            }
        }
        pos += need;
        out += len;
        count -= len;
    }
    return AUK_OK;
}

auk_status df_validity(df_scan *scan, const df_segment *seg, cell *out) {
    if (seg->codec == DF_CONSTANT) {
        if (seg->has_null == seg->has_value) return AUK_CORRUPT;
        for (uint32_t i = 0; i < seg->count; i++) out[i].is_null = seg->has_null;
        return AUK_OK;
    }
    if (seg->codec == DF_ROARING) {
        const uint8_t *block = df_block(&scan->data, seg->block);
        if (!block) return scan->data.status;
        return roaring(block + seg->offset, seg->bytes, seg->count, out);
    }
    if (seg->codec != DF_PLAIN) {
        df_fail(&scan->data, AUK_INCOMPATIBLE, "unsupported DuckDB validity compression");
        return AUK_INCOMPATIBLE;
    }
    if ((seg->count + 7) / 8 > seg->bytes) return AUK_CORRUPT;
    const uint8_t *block = df_block(&scan->data, seg->block);
    if (!block) return scan->data.status;
    const uint8_t *p = block + seg->offset;
    for (uint32_t i = 0; i < seg->count; i++) out[i].is_null = 1 - ((p[i / 8] >> (i % 8)) & 1u);
    return AUK_OK;
}
