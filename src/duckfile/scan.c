#include "duckfile/reader.h"

/* A column and its validity mask have independent segment boundaries. */
static df_segment segment(df_stream *s, dtype type, unsigned width, uint32_t left) {
    df_segment part = {0};
    if (df_field(s, 100)) df_uint(s); /* legacy absolute row_start */
    df_need(s, 101);
    part.count = df_limit(s, left);
    df_need(s, 102);
    df_need(s, 100);
    part.block = df_uint(s);
    if (df_field(s, 101)) part.offset = df_limit(s, UINT32_MAX);
    df_end(s);
    df_need(s, 103);
    part.codec = df_limit(s, 255);
    df_need(s, 104);
    df_stats(s, type, width, &part);
    if (df_field(s, 105)) df_fail(s->reader, AUK_INCOMPATIBLE, "unsupported DuckDB segment state");
    uint32_t available = s->reader->file->block - 8;
    if (!part.count || part.offset >= available) {
        df_fail(s->reader, AUK_CORRUPT, "invalid DuckDB segment extent");
        return part;
    }
    part.bytes = available - part.offset;
    if (df_field(s, 106)) {
        if (df_uint(s) != 1) df_fail(s->reader, AUK_CORRUPT, "missing DuckDB segment size");
        part.bytes = df_limit(s, part.bytes);
    }
    df_end(s);
    return part;
}

static auk_status column(df_scan *scan, const df_group *g, unsigned col, dtype t, unsigned width, cell *out,
                         const scan_filter *filter, bool *skip) {
    df_stream s = {.reader = &scan->meta, .ptr = g->columns[col]};
    df_need(&s, 100);
    uint32_t count = df_limit(&s, g->count), pos = 0;
    bool embedded = t.id == AUK_TEXT;
    for (uint32_t k = 0; k < count; ++k) {
        df_segment part = segment(&s, t, width, g->count - pos);
        if (s.reader->status) return s.reader->status;
        if (filter && filter->key == (int)col && part.count == g->count && part.bounds && !part.has_null &&
            (t.id == AUK_BIGINT || t.id == AUK_INTEGER) && (int64_t)part.min <= (int64_t)part.max &&
            ((int64_t)part.min >= filter->high || (int64_t)part.max < filter->low)) {
            *skip = true;
            return AUK_OK;
        }
        embedded &= part.codec == DF_DICT_FSST;
        TRY(df_decode(scan, &part, t, width, out + pos));
        pos += part.count;
    }
    if (pos != g->count) return AUK_CORRUPT;
    df_need(&s, 101);
    df_need(&s, 100);
    count = df_limit(&s, g->count);
    pos = 0;
    for (uint32_t k = 0; k < count; ++k) {
        df_segment part = segment(&s, KIND(AUK_SQLNULL), 0, g->count - pos);
        if (s.reader->status) return s.reader->status;
        if (part.codec == DF_EMBEDDED) {
            if (!embedded) return AUK_INCOMPATIBLE; /* DICT_FSST stores NULL as code zero. */
        } else TRY(df_validity(scan, &part, out + pos));
        pos += part.count;
    }
    df_end(&s);
    df_end(&s);
    if (s.reader->status) return s.reader->status;
    if (pos != g->count) return AUK_CORRUPT;
    for (uint32_t i = 0; i < pos; i++) {
        if (out[i].is_null) out[i] = (cell){.is_null = 1};
        else TRY(r_valid(t, out[i]));
    }
    return AUK_OK;
}

static auk_status visit_group(df_scan *scan, const source *src, const df_group *g, visitor emit, void *ctx,
                              const scan_filter *filter) {
    const auk_schema *schema = &src->spec.schema;
    unsigned fields[AUK_FIELDS], count = 0;
    bool needed[AUK_FIELDS] = {0};
    if (filter && filter->target) {
        for (unsigned i = 0; i < filter->count; ++i) needed[filter->fields[i]] = true;
    } else {
        for (unsigned i = 0; i < schema->count; ++i) needed[i] = true;
    }
    if (filter && filter->key >= 0 && (unsigned)filter->key < schema->count) {
        fields[count++] = (unsigned)filter->key;
        needed[filter->key] = false;
    }
    for (unsigned k = 0; k < schema->count; k++) if (needed[k]) fields[count++] = k;

    size_t slots = (size_t)g->count * count + 1;
    if (slots > DF_GROUP_BYTES / sizeof(cell)) return AUK_RESOURCE_LIMIT;
    scan->remaining = DF_GROUP_BYTES - slots * sizeof(cell);
    cell *values = calloc(slots, sizeof(cell));
    if (!values) return AUK_NO_MEMORY;
    auk_status rc = AUK_OK;
    bool skip = false;
    for (unsigned j = 0; j < count && !rc && !skip; j++) {
        unsigned col = fields[j];
        rc = column(scan, g, col, schema->fields[col].type, src->duck->widths[col], values + j * g->count,
                    filter, &skip);
    }
    if (skip) filter->stats->skipped++;
    cell row[AUK_FIELDS] = {0};
    for (uint32_t i = 0; i < g->count && !rc && !skip; i++) {
        if (g->deleted && (g->deleted[i / 8] & (1u << (i % 8)))) continue;
        for (unsigned j = 0; j < count; j++) row[fields[j]] = values[j * g->count + i];
        rc = emit(ctx, row);
        if (filter && filter->stop && *filter->stop) break;
    }
    free(values);
    while (scan->strings) {
        df_buffer *buf = scan->strings;
        scan->strings = buf->next;
        free(buf);
    }
    return rc;
}

/* Simple correlated EXISTS can visit the same file thousands of times.
 * Index the projected fixed-width fields for this execution only. Unused
 * columns, text and unproven predicates never enter the index. */
typedef struct {
    const scan_filter *filter;
    size_t used, capacity, mask;
    cell *values;
    uint32_t *links, *heads;
} df_lookup;

static auk_status remember(void *arg, const cell *row) {
    df_lookup *map = arg;
    const scan_filter *f = map->filter;
    if (map->used == map->capacity) return AUK_CORRUPT;
    size_t i = map->used++;
    if (row[f->column].is_null) return AUK_OK;
    for (unsigned j = 0; j < f->count; ++j) map->values[i * f->count + j] = row[f->fields[j]];
    size_t h = auk_bucket(row[f->column].as.i, map->mask);
    map->links[i] = map->heads[h];
    map->heads[h] = (uint32_t)i + 1;
    return AUK_OK;
}

static auk_status probe_exists(const source *src, visitor emit, void *ctx, auk_error *error,
                               const scan_filter *f, bool *handled) {
    correlation *index = f->seek;
    size_t stride = sizeof(cell) * f->count + sizeof(uint32_t);
    if (!index->attempted) {
        index->attempted = true;
        if (!src->rows || src->rows > UINT32_MAX || src->rows > r_available(f->work) / 2 / stride)
            return AUK_OK;
        for (unsigned j = 0; j < f->count; j++)
            if (r_span(src->spec.schema.fields[f->fields[j]].type)) return AUK_OK;
        size_t slots = 1;
        while (slots < src->rows) slots *= 2;
        size_t bytes = (size_t)src->rows * stride + slots * sizeof(uint32_t);
        if (bytes > r_available(f->work) / 2) return AUK_OK;
        cell *values = r_reserve(f->work, bytes);
        if (!values) return AUK_OK;
        uint32_t *links = (uint32_t *)(values + (size_t)src->rows * f->count);
        df_lookup map = {f, 0, (size_t)src->rows, slots - 1, values, links, links + src->rows};
        scan_filter read = *f;
        read.seek = NULL;
        read.stop = NULL;
        read.key = -1;
        auk_status rc = df_visit(src, remember, &map, error, &read);
        if (rc) {
            r_release(f->work, values, bytes);
            return rc;
        }
        index->data = values;
        index->bytes = bytes;
        index->heads = map.heads;
        index->mask = map.mask;
        f->stats->scanned += map.used;
    }
    if (!index->data) return AUK_OK;
    *handled = true;
    const cell *values = index->data;
    const uint32_t *links = index->heads - src->rows;
    for (uint32_t hit = index->heads[auk_bucket(f->value, index->mask)]; hit; hit = links[hit - 1]) {
        const cell *row = values + (size_t)(hit - 1) * f->count;
        for (unsigned j = 0; j < f->count; ++j) f->target[f->fields[j]] = row[j];
        if (f->target[f->column].as.i != f->value) continue;
        if (f->second) {
            cell v = f->target[f->second - 1];
            if (v.is_null || ((v.as.i == f->other) == f->unequal)) continue;
        }
        TRY(emit(ctx, f->target));
        if (*f->stop) break;
    }
    return AUK_OK;
}

auk_status df_visit(const source *src, visitor emit, void *ctx, auk_error *error, const scan_filter *filter) {
    if (filter && filter->seek && filter->stop && filter->target) {
        bool handled = false;
        TRY(probe_exists(src, emit, ctx, error, filter, &handled));
        if (handled) return AUK_OK;
        if (filter->require_seek) return AUK_RESOURCE_LIMIT;
    }
    df_table *table = src->duck;
    df_scan scan = {.meta.file = table->file, .data.file = table->file};
    auk_status rc = df_check_file(table->file) ? AUK_OK : AUK_BUSY;
    for (size_t i = 0; i < table->count && !rc; i++) {
        const df_group *g = table->groups + i;
        if (filter && filter->until_row && (g->start < filter->from_row || g->start >= filter->until_row)) continue;
        rc = visit_group(&scan, src, g, emit, ctx, filter);
        if (filter && filter->stop && *filter->stop) break;
    }
    if (!rc && !df_check_file(table->file)) rc = AUK_BUSY;
    if (rc && error && !error->message) {
        error->message = scan.meta.message ? scan.meta.message : scan.data.message;
        if (!error->message && rc == AUK_BUSY) error->message = "DuckDB input changed or WAL present";
    }
    free(scan.meta.data);
    free(scan.data.data);
    return rc;
}
