#include "parquet.h"
#include "file.h"
#include "types.h"
#include <math.h>

#include <stdlib.h>
#include <string.h>

/* Flat Parquet data pages. No unaligned loads or reads beyond a section. */
enum {
    PLAIN = 0,
    PLAIN_DICTIONARY = 2,
    RLE = 3,
    RLE_DICTIONARY = 8,
    DATA = 0,
    DICTIONARY = 2,
    DATA_V2 = 3,
    MAX_PAGE = 64 * 1024 * 1024
};

static uint32_t little(const uint8_t *p, unsigned bytes) {
    uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) value |= (uint32_t)p[i] << (8 * i);
    return value;
}

static int64_t bigint(const uint8_t *p) {
    uint64_t v = auk_le64(p);
    return v <= INT64_MAX ? (int64_t)v : -1 - (int64_t)~v;
}

/* Parquet stores a raw Snappy block, including its uncompressed size. */
static bool unpack(pq_span s, uint8_t *out, size_t size) {
    uint64_t declared;
    if (!pq_varint(&s, &declared) || declared != size) return false;
    size_t done = 0;
    while (s.n) {
        unsigned tag = *s.p++;
        --s.n;
        unsigned kind = tag & 3;
        size_t len = (tag >> 2) + 1;
        if (!kind) {
            if (len > 60) {
                unsigned bytes = (unsigned)len - 60;
                if (bytes > s.n) return false;
                uint32_t encoded = little(s.p, bytes);
                if (encoded >= size - done) return false;
                len = (size_t)encoded + 1;
                pq_take(&s, bytes, NULL);
            }
            if (len > s.n || len > size - done) return false;
            memcpy(out + done, s.p, len);
            pq_take(&s, len, NULL);
        } else {
            unsigned bytes = 1u << (kind - 1);
            if (bytes > s.n) return false;
            size_t distance = little(s.p, bytes);
            pq_take(&s, bytes, NULL);
            if (kind == 1) {
                distance |= (tag & 224) << 3;
                len = 4 + ((tag >> 2) & 7);
            }
            if (!distance || distance > done || len > size - done) return false;
            /* Overlapping copies repeat the bytes just emitted. */
            if (len <= distance) memcpy(out + done, out + done - distance, len);
            else
                for (size_t i = 0; i < len; ++i) out[done + i] = out[done + i - distance];
        }
        done += len;
    }
    return done == size;
}

/* The same RLE/bit-packed hybrid represents optional definition levels
 * (one bit) and dictionary indices (the width comes from the page). */
typedef struct {
    pq_span bytes;
    uint64_t bits;
    size_t left;
    uint32_t repeated;
    unsigned width;
    unsigned available;
    bool packed;
} runs;

static bool next_value(runs *r, uint32_t *out) {
    if (!r->left) {
        uint64_t header;
        if (!pq_varint(&r->bytes, &header) || header < 2 || header > UINT32_MAX) return false;
        r->packed = (header & 1) != 0;
        r->left = (size_t)(header >> 1);
        if (r->packed) {
            if (r->left > SIZE_MAX / 8) return false;
            r->left *= 8;
        } else {
            unsigned n = (r->width + 7) / 8;
            if (r->bytes.n < n) return false;
            r->repeated = little(r->bytes.p, n);
            if ((uint64_t)r->repeated >= (UINT64_C(1) << r->width)) return false;
            pq_take(&r->bytes, n, NULL);
        }
    }
    --r->left;
    if (!r->packed) {
        *out = r->repeated;
        return true;
    }
    while (r->available < r->width) {
        if (!r->bytes.n) return false;
        r->bits |= (uint64_t)*r->bytes.p++ << r->available;
        --r->bytes.n;
        r->available += 8;
    }
    *out = (uint32_t)(r->bits & ((UINT64_C(1) << r->width) - 1));
    r->bits >>= r->width;
    r->available -= r->width;
    return true;
}

static bool end_runs(runs *r, size_t count) {
    /* Some writers pad the last physical run to a full 256-value batch.
     * Consume that padding only within the declared stream boundaries. */
    if (r->left && (!count || r->left >= 256)) return false;
    uint32_t ignored;
    while (r->left)
        if (!next_value(r, &ignored)) return false;
    return !r->bytes.n && !r->available;
}

typedef struct {
    column_storage *column;
    const pq_layout *layout;
    int64_t *entries;
    size_t entries_count;
    pq_span dictionary;
    size_t row;
    size_t remaining;
    auk_status error;
    bool optional;
} decoder;

/* Decode flat PLAIN slots once, including dictionary entries. Text
 * belongs to the row group, independently of compressed page buffers. */
static bool plain_slot(decoder *d, pq_span *data, size_t index, int64_t *v) {
    const pq_layout *t = d->layout;
    if (!t) {
        if (data->n < 8) return false;
        *v = bigint(data->p);
        return pq_take(data, 8, NULL);
    }
    if (t->physical == 0) {
        if (index / 8 >= data->n) return false;
        *v = (data->p[index / 8] >> (index % 8)) & 1;
        return true;
    }
    if (t->physical == 6) {
        if (data->n < 4) return false;
        size_t n = auk_le32(data->p);
        pq_take(data, 4, NULL);
        if (n > data->n || !auk_valid_text((const char *)data->p, n)) return false;
        d->error = auk_save_text(t->texts, (const char *)data->p, n, AG_LIMIT(256u * 1024u * 1024u), v);
        return d->error == AUK_OK && pq_take(data, n, NULL);
    }
    if (data->n < t->width) return false;
    if (t->physical == 7) {
        uint64_t raw = data->p[0] & 128 ? UINT64_MAX : 0;
        for (unsigned i = 0; i < t->width; i++) raw = (raw << 8) | data->p[i];
        *v = (int64_t)raw;
    } else if (t->physical == 1) *v = (int32_t)auk_le32(data->p);
    else *v = bigint(data->p);
    if (t->type.id == AUK_DOUBLE) {
        double real;
        memcpy(&real, v, 8);
        if (!isfinite(real)) return false;
    }
    if ((t->type.id == AUK_DATE || t->type.id == AUK_TIMESTAMP) && !auk_valid_time((auk_type)t->type.id, *v))
        return false;
    if (t->type.id == AUK_DECIMAL) {
        int64_t power = 1;
        for (unsigned i = 0; i < t->type.precision; i++) power *= 10;
        if (*v <= -power || *v >= power) return false;
    }
    return pq_take(data, t->width, NULL);
}

static bool all_present(pq_span levels, size_t count) {
    uint64_t header;
    return pq_varint(&levels, &header) && header == 2 * count && levels.n == 1 && *levels.p == 1;
}

static void set_valid(uint8_t *bits, size_t start, size_t n) {
    size_t end = start + n;
    while (start < end && start % 8) {
        bits[start / 8] |= (uint8_t)(1u << (start % 8));
        ++start;
    }
    if (end - start >= 8) {
        memset(bits + start / 8, 255, (end - start) / 8);
        start = end - end % 8;
    }
    for (; start < end; ++start) bits[start / 8] |= (uint8_t)(1u << (start % 8));
}

static bool data_page(decoder *d, const pq_record *h, bool v2, pq_span levels, pq_span data, size_t count,
                      size_t encoding) {
    size_t null_count = 0;
    if (v2) {
        size_t rows;
        if (!pq_size(h, 2, PQ_I32, &null_count) || !pq_size(h, 3, PQ_I32, &rows) || rows != count ||
            null_count > count || (!d->optional && levels.n))
            return false;
    } else if (d->optional) {
        size_t mode;
        if (!pq_size(h, 3, PQ_I32, &mode) || mode != RLE || data.n < 4) return false;
        size_t bytes = auk_le32(data.p);
        pq_take(&data, 4, NULL);
        if (!pq_take(&data, bytes, &levels)) return false;
    }

    runs validity = {.bytes = levels, .width = 1};
    runs indices = {0};
    bool boolean_rle = d->layout && d->layout->physical == 0 && encoding == RLE;
    if (boolean_rle) {
        if (data.n < 4 || auk_le32(data.p) != data.n - 4) return false;
        pq_take(&data, 4, NULL);
        indices.width = 1;
        indices.bytes = data;
    } else if (encoding != PLAIN) {
        if ((encoding != RLE_DICTIONARY && encoding != PLAIN_DICTIONARY) || !d->dictionary.p) return false;
        if (data.n) {
            indices.width = *data.p;
            if (indices.width > 32) return false;
            pq_take(&data, 1, NULL);
            indices.bytes = data;
        }
    }
    if (!d->layout && count && (!d->optional || all_present(levels, count))) {
        if (v2 && null_count) return false;
        int64_t *dest = d->column->values + d->row;
        if (encoding == PLAIN) {
            if (data.n != count * 8) return false;
            const uint16_t one = 1;
            if (*(const uint8_t *)&one) memcpy(dest, data.p, data.n);
            else
                for (size_t j = 0; j < count; ++j) dest[j] = bigint(data.p + j * 8);
        } else {
            for (size_t j = 0; j < count; ++j) {
                uint32_t index;
                if (!next_value(&indices, &index) || index >= d->dictionary.n / 8) return false;
                dest[j] = bigint(d->dictionary.p + (size_t)index * 8);
            }
            if (!end_runs(&indices, count)) return false;
        }
        set_valid(d->column->validity, d->row, count);
        return true;
    }
    size_t missing = 0;
    for (size_t j = 0; j < count; ++j) {
        uint32_t valid = 1;
        if (d->optional && !next_value(&validity, &valid)) return false;
        if (!valid) {
            d->column->values[d->row + j] = 0;
            ++missing;
            continue;
        }
        int64_t v;
        if (encoding == PLAIN) {
            if (!plain_slot(d, &data, j - missing, &v)) return false;
        } else {
            uint32_t index;
            if (!next_value(&indices, &index)) return false;
            if (boolean_rle) v = index;
            else if (d->layout) {
                if (index >= d->entries_count) return false;
                v = d->entries[index];
            } else {
                if (index >= d->dictionary.n / 8) return false;
                v = bigint(d->dictionary.p + (size_t)index * 8);
            }
        }
        size_t row = d->row + j;
        d->column->values[row] = v;
        d->column->validity[row / 8] |= (uint8_t)(1u << (row % 8));
    }
    if (d->layout && d->layout->physical == 0 && encoding == PLAIN &&
        !pq_take(&data, (count - missing + 7) / 8, NULL))
        return false;
    return (!v2 || missing == null_count) && end_runs(&validity, count) &&
           (encoding == PLAIN ? data.n == 0 : end_runs(&indices, count - missing));
}

static auk_status read_pages(pq_span data, size_t data_offset, bool snappy, decoder *d, uint8_t **owned_dict) {
    size_t chunk_size = data.n;
    while (data.n) {
        size_t offset = chunk_size - data.n;
        pq_record page, h;
        size_t kind, size, compressed, count, encoding;
        if (!pq_read(&data, &page) || !pq_size(&page, 1, PQ_I32, &kind) || !pq_size(&page, 2, PQ_I32, &size) ||
            !pq_size(&page, 3, PQ_I32, &compressed) || (kind != DATA && kind != DICTIONARY && kind != DATA_V2))
            return AUK_INPUT;
        bool dict = kind == DICTIONARY, v2 = kind == DATA_V2;
        if (!pq_subrecord(&page,
                          dict ? 7
                          : v2 ? 8
                               : 5,
                          &h) ||
            !pq_size(&h, 1, PQ_I32, &count) || !pq_size(&h, v2 ? 4 : 2, PQ_I32, &encoding))
            return AUK_INPUT;
        if (dict) {
            if (offset || !data_offset || d->dictionary.p || (!d->layout && (count != size / 8 || size % 8)) ||
                (encoding != PLAIN && encoding != PLAIN_DICTIONARY))
                return AUK_INPUT;
        } else if (offset < data_offset || count > d->remaining) return AUK_INPUT;
        if (size > AG_LIMIT(MAX_PAGE)) return AUK_RESOURCE_LIMIT;
        pq_span payload;
        if (!pq_take(&data, compressed, &payload)) return AUK_INPUT;
        if (dict && chunk_size - data.n != data_offset) return AUK_INPUT;
        if (page.type[4]) {
            int64_t crc;
            if (!pq_number(&page, 4, PQ_I32, &crc) || (uint32_t)crc != auk_crc32(payload.p, payload.n))
                return AUK_INPUT;
        }
        bool decompress = snappy;
        pq_span levels = {0};
        if (v2) {
            size_t definition, repetition;
            if (!pq_size(&h, 5, PQ_I32, &definition) || !pq_size(&h, 6, PQ_I32, &repetition) || repetition ||
                definition > size || !pq_take(&payload, definition, &levels) || h.type[7] > PQ_FALSE)
                return AUK_INPUT;
            size -= definition;
            decompress = snappy && h.type[7] != PQ_FALSE;
        }
        uint8_t *buffer = NULL;
        if (decompress) {
            buffer = malloc(size ? size : 1);
            if (!buffer) return AUK_NO_MEMORY;
            if (!unpack(payload, buffer, size)) {
                free(buffer);
                return AUK_INPUT;
            }
            payload = (pq_span){buffer, size};
        } else if (payload.n != size) return AUK_INPUT;
        if (dict) {
            d->dictionary = payload;
            *owned_dict = buffer;
            if (d->layout) {
                if (!d->layout->physical || count > AG_LIMIT(MAX_PAGE) / sizeof(int64_t)) return AUK_INPUT;
                d->entries = calloc(count ? count : 1, sizeof(int64_t));
                if (!d->entries) return AUK_NO_MEMORY;
                d->entries_count = count;
                for (size_t j = 0; j < count; j++)
                    if (!plain_slot(d, &payload, j, d->entries + j)) return d->error ? d->error : AUK_INPUT;
                if (payload.n) return AUK_INPUT;
            }
        } else {
            bool ok = data_page(d, &h, v2, levels, payload, count, encoding);
            free(buffer);
            if (!ok) return d->error ? d->error : AUK_INPUT;
            d->remaining -= count;
            d->row += count;
        }
    }
    return d->remaining ? AUK_INPUT : AUK_OK;
}

auk_status pq_decode_chunk(pq_span data, size_t data_offset, bool snappy, bool optional, column_storage *column,
                            size_t row, size_t count, const pq_layout *layout) {
    decoder d = {.layout = layout, .column = column, .row = row, .remaining = count, .optional = optional};
    uint8_t *owned_dict = NULL;
    auk_status rc = read_pages(data, data_offset, snappy, &d, &owned_dict);
    free(d.entries);
    free(owned_dict);
    return rc;
}
