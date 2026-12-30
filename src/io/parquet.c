#include "parquet.h"
#include "catalog.h"
#include "stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAX_FOOTER = 32 * 1024 * 1024,
    MAX_CHUNK = 256 * 1024 * 1024,
    MAX_ROWS = 16 * 1024 * 1024,
    MAX_COLUMNS = 1024
};

typedef struct {
    FILE *handle;
    size_t data_end;
    uint8_t *buffer;
    size_t capacity;
} parquet_file;

static bool read_at(FILE *file, size_t offset, void *dest, size_t size) {
    return !fseek(file, (long)offset, SEEK_SET) && fread(dest, 1, size, file) == size;
}

bool pq_varint(pq_span *s, uint64_t *out) {
    uint64_t result = 0;
    for (unsigned shift = 0; shift <= 63 && s->n; shift += 7) {
        uint8_t byte = *s->p++;
        --s->n;
        if (shift == 63 && byte > 1) return false;
        result |= (uint64_t)(byte & 127) << shift;
        if (!(byte & 128)) {
            *out = result;
            return true;
        }
    }
    return false;
}

static bool integer(pq_span *s, int64_t *out) {
    uint64_t code;
    if (!pq_varint(s, &code)) return false;
    int64_t magnitude = (int64_t)(code >> 1);
    *out = (code & 1) ? -1 - magnitude : magnitude;
    return true;
}

static bool list_header(pq_span *s, unsigned *type, size_t *length) {
    if (!s->n) return false;
    uint8_t tag = *s->p++;
    --s->n;
    *type = tag & 15;
    uint64_t n = tag >> 4;
    if (n == 15 && !pq_varint(s, &n)) return false;
    if (n > s->n) return false;
    *length = (size_t)n;
    return true;
}

static bool record(pq_span *s, pq_record *out, unsigned depth);

static bool skip(pq_span *s, unsigned type, unsigned depth) {
    if (depth > 24) return false;
    uint64_t n;
    switch (type) {
    case PQ_TRUE:
    case PQ_FALSE:
    case PQ_BYTE: return pq_take(s, 1, NULL);
    case PQ_I16:
    case PQ_I32:
    case PQ_I64: return pq_varint(s, &n);
    case PQ_DOUBLE: return pq_take(s, 8, NULL);
    case PQ_BINARY: return pq_varint(s, &n) && n <= s->n && pq_take(s, (size_t)n, NULL);
    case PQ_STRUCT: return record(s, NULL, depth);
    case PQ_LIST:
    case PQ_SET: {
        unsigned item;
        size_t length;
        if (!list_header(s, &item, &length)) return false;
        for (size_t i = 0; i < length; ++i)
            if (!skip(s, item, depth + 1)) return false;
        return true;
    }
    case PQ_MAP: {
        if (!pq_varint(s, &n) || n > s->n / 2) return false;
        if (!n) return true;
        uint8_t types = *s->p++;
        --s->n;
        for (uint64_t i = 0; i < n; ++i)
            if (!skip(s, types >> 4, depth + 1) || !skip(s, types & 15, depth + 1)) return false;
        return true;
    }
    default: return false;
    }
}

static bool record(pq_span *s, pq_record *out, unsigned depth) {
    if (out) *out = (pq_record){0};
    int64_t id = 0;
    while (s->n) {
        uint8_t tag = *s->p++;
        --s->n;
        if (!tag) return true;
        unsigned type = tag & 15;
        if (tag >> 4) id += tag >> 4;
        else if (!integer(s, &id)) return false;
        if (id <= 0 || id > INT16_MAX) return false;
        pq_span before = *s;
        /* Struct booleans live in the type tag itself. */
        if (type != PQ_TRUE && type != PQ_FALSE && !skip(s, type, depth + 1)) return false;
        if (out && id < 16) {
            if (out->type[id]) return false;
            out->type[id] = (uint8_t)type;
            out->value[id] = (pq_span){before.p, before.n - s->n};
        }
    }
    return false;
}

bool pq_read(pq_span *s, pq_record *out) { return record(s, out, 0); }

bool pq_subrecord(const pq_record *r, int id, pq_record *out) {
    pq_span s = r->value[id];
    return r->type[id] == PQ_STRUCT && pq_read(&s, out) && !s.n;
}

bool pq_number(const pq_record *r, int id, int type, int64_t *out) {
    pq_span s = r->value[id];
    return r->type[id] == type && integer(&s, out) && (type == PQ_I64 || (*out >= INT32_MIN && *out <= INT32_MAX));
}

bool pq_size(const pq_record *r, int id, int type, size_t *out) {
    int64_t v;
    if (!pq_number(r, id, type, &v) || v < 0 || (uint64_t)v > SIZE_MAX) return false;
    *out = (size_t)v;
    return true;
}

static bool list(const pq_record *r, int id, unsigned expected, pq_span *s, size_t *n) {
    unsigned type;
    *s = r->value[id];
    return r->type[id] == PQ_LIST && list_header(s, &type, n) && type == expected;
}

static int column_id(pq_span name) {
    uint64_t n;
    if (!pq_varint(&name, &n) || n != name.n) return -1;
    if (n == 8 && !memcmp(name.p, "event_id", 8)) return 0;
    if (n == 6 && !memcmp(name.p, "amount", 6)) return 1;
    return -1;
}

static bool signed_bigint(const pq_record *field) {
    size_t type;
    if (!pq_size(field, 1, PQ_I32, &type) || type != 2) return false;
    if (field->type[6] && (!pq_size(field, 6, PQ_I32, &type) || type != 18)) return false;
    if (!field->type[10]) return true;
    pq_record logical, details;
    if (!pq_subrecord(field, 10, &logical) || !pq_subrecord(&logical, 10, &details)) return false;
    for (int i = 1; i < 16; ++i)
        if (i != 10 && logical.type[i]) return false;
    return details.type[1] == PQ_BYTE && *details.value[1].p == 64 && details.type[2] == PQ_TRUE;
}

typedef struct {
    size_t columns;
    int selected[MAX_COLUMNS];
    bool optional[2];
} schema;

static bool read_schema(const pq_record *footer, schema *out) {
    pq_span fields;
    size_t n;
    pq_record field;
    if (!list(footer, 2, PQ_STRUCT, &fields, &n) || n < 3 || n > MAX_COLUMNS + 1 || !pq_read(&fields, &field) ||
        !pq_size(&field, 5, PQ_I32, &out->columns) || out->columns != n - 1 || field.type[1])
        return false;
    bool found[2] = {false, false};
    for (size_t i = 0; i < out->columns; ++i) {
        size_t repetition;
        if (!pq_read(&fields, &field) || field.type[5] || field.type[4] != PQ_BINARY ||
            !pq_size(&field, 3, PQ_I32, &repetition) || repetition > 1)
            return false;
        int col = column_id(field.value[4]);
        out->selected[i] = col;
        if (col < 0) continue;
        if (found[col] || !signed_bigint(&field)) return false;
        found[col] = true;
        out->optional[col] = repetition == 1;
    }
    return found[0] && found[1];
}

static bool matches(pq_span span, const char *name, int col) {
    if (!name) return column_id(span) == col;
    uint64_t n;
    return pq_varint(&span, &n) && span.n == n && n == strlen(name) && !memcmp(span.p, name, span.n);
}

static teal_status read_column(const pq_record *chunk, parquet_file *file, int col, bool optional,
                               column_storage *column, size_t start, size_t count, bool skip_payload,
                               const pq_layout *layout, const char *name) {
    pq_record meta;
    pq_span path;
    size_t n, type, codec, values, size, data;
    if (chunk->type[1] || chunk->type[8] || chunk->type[9] || !pq_subrecord(chunk, 3, &meta) ||
        !pq_size(&meta, 1, PQ_I32, &type) || type != (layout ? layout->physical : 2u) ||
        !list(&meta, 3, PQ_BINARY, &path, &n) || n != 1 || !matches(path, name, col) ||
        !pq_size(&meta, 4, PQ_I32, &codec) || codec > 1 || !pq_size(&meta, 5, PQ_I64, &values) ||
        values != count || !pq_size(&meta, 7, PQ_I64, &size) || !pq_size(&meta, 9, PQ_I64, &data))
        return TEAL_INPUT;
    if (!count && !size) return TEAL_OK;
    size_t offset = data;
    if (meta.type[11] && !pq_size(&meta, 11, PQ_I64, &offset)) return TEAL_INPUT;
    if (offset < 4 || offset > file->data_end || size > file->data_end - offset) return TEAL_INPUT;
    /* An empty Arrow row group may have a dictionary but no data page. */
    bool dict_only = !count && meta.type[11] && !data;
    if (!dict_only && (data < offset || data - offset >= size || (meta.type[11] && data == offset)))
        return TEAL_INPUT;
    if (skip_payload) return TEAL_OK;
    if (size > MAX_CHUNK) return TEAL_RESOURCE_LIMIT;
    TRY(teal_reserve_bytes(&file->buffer, &file->capacity, size));
    if (!read_at(file->handle, offset, file->buffer, size)) return TEAL_INPUT;
    return pq_decode_chunk((pq_span){file->buffer, size}, dict_only ? size : data - offset, codec == 1, optional,
                           column, start, count, layout);
}

static teal_status bad_file(teal_error *error, const char *message) {
    if (error) *error = (teal_error){.message = message};
    return TEAL_INPUT;
}

typedef struct {
    int64_t lo, hi;
    teal_parquet_stats stats;
} selection;

/* Compact selected rows toward the front. Writing a validity bit must
 * preserve later source bits in the same byte. */
static void retain_rows(teal_input *input, selection *filter, size_t first, size_t end) {
    column_storage *keys = &input->columns[0], *amounts = &input->columns[1];
    teal_column ids = {keys->values, keys->validity};
    size_t selected = 0;
    uint64_t width = range_width(filter->lo, filter->hi);
    for (size_t i = first; i < end; i = next_match(ids, i + 1, end, (uint64_t)filter->lo, width)) {
        size_t dest = selected++;
        if (dest == i) continue;
        bool valid = (amounts->validity[i / 8] & (1u << (i % 8))) != 0;
        uint8_t bit = (uint8_t)(1u << (dest % 8));
        keys->values[dest] = keys->values[i];
        keys->validity[dest / 8] |= bit;
        amounts->values[dest] = valid ? amounts->values[i] : 0;
        if (valid) amounts->validity[dest / 8] |= bit;
        else amounts->validity[dest / 8] &= (uint8_t)~bit;
    }
    input->rows = selected;
    filter->stats.rows_selected += selected;
}

/* One scratch allocation per column, reused for successive row groups.
 * An unfiltered materializing load instead decodes into its final columns. */
static teal_status reset_batch(teal_input *input, size_t n) {
    if (n > MAX_ROWS) return TEAL_RESOURCE_LIMIT;
    TRY(teal_input_reserve(input, n));
    input->rows = n;
    if (n) {
        for (int i = 0; i < 2; ++i) memset(input->columns[i].validity, 0, (n + 7) / 8);
    }
    return TEAL_OK;
}

static teal_status decode(parquet_file *file, pq_span footer_bytes, teal_input *input, selection *filter,
                          teal_emit emit, void *state, teal_error *error) {
    size_t total;
    pq_record footer;
    pq_span groups;
    size_t version, n;
    if (!pq_read(&footer_bytes, &footer) || footer_bytes.n || footer.type[8] ||
        !pq_size(&footer, 1, PQ_I32, &version) || (version != 1 && version != 2) ||
        !pq_size(&footer, 3, PQ_I64, &total) || !list(&footer, 4, PQ_STRUCT, &groups, &n))
        return bad_file(error, "invalid or unsupported Parquet metadata");
    schema fields;
    if (!read_schema(&footer, &fields))
        return bad_file(error, "expected flat signed INT64 columns event_id and amount");
    if (!emit) { TRY(reset_batch(input, total)); }
    if (filter) {
        filter->stats.row_groups = n;
        filter->stats.rows_total = total;
    }
    size_t consumed = 0;
    for (size_t i = 0; i < n; ++i) {
        pq_record group;
        pq_span chunks;
        size_t count, columns;
        if (!pq_read(&groups, &group) || !pq_size(&group, 3, PQ_I64, &count) || count > total - consumed ||
            !list(&group, 1, PQ_STRUCT, &chunks, &columns) || columns != fields.columns)
            return bad_file(error, "invalid Parquet row group");
        if (emit) { TRY(reset_batch(input, count)); }
        size_t start = emit ? 0 : consumed;
        pq_record selected[2];
        for (size_t j = 0; j < columns; ++j) {
            pq_record ignored;
            int col = fields.selected[j];
            if (!pq_read(&chunks, col < 0 ? &ignored : &selected[col]))
                return bad_file(error, "invalid Parquet column chunk");
        }
        size_t first = start;
        for (int col = 0; col < 2; ++col) {
            bool skip = filter && col == 1 && first == start + count;
            teal_status rc = read_column(&selected[col], file, col, fields.optional[col], &input->columns[col],
                                         start, count, skip, NULL, NULL);
            if (rc == TEAL_INPUT && error)
                *error = (teal_error){"invalid or unsupported Parquet column or page", 0, consumed + 1,
                                      (size_t)col + 1};
            if (rc != TEAL_OK) return rc;
            if (filter && col == 0) {
                teal_column keys = {input->columns[0].values, input->columns[0].validity};
                first = next_match(keys, start, start + count, (uint64_t)filter->lo,
                                   range_width(filter->lo, filter->hi));
            }
            if (skip) ++filter->stats.amount_chunks_skipped;
        }
        if (filter) retain_rows(input, filter, first, start + count);
        if (emit) { TRY(emit_input(input, emit, state)); }
        consumed += count;
    }
    if (consumed != total) return bad_file(error, "Parquet row count mismatch");
    return TEAL_OK;
}

/* The catalog adapter shares the footer, page parser and codec checks with
 * the two-column range adapter. Discover types independently of row data. */
typedef struct {
    teal_schema *schema;
    visitor emit;
    void *state;
} typed_scan;
static teal_status typed_field(pq_record *f, teal_field *field, pq_layout *t, bool *optional) {
    size_t physical, rep, conv = SIZE_MAX;
    if (f->type[5] || f->type[4] != PQ_BINARY || !pq_size(f, 1, PQ_I32, &physical) ||
        !pq_size(f, 3, PQ_I32, &rep) || rep > 1 || (f->type[6] && !pq_size(f, 6, PQ_I32, &conv)))
        return TEAL_INPUT;
    pq_span name = f->value[4];
    uint64_t n;
    if (!pq_varint(&name, &n) || n != name.n || !n || n >= TEAL_NAME ||
        !teal_valid_text((const char *)name.p, name.n))
        return TEAL_INPUT;
    memcpy(field->name, name.p, name.n);
    field->name[n] = 0;
    *optional = rep != 0;
    t->physical = (uint32_t)physical;
    t->width = physical == 1 ? 4 : 8;
    pq_record logical = {0}, details = {0};
    int annotation = 0;
    if (f->type[10]) {
        if (!pq_subrecord(f, 10, &logical)) return TEAL_INPUT;
        for (int k = 1; k < 16; ++k)
            if (logical.type[k]) {
                if (annotation || !pq_subrecord(&logical, k, &details)) return TEAL_INPUT;
                annotation = k;
            }
        if (!annotation) return TEAL_INPUT;
    }
    if (physical == 0 && !annotation && conv == SIZE_MAX) t->type = KIND(TEAL_BOOLEAN);
    else if (physical == 5 && !annotation && conv == SIZE_MAX) t->type = KIND(TEAL_DOUBLE);
    else if (physical == 6 && (!annotation || annotation == 1) && (conv == 0 || (annotation && conv == SIZE_MAX)))
        t->type = KIND(TEAL_TEXT);
    else if (physical == 1 && (!annotation || annotation == 6) && (conv == 6 || (annotation && conv == SIZE_MAX)))
        t->type = KIND(TEAL_DATE);
    else if (physical == 2 && (!annotation || annotation == 8) &&
             (conv == 10 || (annotation == 8 && conv == SIZE_MAX))) {
        if (annotation) {
            pq_record unit, us;
            if (!pq_subrecord(&details, 2, &unit) || !pq_subrecord(&unit, 2, &us) || unit.type[1] ||
                unit.type[3] || (details.type[1] != PQ_TRUE && details.type[1] != PQ_FALSE))
                return TEAL_INPUT;
        }
        t->type = KIND(TEAL_TIMESTAMP);
    } else if ((physical == 1 || physical == 2 || physical == 7) && (!annotation || annotation == 5) &&
               (conv == 5 || (annotation == 5 && conv == SIZE_MAX))) {
        size_t scale, precision, width = 0;
        if (!pq_size(f, 7, PQ_I32, &scale) || !pq_size(f, 8, PQ_I32, &precision) || !precision || precision > 18 ||
            scale > precision)
            return TEAL_INPUT;
        if (annotation) {
            size_t a, b;
            if (!pq_size(&details, 1, PQ_I32, &a) || !pq_size(&details, 2, PQ_I32, &b) || a != scale ||
                b != precision)
                return TEAL_INPUT;
        }
        if (physical == 7) {
            if (!pq_size(f, 2, PQ_I32, &width) || !width || width > 8) return TEAL_INPUT;
            t->width = (uint32_t)width;
        }
        t->type = (dtype){TEAL_DECIMAL, (uint8_t)precision, (uint8_t)scale};
    } else if (physical == 2 && signed_bigint(f)) t->type = KIND(TEAL_BIGINT);
    else if (physical == 1 && (conv == SIZE_MAX || conv == 17) &&
             (!annotation || (annotation == 10 && details.type[1] == PQ_BYTE && *details.value[1].p == 32 &&
                              details.type[2] == PQ_TRUE)))
        t->type = KIND(TEAL_INTEGER);
    else return TEAL_INPUT;
    field->type = t->type;
    return TEAL_OK;
}
static teal_status typed_group(parquet_file *file, typed_scan *scan, pq_span chunks, size_t count,
                               pq_layout *layout, bool *optional) {
    unsigned width = scan->schema->count;
    if (count > MAX_ROWS || count * width > 32u * 1024u * 1024u) return TEAL_RESOURCE_LIMIT;
    column_storage cols[TEAL_FIELDS] = {0};
    void *pool = NULL;
    teal_status rc = TEAL_OK;
    for (unsigned j = 0; j < width && !rc; j++) {
        pq_record chunk;
        if (!pq_read(&chunks, &chunk)) {
            rc = TEAL_INPUT;
            break;
        }
        cols[j].values = calloc(count ? count : 1, sizeof(int64_t));
        cols[j].validity = calloc(count / 8 + 1, 1);
        if (!cols[j].values || !cols[j].validity) {
            rc = TEAL_NO_MEMORY;
            break;
        }
        layout[j].texts = &pool;
        rc = read_column(&chunk, file, (int)j, optional[j], cols + j, 0, count, false, layout + j,
                         scan->schema->fields[j].name);
    }
    for (size_t i = 0; i < count && !rc; ++i) {
        cell row[TEAL_FIELDS] = {0};
        for (unsigned j = 0; j < width; ++j) {
            if (!(cols[j].validity[i / 8] & (1u << (i % 8)))) row[j].is_null = 1;
            else if (layout[j].type.id == TEAL_TEXT) {
                row[j].as.text = slot_text(cols[j].values[i]);
                row[j].length = (uint32_t)strlen(row[j].as.text);
            } else row[j].as.i = cols[j].values[i];
        }
        rc = scan->emit(scan->state, row);
    }
    for (unsigned j = 0; j < width; j++) {
        free(cols[j].values);
        free(cols[j].validity);
    }
    teal_free_texts(pool);
    return rc;
}
static teal_status decode_typed(parquet_file *file, pq_span data, typed_scan *scan) {
    pq_record footer, root;
    size_t version, total, n, width, groups_n;
    pq_span fields, groups;
    if (!pq_read(&data, &footer) || data.n || footer.type[8] || !pq_size(&footer, 1, PQ_I32, &version) ||
        (version != 1 && version != 2) || !pq_size(&footer, 3, PQ_I64, &total) ||
        !list(&footer, 2, PQ_STRUCT, &fields, &n) || n < 2 || n > TEAL_FIELDS + 1 || !pq_read(&fields, &root) ||
        root.type[1] || !pq_size(&root, 5, PQ_I32, &width) || width != n - 1 ||
        !list(&footer, 4, PQ_STRUCT, &groups, &groups_n))
        return TEAL_INPUT;
    teal_schema schema = {.count = (uint32_t)width};
    pq_layout layout[TEAL_FIELDS] = {0};
    bool optional[TEAL_FIELDS];
    for (size_t i = 0; i < width; i++) {
        pq_record f;
        if (!pq_read(&fields, &f)) return TEAL_INPUT;
        TRY(typed_field(&f, schema.fields + i, layout + i, optional + i));
    }
    if (!scan->emit) {
        *scan->schema = schema;
        return TEAL_OK;
    }
    if (scan->schema->count != width || memcmp(scan->schema->fields, schema.fields, width * sizeof(teal_field)))
        return TEAL_INCOMPATIBLE;
    for (size_t i = 0; i < groups_n; i++) {
        pq_record g;
        size_t count, cols;
        pq_span chunks;
        if (!pq_read(&groups, &g) || !pq_size(&g, 3, PQ_I64, &count) || count > total ||
            !list(&g, 1, PQ_STRUCT, &chunks, &cols) || cols != width)
            return TEAL_INPUT;
        TRY(typed_group(file, scan, chunks, count, layout, optional));
        total -= count;
    }
    return total ? TEAL_INPUT : TEAL_OK;
}

static teal_status read_parquet(FILE *handle, typed_scan *scan, teal_input *input, selection *filter,
                                teal_emit emit, void *state, teal_error *error) {
    long length = fseek(handle, 0, SEEK_END) ? -1 : ftell(handle);
    uint8_t header[4], trailer[8];
    if (length < 12 || !read_at(handle, 0, header, sizeof(header)) ||
        !read_at(handle, (size_t)length - 8, trailer, sizeof(trailer)) || memcmp(header, "PAR1", 4) ||
        memcmp(trailer + 4, "PAR1", 4))
        return bad_file(error, "invalid Parquet magic or truncated file");
    size_t n = teal_le32(trailer);
    if (!n || n > (size_t)length - 12) return bad_file(error, "invalid Parquet footer length");
    if (n > MAX_FOOTER) return TEAL_RESOURCE_LIMIT;
    parquet_file file = {.handle = handle, .data_end = (size_t)length - n - 8};
    uint8_t *metadata = malloc(n);
    if (!metadata) return TEAL_NO_MEMORY;
    teal_status rc = read_at(handle, file.data_end, metadata, n)
                         ? (scan ? decode_typed(&file, (pq_span){metadata, n}, scan)
                                 : decode(&file, (pq_span){metadata, n}, input, filter, emit, state, error))
                         : bad_file(error, "cannot read Parquet footer");
    free(metadata);
    free(file.buffer);
    return rc;
}

static teal_status load(const char *path, teal_input *input, selection *filter, teal_emit emit, void *state,
                        teal_error *error) {
    FILE *handle = fopen(path, "rb");
    if (!handle) return bad_file(error, "cannot open Parquet file");
    teal_status rc = read_parquet(handle, NULL, input, filter, emit, state, error);
    if (fclose(handle) && rc == TEAL_OK) rc = bad_file(error, "cannot close Parquet file");
    return rc;
}

static teal_status batches(const char *path, selection *filter, teal_emit emit, void *state, teal_error *error) {
    teal_input *scratch = calloc(1, sizeof(*scratch));
    if (!scratch) return TEAL_NO_MEMORY;
    teal_status rc = load(path, scratch, filter, emit, state, error);
    teal_input_destroy(scratch);
    return rc;
}

teal_status teal_scan_parquet(const char *path, const int64_t *bounds, teal_emit emit, void *state,
                              teal_error *error) {
    selection filter = {0};
    if (bounds) {
        filter.lo = bounds[0];
        filter.hi = bounds[1];
    }
    return batches(path, bounds ? &filter : NULL, emit, state, error);
}

/* Filtered table loads keep only emitted rows. A batch can start in the
 * middle of the previous batch's last validity byte. */
static teal_status collect(void *state, teal_column ids, teal_column amounts, size_t n) {
    teal_input *input = state;
    if (n > MAX_ROWS - input->rows) return TEAL_RESOURCE_LIMIT;
    size_t needed = input->rows + n;
    if (needed > input->capacity) {
        size_t capacity = input->capacity * 2;
        if (capacity < needed) capacity = needed;
        if (capacity > MAX_ROWS) capacity = MAX_ROWS;
        TRY(teal_input_reserve(input, capacity));
    }
    for (int c = 0; c < 2; ++c) {
        teal_column src = c ? amounts : ids;
        column_storage *col = &input->columns[c];
        memcpy(col->values + input->rows, src.values, n * sizeof(int64_t));
        for (size_t i = 0; i < n; ++i) {
            size_t row = input->rows + i;
            if (!(row % 8)) col->validity[row / 8] = 0;
            if (valid_at(src, i)) col->validity[row / 8] |= (uint8_t)(1u << (row % 8));
        }
    }
    input->rows = needed;
    return TEAL_OK;
}

static teal_status load_parquet(const char *path, size_t block_rows, selection *filter, teal_input **out,
                                teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!path || !block_rows) return TEAL_INVALID;
    teal_input *input = calloc(1, sizeof(*input));
    if (!input) return TEAL_NO_MEMORY;
    teal_status rc =
        filter ? batches(path, filter, collect, input, error) : load(path, input, NULL, NULL, NULL, error);
    if (rc == TEAL_OK) rc = teal_index_input(input, block_rows);
    if (rc != TEAL_OK) teal_input_destroy(input);
    else *out = input;
    return rc;
}

teal_status teal_load_parquet(const char *path, size_t block_rows, teal_input **out, teal_error *error) {
    return load_parquet(path, block_rows, NULL, out, error);
}

teal_status teal_load_parquet_range(const char *path, size_t block_rows, int64_t lo, int64_t hi, teal_input **out,
                                    teal_parquet_stats *stats, teal_error *error) {
    selection filter = {.lo = lo, .hi = hi};
    teal_status rc = load_parquet(path, block_rows, &filter, out, error);
    if (stats && rc == TEAL_OK) *stats = filter.stats;
    return rc;
}

teal_status r_parquet(const char *path, teal_schema *schema, visitor emit, void *state) {
    FILE *f = fopen(path, "rb");
    if (!f) return TEAL_IO;
    typed_scan scan = {schema, emit, state};
    teal_status rc = read_parquet(f, &scan, NULL, NULL, NULL, NULL, NULL);
    if (fclose(f) && !rc) rc = TEAL_IO;
    return rc;
}
