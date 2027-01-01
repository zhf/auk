#include "adapter.h"

column_store *dc_new_store(dc_database *db, const auk_schema *schema) {
    column_store *store = calloc(1, sizeof(*store));
    if (!store) return NULL;
    store->catalog = db->catalog;
    store->work = &db->memory;
    /* Only use dictionary codes if at least one dictionary page fits. */
    store->coded = r_available(store->work) >= DC_WORDS * (sizeof(dc_word) + 2 * sizeof(uint32_t));
    store->width = (int)schema->count;
    for (unsigned i = 0; i < schema->count; ++i) store->types[i] = schema->fields[i].type;
    return store;
}

static size_t indexed_keys(const column_store *t, int col) {
    return t->access[col] ? t->access[col]->distinct : 0;
}

auk_status dc_register_store(auk_catalog *catalog, const char *name, const auk_schema *schema,
                              column_store *store) {
    source entry = {.kind = R_STORED,
                    .spec.schema = *schema,
                    .rows = store->n,
                    .store = store,
                    .scan_columns = dc_scan,
                    .batch = dc_batch,
                    .parallel = dc_parallel,
                    .indexed_keys = indexed_keys};
    return r_register(catalog, name, &entry);
}

column_store *dc_empty_like(const column_store *src) {
    column_store *copy = calloc(1, sizeof(*copy));
    if (copy) {
        copy->identity = src->identity;
        copy->revision = src->revision;
        copy->width = src->width;
        copy->work = src->work;
        copy->catalog = src->catalog;
        copy->coded = src->coded;
        copy->plain = src->plain;
        memcpy(copy->types, src->types, sizeof(copy->types));
    }
    return copy;
}

typedef struct {
    column_store *table;
    dc_dictionary saved;
} transfer;
static auk_status copy_row(void *ctx, const cell *row) {
    transfer *t = ctx;
    return dc_append(t->table, &t->saved, row);
}

auk_status dc_copy_rows(column_store *dest, const column_store *src) {
    transfer t = {dest, dest->dict};
    size_t before = dest->n;
    auk_status rc = dc_scan(src, copy_row, &t, NULL);
    if (rc) dc_truncate(dest, before);
    dc_end_words(&dest->dict, &t.saved, dest->work, !rc);
    return rc;
}

/* Callers transfer the charge and reconcile text codes before publishing. */
void dc_move_blocks(column_store *dest, column_store *src) {
    if (!src->n) return;
    if (dest->last) dest->last->next = src->first;
    else dest->first = src->first;
    dest->last = src->last;
    dest->n += src->n;
    src->n = 0;
    src->first = src->last = NULL;
}

void dc_discard_rows(column_store *t) {
    dc_truncate(t, 0);
    dc_end_words(&t->dict, &(dc_dictionary){0}, t->work, false);
}

static void drop_indexes(column_store *t) {
    for (int j = 0; j < t->width; j++) {
        dc_index *idx = t->access[j];
        if (idx) {
            r_release(t->work, idx, idx->bytes);
            t->access[j] = NULL;
        }
    }
    t->indexed = false;
}

static dc_index *index_column(column_store *t, int j, size_t limit) {
    auk_block range = {0};
    size_t blocks = 0;
    for (const dc_block *b = t->first; b; b = b->next) {
        const auk_block *key = &b->columns[j].index;
        if (key->has_null || !key->has_key) return NULL;
        index_key(&range, key->min);
        index_key(&range, key->max);
        blocks++;
    }
    uint64_t span = (uint64_t)range.max - (uint64_t)range.min;
    if (span < 32 || span > 4 * t->n || blocks >= UINT32_MAX / AUK_DEFAULT_BLOCK_ROWS) return NULL;
    size_t slots = (size_t)span + 1;
    size_t links = slots < t->n ? t->n : 0;
    size_t bytes = sizeof(dc_index) + blocks * sizeof(index_block) + (slots + links) * sizeof(uint32_t);
    if (bytes > limit) return NULL;
    dc_index *idx = r_reserve(t->work, bytes);
    if (!idx) return NULL;
    idx->bytes = bytes;
    idx->slots = slots;
    idx->base = (uint64_t)range.min;
    idx->heads = (uint32_t *)(idx->dir + blocks);
    idx->next = links ? idx->heads + slots : NULL;
    size_t pos = 0;
    for (const dc_block *b = t->first; b; b = b->next) {
        idx->dir[idx->blocks++] = (index_block){b, pos};
        pos += b->count;
    }
    size_t distinct = 0;
    for (size_t k = blocks; k--;) {
        const dc_block *b = idx->dir[k].block;
        const dc_column *keys = b->columns + j;
        for (size_t i = b->count; i--;) {
            size_t slot = (uint64_t)dc_number(keys, i) - idx->base;
            distinct += !idx->heads[slot];
            if (idx->next) idx->next[idx->dir[k].start + i] = idx->heads[slot];
            else if (idx->heads[slot]) {
                r_release(t->work, idx, bytes);
                return NULL;
            }
            idx->heads[slot] = (uint32_t)(k * AUK_DEFAULT_BLOCK_ROWS + i + 1);
        }
    }
    idx->distinct = (uint32_t)distinct;
    return idx;
}

void dc_index_columns(column_store *t) {
    if (t->n < 8192 || t->n >= UINT32_MAX) return;
    size_t limit = r_available(t->work) / 8;
    for (int j = 0; j < t->width; j++) {
        if (!integral(t->types[j])) continue;
        dc_index *idx = index_column(t, j, limit);
        if (idx) {
            t->access[j] = idx;
            t->indexed = true;
            limit -= idx->bytes;
        }
    }
}
/* Keep wide SQL types intact. A private CSV partition starts with
 * signed 32-bit storage for integers and fixed-point coefficients.
 * A column that needed promotion stays wide in subsequent blocks. */
static bool narrow_column(const column_store *t, int j, bool bulk) {
    dtype type = t->types[j];
    return type.id == AUK_DATE || (bulk && !(t->wide & (UINT32_C(1) << j)) &&
                                    (integral(type) || (type.id == AUK_DECIMAL && !r_wide_decimal(type))));
}

enum { STORE_FIXED, STORE_INTEGER_KEY, STORE_COEFFICIENT, STORE_CODE, STORE_SPAN };

static size_t stride(const column_store *table, int j, bool bulk) {
    if (bulk && dc_coded(table, j) && table->dict.count <= UINT8_MAX) return 1;
    if (narrow_column(table, j, bulk) || dc_coded(table, j) || (bulk && r_span(table->types[j])))
        return sizeof(uint32_t);
    return r_span(table->types[j]) ? sizeof(cell) : sizeof(int64_t);
}

static auk_status new_block(column_store *table, size_t available, bool bulk) {
    /* Width and capacity are bounded by AUK_FIELDS and AUK_DEFAULT_BLOCK_ROWS. */
    size_t header = sizeof(dc_block) + table->width * sizeof(dc_column);
    size_t widths[AUK_FIELDS], per_row = 0, payload;
    for (int j = 0; j < table->width; j++) {
        widths[j] = stride(table, j, bulk);
        per_row += widths[j];
    }
    /* Keep the range engine's normal block size for narrow inputs. Bound
     * unused capacity when a wide table receives only a few inserts. */
    size_t capacity = AUK_DEFAULT_BLOCK_ROWS, bytes;
    /* A bulk writer owns the whole unpublished input. Use fewer
     * larger blocks for wide loads to amortize headers and allocator
     * rounding. Incremental and constrained stores retain small blocks. */
    size_t target = bulk && available >= 4194304 ? 1048576 : 262144;
    while (per_row * capacity > target) capacity /= 2;
    /* Start at 16 rows. Grow to successive powers of four until the first
     * full block boundary, without relocating committed vectors. */
    if (table->n < capacity) {
        size_t end = table->n ? 4 * table->n : 16;
        capacity = (end < capacity ? end : capacity) - table->n;
    }
    for (;;) {
        payload = 0;
        for (int j = 0; j < table->width; j++) payload += (widths[j] * capacity + 7) & ~(size_t)7;
        bytes = header + payload + table->width * ((capacity + 7) / 8);
        if (bytes <= available / 2 || capacity == 1) break;
        capacity /= 2;
    }
    if (bytes > available) return AUK_RESOURCE_LIMIT;
    dc_block *b = calloc(1, bytes);
    if (!b) return AUK_NO_MEMORY;
    b->capacity = capacity;
    b->bulk = bulk;
    b->bytes = bytes;
    unsigned char *data = (unsigned char *)b + header;
    unsigned char *bits = data + payload;
    for (int j = 0; j < table->width; j++) {
        dtype type = table->types[j];
        b->columns[j].kind = dc_coded(table, j)        ? STORE_CODE
                             : r_span(type)            ? STORE_SPAN
                             : integral(type)          ? STORE_INTEGER_KEY
                             : type.id == AUK_DECIMAL ? STORE_COEFFICIENT
                                                       : STORE_FIXED;
        b->columns[j].data = data;
        b->columns[j].narrow = narrow_column(table, j, bulk);
        b->columns[j].valid = bits;
        b->columns[j].tiny = widths[j] == 1;
        data += (widths[j] * capacity + 7) & ~(size_t)7;
        bits += (capacity + 7) / 8;
    }
    /* Private CSV blocks are append-only. Most fields are present, so
     * prefill validity and clear only the missing fields. */
    if (bulk) memset(data, 0xff, (size_t)(bits - data));
    if (table->last) table->last->next = b;
    else table->first = b;
    table->last = b;
    table->work->used += bytes;
    return AUK_OK;
}

static void record_key(auk_block *index, int64_t value) {
    if (!index->has_key) index->ordered = true;
    else if (value < index->max) index->ordered = false;
    index_key(index, value);
}

/* Store high-cardinality text once, with four bytes of metadata per
 * value. Validity distinguishes empty strings from missing values. */
static auk_status bulk_text(column_store *t, dc_block *b, dc_column *col, size_t i, cell v) {
    uint32_t *ends = col->data;
    size_t start = i ? ends[i - 1] : 0;
    if (v.length > UINT32_MAX - start) return AUK_RESOURCE_LIMIT;
    size_t end = start + v.length;
    dc_pool *p = col->pool;
    if (!p || p->capacity < end) {
        workspace *w = t->work;
        size_t old = p ? sizeof(*p) + p->capacity : 0;
        size_t available = old + r_available(w);
        if (available < sizeof(*p) + end) return AUK_RESOURCE_LIMIT;
        size_t size = old ? old * 2 : 4096;
        if (size < sizeof(*p) + end || size > available) size = sizeof(*p) + end;
        p = realloc(p, size);
        if (!p) return AUK_NO_MEMORY;
        p->capacity = size - sizeof(*p);
        b->bytes += size - old;
        w->used += size - old;
        col->pool = p;
    }
    memcpy(p->bytes + start, v.as.text, v.length);
    ends[i] = (uint32_t)end;
    return AUK_OK;
}

/* Discard growth slack once per completed block, before readers can
 * retain spans. A failed shrink leaves the original allocation charged. */
void dc_seal_block(column_store *t) {
    dc_block *b = t->last;
    if (!b || !b->count) return;
    for (int j = 0; j < t->width; j++) {
        dc_column *col = b->columns + j;
        if (!col->pool) continue;
        size_t n = ((uint32_t *)col->data)[b->count - 1];
        size_t spare = col->pool->capacity - n;
        if (spare) {
            dc_pool *p = realloc(col->pool, sizeof(*p) + n);
            if (p) {
                col->pool = p;
                p->capacity = n;
                b->bytes -= spare;
                t->work->used -= spare;
            }
        }
    }
}

/* Promote before writing the exceptional value. The embedded allocation
 * stays with the block. Its separate wide vector shares the same lifetime. */
auk_status dc_promote(column_store *t, dc_block *b, int j, size_t n) {
    dc_column *col = b->columns + j;
    size_t bytes = b->capacity * (col->tiny ? sizeof(uint32_t) : sizeof(int64_t));
    if (bytes > r_available(t->work)) return AUK_RESOURCE_LIMIT;
    void *wide = r_reserve(t->work, bytes);
    if (!wide) return AUK_NO_MEMORY;
    if (col->tiny) {
        for (size_t i = 0; i < n; ++i) ((uint32_t *)wide)[i] = ((uint8_t *)col->data)[i];
        col->tiny = false;
    } else {
        for (size_t i = 0; i < n; ++i) ((int64_t *)wide)[i] = ((int32_t *)col->data)[i];
        col->narrow = false;
        t->wide |= UINT32_C(1) << j;
    }
    col->data = wide;
    col->expanded = true;
    b->bytes += bytes;
    return AUK_OK;
}

/* Short per-column history only for private byte-coded CSV columns.
 * A hint refers to a stable first-page code. Always check the full word. */
static inline auk_status csv_intern(column_store *t, dc_column *col, cell text, uint32_t *code) {
    unsigned slot = text.length ? (unsigned char)text.as.text[0] & 3 : 0;
    uint32_t id = col->recent[slot];
    if (id) {
        const dc_word *word = t->dict.words + id - 1;
        if (word->length == text.length && !memcmp(word->data, text.as.text, text.length)) {
            *code = id;
            return AUK_OK;
        }
    }
    TRY(dc_intern(&t->dict, NULL, t->work, text, code));
    if (*code <= UINT8_MAX) col->recent[slot] = (uint8_t)*code;
    return AUK_OK;
}

/* Append to a private store. A CSV worker discards the entire store
 * on failure. An Appender with only fixed-width and coded columns can
 * instead roll back to the saved dictionary and previous row count. */
auk_status dc_bulk_row(column_store *t, const cell *row, const dc_dictionary *saved) {
    workspace *w = t->work;
    if (!t->last || t->last->count == t->last->capacity) {
        if (!saved) dc_seal_block(t);
        TRY(new_block(t, r_available(w), !saved));
    }
    dc_block *b = t->last;
    size_t i = b->count++;
    t->n++;
    uint8_t bit = (uint8_t)(1u << (i % 8));
    for (int j = 0; j < t->width; j++) {
        dc_column *col = b->columns + j;
        if (row[j].is_null) {
            col->valid[i / 8] &= (uint8_t)~bit;
            if (col->kind == STORE_SPAN && i) {
                uint32_t *ends = col->data;
                ends[i] = ends[i - 1];
            }
            col->index.has_null = true;
            continue;
        }
        if (col->kind == STORE_CODE) {
            uint32_t code;
            if (col->tiny) {
                TRY(csv_intern(t, col, row[j], &code));
            } else {
                TRY(dc_intern(&t->dict, saved, w, row[j], &code));
            }
            if (col->tiny && code > UINT8_MAX) TRY(dc_promote(t, b, j, i));
            if (col->tiny) ((uint8_t *)col->data)[i] = (uint8_t)code;
            else ((uint32_t *)col->data)[i] = code;
            /* CSV imports compute bounds after dictionary translation. */
            if (saved) index_key(&col->index, code);
        } else if (col->kind == STORE_SPAN) {
            TRY(bulk_text(t, b, col, i, row[j]));
        } else {
            int64_t v = row[j].as.i;
            if (col->narrow && (v < INT32_MIN || v > INT32_MAX)) TRY(dc_promote(t, b, j, i));
            if (col->narrow) ((int32_t *)col->data)[i] = (int32_t)v;
            else ((int64_t *)col->data)[i] = v;
            if (col->kind == STORE_INTEGER_KEY) record_key(&col->index, v);
            else if (col->kind == STORE_COEFFICIENT) index_key(&col->index, v);
        }
        if (saved) col->valid[i / 8] |= bit;
    }
    r_peak(w, 0);
    return AUK_OK;
}

static auk_status append_value(column_store *table, const dc_dictionary *saved, const cell *row) {
    if (table->indexed) drop_indexes(table);
    workspace *work = table->work;
    uint32_t codes[AUK_FIELDS] = {0};
    for (int j = 0; j < table->width; j++)
        if (dc_coded(table, j) && !row[j].is_null) TRY(dc_intern(&table->dict, saved, work, row[j], &codes[j]));
    size_t available = r_available(work);
    char *copies[AUK_FIELDS] = {0};
    auk_status rc = AUK_OK;
    /* Make every fallible allocation before publishing a slot. */
    for (int j = 0; j < table->width; j++) {
        if (row[j].is_null || codes[j] || !r_span(table->types[j])) continue;
        size_t n = (size_t)row[j].length + 1;
        if (n > available) {
            rc = AUK_RESOURCE_LIMIT;
            goto fail;
        }
        available -= n;
        copies[j] = dc_copy(row[j].as.text, row[j].length);
        if (!copies[j]) {
            rc = AUK_NO_MEMORY;
            goto fail;
        }
    }
    size_t payload = r_available(work) - available;
    if (!table->last || table->last->bulk || table->last->count == table->last->capacity) {
        rc = new_block(table, available, false);
        if (rc) goto fail;
    }
    dc_block *b = table->last;
    size_t i = b->count;
    uint8_t bit = (uint8_t)(1u << (i % 8));
    for (int j = 0; j < table->width; j++) {
        dc_column *col = &b->columns[j];
        if (row[j].is_null) {
            col->valid[i / 8] &= (uint8_t)~bit;
            col->index.has_null = true;
            continue;
        }
        col->valid[i / 8] |= bit;
        if (codes[j]) {
            ((uint32_t *)col->data)[i] = codes[j];
            index_key(&col->index, codes[j]);
        } else if (copies[j]) {
            cell *slot = (cell *)col->data + i;
            *slot = row[j];
            slot->as.text = copies[j];
        } else if (table->types[j].id == AUK_DATE) {
            ((int32_t *)col->data)[i] = (int32_t)row[j].as.i;
        } else {
            int64_t *data = col->data;
            data[i] = row[j].as.i;
            if (integral(table->types[j])) record_key(&col->index, data[i]);
            else if (table->types[j].id == AUK_DECIMAL) index_key(&col->index, data[i]);
        }
    }
    r_charge(work, payload);
    b->count++;
    table->n++;
    return AUK_OK;
fail:
    for (int j = 0; j < table->width; j++) free(copies[j]);
    return rc;
}

/* Insert a compatible chunk directly into the private vectors. Reserve
 * every slot in the current block before an intern can fail so that
 * the caller's chunk rollback also removes a partially filled block. */
auk_status dc_stage_vectors(column_store *t, const dc_dictionary *saved, const dc_chunk_input *src, size_t rows) {
    workspace *w = t->work;
    for (size_t pos = 0; pos < rows;) {
        if (!t->last || t->last->count == t->last->capacity) TRY(new_block(t, r_available(w), false));
        dc_block *b = t->last;
        size_t at = b->count, n = b->capacity - at;
        if (n > rows - pos) n = rows - pos;
        t->n += n;
        b->count += n;
        for (int j = 0; j < t->width; ++j) {
            dc_column *col = b->columns + j;
            const void *data = src[j].data;
            bool text = dc_coded(t, j);
            for (size_t i = pos; i < pos + n; i++) {
                size_t k = at + (i - pos);
                uint8_t mask = (uint8_t)(1u << (k % 8));
                if (!(src[j].valid[i / 64] & (UINT64_C(1) << (i % 64)))) {
                    col->valid[k / 8] &= (uint8_t)~mask;
                    col->index.has_null = true;
                    continue;
                }
                if (text) {
                    const duckdb_string_t *s = (const duckdb_string_t *)data + i;
                    uint32_t len = s->value.inlined.length;
                    const char *ptr =
                        len <= sizeof(s->value.inlined.inlined) ? s->value.inlined.inlined : s->value.pointer.ptr;
                    if (!auk_valid_utf8(ptr, len)) return AUK_INPUT;
                    uint32_t *code = (uint32_t *)col->data + k;
                    TRY(dc_intern(&t->dict, saved, w, (cell){.as.text = ptr, .length = len}, code));
                    index_key(&col->index, *code);
                } else {
                    int64_t value =
                        t->types[j].id == AUK_BIGINT ? ((const int64_t *)data)[i] : ((const int32_t *)data)[i];
                    ((int64_t *)col->data)[k] = value;
                    record_key(&col->index, value);
                }
                col->valid[k / 8] |= mask;
            }
        }
        r_peak(w, 0);
        pos += n;
    }
    return AUK_OK;
}

/* Transfer a large fixed-width batch without rebuilding every row.
 * Text must be dictionary encoded. Reserve its block capacity before
 * translating codes so failure can restore the dictionary and retry
 * by copying into the existing tail. No fallible work follows recoding. */
bool dc_link_staged(column_store *table, column_store *pending) {
    if (!table->last || pending->n < AUK_DEFAULT_BLOCK_ROWS || pending->n > SIZE_MAX - table->n) return false;
    for (int j = 0; j < table->width; ++j)
        if (r_span(table->types[j]) && (!dc_coded(table, j) || !dc_coded(pending, j))) return false;
    workspace *w = table->work;
    size_t bytes = 0;
    for (const dc_block *b = pending->first; b; b = b->next) bytes += b->bytes;
    if (bytes > r_available(w)) return false;
    w->used += bytes;
    dc_dictionary saved = table->dict;
    bool ok = dc_recode_blocks(table, pending, &saved);
    dc_end_words(&table->dict, &saved, w, ok);
    if (!ok) {
        w->used -= bytes;
        return false;
    }
    r_peak(w, 0);
    if (table->indexed) drop_indexes(table);
    dc_move_blocks(table, pending);
    pending->work->used -= bytes;
    return true;
}

/* Indexes are optional. A writer may evict them before a memory
 * limit would otherwise reject a row. No columns have been published
 * by a failed append and repeated dictionary interns are idempotent. */
auk_status dc_append(column_store *t, const dc_dictionary *saved, const cell *row) {
    auk_status rc = append_value(t, saved, row);
    if (rc == AUK_RESOURCE_LIMIT && t->catalog) {
        bool reclaimed = false;
        for (int i = 0; i < t->catalog->n; i++) {
            column_store *other = t->catalog->entries[i].store;
            if (other && other->indexed) {
                drop_indexes(other);
                reclaimed = true;
            }
        }
        if (reclaimed) rc = append_value(t, saved, row);
    }
    return rc;
}

/* With the write lock held, undo a failed statement. Only the last surviving
 * block can need new bounds, NULL flags or a new ordering proof. */
void dc_truncate(column_store *table, size_t keep) {
    if (keep >= table->n) return;
    if (table->indexed) drop_indexes(table);
    table->n = keep;
    dc_block **link = &table->first;
    table->last = NULL;
    while (*link) {
        dc_block *b = *link;
        size_t n = keep < b->count ? keep : b->count;
        keep -= n;
        if (n < b->count) {
            for (int j = 0; j < table->width; j++) {
                dc_column *col = b->columns + j;
                if (!b->bulk && r_span(table->types[j]) && !dc_coded(table, j)) {
                    cell *spans = col->data;
                    for (size_t i = n; i < b->count; i++) {
                        if (!present(col, i)) continue;
                        table->work->used -= (size_t)spans[i].length + 1;
                        free((void *)spans[i].as.text);
                    }
                }
                col->index = (auk_block){0};
                for (size_t i = 0; i < n; i++) {
                    if (!present(col, i)) col->index.has_null = true;
                    else if (integral(table->types[j])) record_key(&col->index, dc_number(col, i));
                    else if (dc_coded(table, j)) index_key(&col->index, dc_code(col, i));
                    else if (table->types[j].id == AUK_DECIMAL && !r_wide_decimal(table->types[j]))
                        index_key(&col->index, dc_number(col, i));
                }
            }
        }
        if (!n) {
            *link = b->next;
            table->work->used -= b->bytes;
            for (int j = 0; j < table->width; j++) {
                free(b->columns[j].pool);
                if (b->columns[j].expanded) free(b->columns[j].data);
            }
            free(b);
        } else {
            b->count = n;
            table->last = b;
            link = &b->next;
        }
    }
}

void dc_free_columns(column_store *table) {
    if (table && table->shares) {
        --table->shares;
        return;
    }
    if (table) {
        dc_discard_rows(table);
        free(table);
    }
}

/* Combine scalar aggregates of a single integral column into one native
 * range scan. The catalog still evaluates HAVING, casts and projections. */
unsigned dc_aggregate_mask(const scan_filter *f, int *value) {
    if (!f || !f->step) return 0;
    unsigned mask = 0;
    int field = -1;
    for (int i = f->step->lo; i < f->step->hi; i++) {
        const ins *n = f->code + i;
        if (!r_agg_op(n->op)) continue;
        if (n->val || n->b) return 0; /* DISTINCT or FILTER */
        if (n->a) {
            const ins *arg = f->code + n->a;
            if (arg->op != OP_FIELD || !integral(arg->type) || (field >= 0 && field != arg->val)) return 0;
            field = (int)arg->val;
        }
        switch (n->op) {
        case OP_COUNT: mask |= AUK_AGG_BIT(n->a ? AUK_COUNT_AMOUNT : AUK_COUNT_ALL); break;
        case OP_SUM: mask |= AUK_AGG_BIT(AUK_SUM_AMOUNT); break;
        case OP_AVG: mask |= AUK_AGG_BIT(AUK_AVG_AMOUNT); break;
        case OP_MIN: mask |= AUK_AGG_BIT(AUK_MIN_AMOUNT); break;
        case OP_MAX: mask |= AUK_AGG_BIT(AUK_MAX_AMOUNT); break;
        default: return 0;
        }
    }
    *value = field >= 0 ? field : 0;
    return mask;
}

static void transfer_totals(const scan_filter *f, const auk_total *batch) {
    for (int i = f->step->lo; i < f->step->hi; i++) {
        const ins *n = f->code + i;
        if (!r_agg_op(n->op)) continue;
        total *t = f->totals + i;
        t->count = (int64_t)(n->a ? batch->nonnull : batch->count);
        t->sum = batch->sum;
        if (n->op == OP_MIN || n->op == OP_MAX) t->best.as.i = n->op == OP_MIN ? batch->min : batch->max;
    }
}

static auk_column vector(const dc_column *col) {
    return (auk_column){col->data, col->index.has_null ? col->valid : NULL};
}

typedef struct {
    const dc_block *block;
    uint32_t index, next;
} location;

/* A filtered unique index keeps its immutable row locators and owns
 * one selection byte per key. Other lookups can use data for unrelated
 * scratch, including the duplicate-run cache. */
static inline const uint8_t *selected_keys(const correlation *idx) {
    return idx->index && idx->unique ? idx->data : NULL;
}

/* An empty bucket proves that the following inner join cannot match.
 * Nonempty hash buckets still undergo the usual full key comparison. */
static bool can_match(const correlation *idx, int field, const dc_column *cols, size_t i) {
    if (!idx) return true;
    const dc_column *key = cols + field;
    if (key->index.has_null && !present(key, i)) return false;
    int64_t value = dc_number(key, i);
    size_t h = idx->dense ? (uint64_t)value - idx->base : auk_bucket(value, idx->mask);
    if (h > idx->mask) return false;
    const uint8_t *keep = selected_keys(idx);
    return keep ? keep[h] != 0 : idx->heads[h] != 0;
}

static inline bool possible(const scan_filter *f, const dc_column *cols, size_t i) {
    return can_match(f->required, f->required_field, cols, i);
}

size_t dc_sorted_blocks(const column_store *t, int key) {
    size_t count = 0;
    int64_t last = INT64_MIN;
    for (const dc_block *b = t->first; b; b = b->next) {
        const auk_block *idx = &b->columns[key].index;
        if (!idx->has_key || !idx->ordered || idx->has_null || idx->min < last) return 0;
        last = idx->max;
        count++;
    }
    return count;
}

typedef struct {
    const dc_index *idx;
    const dc_guard *guard;
    const column_store *table;
    const scan_filter *filter;
    uint8_t *keep;
    size_t begin, end;
} index_job;

/* Uniqueness was checked while indexing. Consequently each worker writes
 * a disjoint set of positions, even if the input order is scattered. */
static void *select_keys(void *arg) {
    index_job *job = arg;
    const scan_filter *f = job->filter;
    const dc_index *idx = job->idx;
    for (size_t k = job->begin; k < job->end; k++) {
        const dc_block *b = idx->dir[k].block;
        const dc_column *keys = b->columns + f->column;
        /* The prepared code already accounts for an absent dictionary
         * word. Nullable blocks still require the guard's UNKNOWN rules. */
        const dc_test *test = job->guard->tests + job->guard->root;
        /* Propagate a filtered join through a unique index. The output
         * slots are disjoint, so a miss can write zero without a branch. */
        const correlation *req = f->required;
        const dc_column *link = req ? b->columns + f->required_field : NULL;
        if (req && req->dense && dc_in_domain(link, req->base, req->mask)) {
            const uint8_t *selected = selected_keys(req);
            if (!job->guard->root) {
                for (size_t i = 0; i < b->count; ++i) {
                    size_t h = (uint64_t)dc_number(link, i) - req->base;
                    job->keep[(uint64_t)dc_number(keys, i) - idx->base] =
                        selected ? selected[h] : req->heads[h] != 0;
                }
                continue;
            }
            if (test->simple && test->op->op == OP_AND && selected) {
                const dc_test *lo = job->guard->tests + test->a, *hi = job->guard->tests + test->b;
                const dc_column *col = b->columns + lo->a;
                if (!col->index.has_null) {
                    for (size_t i = 0; i < b->count; ++i) {
                        int64_t v = dc_number(col, i);
                        bool match = v >= lo->bound.as.i &&
                                     (hi->op->op == OP_LT ? v < hi->bound.as.i : v <= hi->bound.as.i);
                        size_t h = (uint64_t)dc_number(link, i) - req->base;
                        job->keep[(uint64_t)dc_number(keys, i) - idx->base] = match & selected[h];
                    }
                    continue;
                }
            }
        }
        if (!f->required && job->guard->root && test->coded && !test->bound.is_null &&
            !b->columns[test->a].index.has_null) {
            const dc_column *col = b->columns + test->a;
            bool equal = (test->op->op == OP_EQ) != test->invert;
            for (size_t i = 0; i < b->count; i++)
                job->keep[(uint64_t)dc_number(keys, i) - idx->base] = (dc_code(col, i) == test->word) == equal;
            continue;
        }
        for (size_t i = 0; i < b->count; i++) {
            if (possible(f, b->columns, i) &&
                (!job->guard->root || dc_accept(job->guard, job->guard->root, job->table, b->columns, i))) {
                size_t h = (uint64_t)dc_number(keys, i) - idx->base;
                job->keep[h] = 1;
            }
        }
    }
    return NULL;
}

/* A run of outer rows can probe the same duplicate chain with
 * different secondary values. Retain the positions and secondary
 * keys only, in input order and only within this execution partition. */
enum { RUN_POSITIONS = 64 };
typedef struct {
    int64_t value;
    int column;
    unsigned n;
    struct {
        int64_t key;
        uint32_t id;
        bool missing;
    } rows[RUN_POSITIONS];
} probe_run;

typedef struct {
    int64_t key;
    size_t block, offset;
    bool valid;
    const dc_block *dir[];
} ordered_cursor;

static bool indexed_seek(const column_store *t, const scan_filter *f, const dc_guard *guard) {
    const dc_index *idx = t->access[f->column];
    if (!idx) return false;
    correlation *seek = f->seek;
    if (guard->root || f->required) {
        if (idx->next) return false;
        size_t bytes = idx->slots;
        if (bytes > r_available(f->work) / 2) return false;
        uint8_t *keep = r_reserve(f->work, bytes);
        if (!keep) return false;
        unsigned n = f->workers > 1 && t->n >= 65536 ? f->workers : 1;
        index_job jobs[R_WORKERS];
        for (unsigned i = 0; i < n; i++)
            jobs[i] = (index_job){idx, guard, t, f, keep, idx->blocks * i / n, idx->blocks * (i + 1) / n};
        dc_parallel(n, select_keys, jobs, sizeof(*jobs));
        seek->data = keep;
        seek->bytes = bytes;
        f->stats->scanned += t->n;
    } else if (!f->join && !f->stop && idx->next && f->second && sizeof(probe_run) <= r_available(f->work) / 16) {
        seek->data = r_reserve(f->work, sizeof(probe_run));
        if (seek->data) {
            seek->bytes = sizeof(probe_run);
            seek->cached = true;
        }
    }
    seek->heads = idx->heads;
    seek->index = idx;
    seek->unique = !idx->next;
    seek->table = t;
    seek->column = f->column;
    seek->dense = true;
    seek->base = idx->base;
    seek->mask = idx->slots - 1;
    return true;
}

/* A partial guard accepts UNKNOWN to preserve SQL error order. Only
 * complete conjuncts whose inputs cannot be NULL are proven true. */
static void proven_terms(correlation *seek, const column_store *t, const dc_guard *guard) {
    if (!guard->local || !guard->root || guard->exact) return;
    bool nullable[AUK_FIELDS] = {0}, known[R_NODES + 1] = {0};
    for (const dc_block *b = t->first; b; b = b->next)
        for (int j = 0; j < t->width; j++) nullable[j] |= b->columns[j].index.has_null;
    for (unsigned i = 1; i <= guard->count; i++) {
        const dc_test *test = guard->tests + i;
        if (test->op->op == OP_AND || test->op->op == OP_OR) known[i] = known[test->a] && known[test->b];
        else known[i] = !nullable[test->a] && !(test->b < 0 ? test->bound.is_null : nullable[test->b]);
        if (known[i] && test->conjunct) {
            unsigned bit = test->conjunct - 1;
            seek->proven[bit / 64] |= UINT64_C(1) << (bit % 64);
        }
    }
}

static void build_seek(const column_store *t, const scan_filter *f) {
    correlation *seek = f->seek;
    seek->attempted = true;
    if (!t->n || t->n >= UINT32_MAX) return;
    dc_guard guard;
    dc_prepare_guard(&guard, f->conditions,
                     f->conditions ? (int)r_fields(f->conditions->program, f->conditions->step->left)->count : 0,
                     t);
    seek->filtered = guard.root && guard.exact && guard.local;
    if (f->join) proven_terms(seek, t, &guard);
    if (indexed_seek(t, f, &guard)) return;
    /* An ordered input only needs a directory of blocks. Duplicates
     * can span blocks and must still be visited in insertion order. */
    if (!f->join) {
        size_t blocks = dc_sorted_blocks(t, f->column);
        if (blocks) {
            size_t bytes = sizeof(ordered_cursor) + blocks * sizeof(dc_block *);
            if (bytes > r_available(f->work) / 2) return;
            ordered_cursor *cursor = r_reserve(f->work, bytes);
            if (!cursor) return;
            size_t j = 0;
            for (const dc_block *b = t->first; b; b = b->next) cursor->dir[j++] = b;
            seek->data = cursor;
            seek->blocks = blocks;
            seek->bytes = bytes;
            seek->table = t;
            seek->column = f->column;
            return;
        }
    }
    /* A NULL equality has unknown truth, so a later conjunct could still
     * raise an error. Leave nullable key columns to the ordinary scan. */
    auk_block range = {0};
    for (const dc_block *b = t->first; b; b = b->next) {
        const auk_block *index = &b->columns[f->column].index;
        if (!f->join && index->has_null) return;
        if (index->has_key) {
            index_key(&range, index->min);
            index_key(&range, index->max);
        }
    }
    seek->base = (uint64_t)range.min;
    uint64_t distance = (uint64_t)range.max - seek->base;
    seek->dense = distance <= t->n * 3;
    size_t slots = 1;
    if (seek->dense) slots = (size_t)distance + 1;
    else
        while (slots < t->n) slots *= 2;
    size_t bytes = (t->n + 1) * sizeof(location) + slots * sizeof(uint32_t);
    if (bytes > r_available(f->work) / 2) return;
    location *rows = r_reserve(f->work, bytes);
    if (!rows) return;
    seek->data = rows;
    seek->mask = slots - 1;
    seek->bytes = bytes;
    uint32_t *heads = (uint32_t *)(rows + t->n + 1);
    seek->heads = heads;
    seek->table = t;
    seek->column = f->column;
    size_t n = 0;
    for (const dc_block *b = t->first; b; b = b->next)
        for (size_t i = 0; i < b->count; i++)
            if (present(b->columns + f->column, i) && possible(f, b->columns, i) &&
                (!guard.root || dc_accept(&guard, guard.root, t, b->columns, i)))
                rows[++n] = (location){b, (uint32_t)i, 0};
    while (n) {
        location *r = rows + n;
        const dc_column *keys = r->block->columns + f->column;
        size_t h = seek->dense ? (uint64_t)dc_number(keys, r->index) - seek->base
                               : auk_bucket(dc_number(keys, r->index), seek->mask);
        r->next = heads[h];
        heads[h] = (uint32_t)n--;
    }
    f->stats->scanned += t->n;
}

static inline auk_status emit_row(const column_store *t, const dc_column *cols, size_t i, const scan_filter *f,
                                   visitor emit, void *ctx) {
    if (f && f->target) {
        for (unsigned k = 0; k < f->count; k++) {
            int j = f->fields[k];
            f->target[j] = dc_read(t, cols + j, j, i);
        }
        return emit(ctx, f->target);
    }
    cell row[AUK_FIELDS];
    for (int j = 0; j < t->width; j++) row[j] = dc_read(t, cols + j, j, i);
    return emit(ctx, row);
}

static inline bool second_match(const scan_filter *f, const dc_column *cols, size_t i) {
    if (!f->second) return true;
    const dc_column *key = cols + f->second - 1;
    /* In a correlated predicate a NULL can still require evaluation
     * of later terms. The join shortcut uses a single equality. */
    if (key->index.has_null && !present(key, i)) return !f->join;
    return (dc_number(key, i) == f->other) != f->unequal;
}

static auk_status seek_rows(const column_store *t, visitor emit, void *ctx, const scan_filter *f) {
    if (f->seek->index) {
        const dc_index *idx = f->seek->index;
        uint64_t slot = (uint64_t)f->value - idx->base;
        if (slot >= idx->slots) return AUK_OK;
        const uint8_t *keep = selected_keys(f->seek);
        if (keep && !keep[slot]) return AUK_OK;
        uint32_t id = f->seek->heads[slot];
        probe_run *run = f->seek->cached && f->second && !f->stop ? f->seek->data : NULL;
        if (run && run->column == f->second && run->value == f->value) {
            for (unsigned k = 0; k < run->n; k++) {
                if (!run->rows[k].missing && ((run->rows[k].key == f->other) == f->unequal)) continue;
                uint32_t row = run->rows[k].id - 1;
                const dc_block *b = idx->dir[row / AUK_DEFAULT_BLOCK_ROWS].block;
                TRY(emit_row(t, b->columns, row % AUK_DEFAULT_BLOCK_ROWS, f, emit, ctx));
            }
            return AUK_OK;
        }
        if (run) {
            run->column = 0;
            run->n = 0;
        }
        while (id) {
            const index_block *page = idx->dir + (id - 1) / AUK_DEFAULT_BLOCK_ROWS;
            size_t i = (id - 1) % AUK_DEFAULT_BLOCK_ROWS;
            const dc_column *cols = page->block->columns;
            if (run && run->n == RUN_POSITIONS) run = NULL;
            if (run) {
                const dc_column *key = cols + f->second - 1;
                unsigned k = run->n++;
                run->rows[k].id = id;
                run->rows[k].missing = key->index.has_null && !present(key, i);
                run->rows[k].key = run->rows[k].missing ? 0 : dc_number(key, i);
            }
            if (second_match(f, cols, i)) TRY(emit_row(t, cols, i, f, emit, ctx));
            if (!idx->next || (f->stop && *f->stop)) break;
            id = idx->next[page->start + i];
        }
        if (run) {
            run->column = f->second;
            run->value = f->value;
        }
        return AUK_OK;
    }
    if (f->seek->blocks) {
        ordered_cursor *cursor = f->seek->data;
        const dc_block *const *dir = cursor->dir;
        size_t lo = 0, hi = f->seek->blocks;
        /* Start at the first candidate of the last lookup. Never use
         * its stopping point: a duplicate run can span whole blocks. */
        if (cursor->valid && f->value >= cursor->key) {
            lo = cursor->block;
            if (dir[lo]->columns[f->column].index.max >= f->value) hi = lo;
            else ++lo;
        }
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (dir[mid]->columns[f->column].index.max < f->value) lo = mid + 1;
            else hi = mid;
        }
        size_t first = lo;
        for (; lo < f->seek->blocks; lo++) {
            const dc_block *b = dir[lo];
            const dc_column *col = b->columns + f->column;
            if (col->index.min > f->value) break;
            size_t i = 0;
            bool reuse = cursor->valid && cursor->block == lo && f->value >= cursor->key;
            if (reuse) i = cursor->offset;
            if (!reuse || f->value != cursor->key) i = dc_lower(col, i, b->count, f->value);
            if (lo == first) {
                cursor->valid = true;
                cursor->block = lo;
                cursor->offset = i;
                cursor->key = f->value;
            }
            for (; i < b->count && dc_number(col, i) == f->value; i++) {
                if (!second_match(f, b->columns, i)) continue;
                TRY(emit_row(t, b->columns, i, f, emit, ctx));
                if (f->stop && *f->stop) return AUK_OK;
            }
        }
        return AUK_OK;
    }
    const location *rows = f->seek->data;
    const uint32_t *heads = f->seek->heads;
    size_t h = f->seek->dense ? (uint64_t)f->value - f->seek->base : auk_bucket(f->value, f->seek->mask);
    if (h > f->seek->mask) return AUK_OK;
    for (uint32_t id = heads[h]; id; id = rows[id].next) {
        const location *r = rows + id;
        const dc_column *cols = r->block->columns;
        if (!f->seek->dense && dc_number(cols + f->column, r->index) != f->value) continue;
        if (!second_match(f, cols, r->index)) continue;
        TRY(emit_row(t, cols, r->index, f, emit, ctx));
        if (f->stop && *f->stop) break;
    }
    return AUK_OK;
}

/* Find a half-open interval implied by the local AND terms. Testing a
 * single column before following join pointers is cheap even for a wide
 * row. Keep the full predicate for survivors and nullable blocks. */
typedef struct {
    int64_t low, high;
    int field;
    bool bounded;
} scan_range;
static void find_interval(const dc_guard *g, int id, scan_range *range) {
    if (!id || range->bounded) return;
    const dc_test *t = g->tests + id;
    if (t->op->op == OP_AND) {
        find_interval(g, t->a, range);
        find_interval(g, t->b, range);
    } else if (t->simple && t->b < 0 && !t->invert && !t->bound.is_null) {
        if (t->op->op == OP_GE) {
            range->field = t->a;
            range->low = t->bound.as.i;
        } else if (t->op->op == OP_LT && range->field == t->a) {
            range->high = t->bound.as.i;
            range->bounded = true;
        }
    }
}
/* An ordered non-null block can only match a set bit within its
 * key bounds. Check whole words including the boundary words. A
 * false positive there just sends the block to the usual row checks. */
static bool possible_subset(const correlation *set, const auk_block *range, size_t count) {
    if (!range->has_key || range->has_null || !range->ordered) return true;
    int64_t low = (int64_t)set->base, high = (int64_t)(set->base + set->mask);
    if (range->max < low || range->min > high) return false;
    size_t first = range->min < low ? 0 : ((uint64_t)range->min - set->base) / 64;
    size_t last = range->max > high ? set->mask / 64 : ((uint64_t)range->max - set->base) / 64;
    if (last - first >= count) return true; /* Cheaper to check these rows individually. */
    const uint64_t *bits = set->data;
    for (size_t i = first; i <= last; ++i)
        if (bits[i]) return true;
    return false;
}

auk_status dc_scan(const column_store *table, visitor emit, void *ctx, const scan_filter *f) {
    if (f && f->seek) {
        if (!f->seek->attempted) build_seek(table, f);
        if (f->join && !emit) return AUK_OK;
        if (f->seek->data || f->seek->index) return seek_rows(table, emit, ctx, f);
        if (f->require_seek) return AUK_RESOURCE_LIMIT;
    }
    dc_guard guard;
    dc_prepare_guard(&guard, f ? f->conditions : NULL, 0, table);
    scan_range range = {.field = -1};
    find_interval(&guard, guard.root, &range);
    int value = 0;
    unsigned mask = dc_aggregate_mask(f, &value);
    auk_total batch = {0};
    int key = f ? f->key : -1;
    bool swap = false;
    bool sample_order = f && f->required && f->required->dense && f->future && guard.safe && f->future->dense &&
                        f->future->data && f->future->mask < f->required->mask / 8;
    size_t base = 0;
    for (const dc_block *b = table->first; b; b = b->next) {
        if (f && f->until_row) {
            /* Whole blocks belong to the partition containing their first row. */
            size_t first = base;
            base += b->count;
            if (first >= f->until_row) break;
            if (first < f->from_row) continue;
        }
        if (f && f->subset && f->subset->dense && !f->subset->has_null &&
            !possible_subset(f->subset, &b->columns[f->subset_column].index, b->count)) {
            f->stats->skipped++;
            continue;
        }
        if (key >= 0 && outside_range(&b->columns[key].index, f->low, f->high)) {
            f->stats->skipped++;
            continue;
        }
        if (mask) {
            if (key < 0 && mask == AUK_AGG_BIT(AUK_COUNT_ALL)) {
                batch.count += b->count;
                f->stats->scanned += b->count;
                continue;
            }
            const dc_column *keys = b->columns + (key >= 0 ? key : value);
            const dc_column *amounts = b->columns + value;
            if (keys->narrow || amounts->narrow) {
                uint64_t span = range_width(f->low, f->high);
                size_t lo = 0, hi = b->count;
                bool all = key < 0;
                if (!all && keys->index.ordered && !keys->index.has_null) {
                    lo = dc_lower(keys, lo, hi, f->low);
                    hi = dc_lower(keys, lo, hi, f->high);
                    all = true;
                }
                for (size_t i = lo; i < hi; ++i) {
                    if (!all) i = dc_next(keys, i, hi, (uint64_t)f->low, span);
                    if (i == hi) break;
                    if (mask == AUK_AGG_BIT(AUK_COUNT_ALL)) ++batch.count;
                    else {
                        bool valid = !amounts->index.has_null || present(amounts, i);
                        total_add(&batch, valid ? dc_number(amounts, i) : 0, !valid, mask);
                    }
                }
                f->stats->scanned += b->count;
                continue;
            }
            auk_block index = keys->index;
            auk_table view = {.keys = vector(keys),
                               .amounts = vector(b->columns + value),
                               .blocks = 1,
                               .rows = b->count,
                               .block_rows = b->count,
                               .index = &index};
            int64_t bounds[] = {f->low, f->high};
            auk_result stats = {0};
            auk_scan_total(&view, mask, key >= 0, bounds, true, &batch, &stats);
            f->stats->scanned += stats.rows_scanned;
            continue;
        }
        /* Avoid reconstructing wide rows rejected by the range. As in the
         * native kernel, scanned counts every slot in each candidate block. */
        const dc_column *keys = NULL;
        uint64_t width = 0;
        bool ranged = key >= 0;
        uint64_t lo = 0;
        if (ranged) {
            keys = b->columns + key;
            lo = (uint64_t)f->low;
            width = range_width(f->low, f->high);
        } else if (range.bounded && !b->columns[range.field].index.has_null) {
            keys = b->columns + range.field;
            lo = (uint64_t)range.low;
            width = range_width(range.low, range.high);
            ranged = true;
        }
        bool check_key = f && f->required;
        if (check_key && f->required->index && !f->required->data &&
            f->required->index->distinct == f->required->index->slots) {
            if (dc_in_domain(b->columns + f->required_field, f->required->base, f->required->mask))
                check_key = false;
        }
        /* Test a dense inner-join directory in a tight loop before any
         * secondary lookups. Block bounds prove that every subscript
         * is valid, even for a negative base. Preserve input order. */
        const dc_column *probe = NULL;
        bool future = f && f->future && guard.safe;
        const correlation *early = check_key ? f->required : NULL;
        /* A small filtered directory can eliminate probes before a
         * second, much larger random read. Only reorder safe tests. */
        if (sample_order && !ranged && b->count >= 128) {
            sample_order = false;
            /* Compare the same incoming rows once per scan partition.
             * Prefer the smaller directory only when it rejects more. */
            int gain = 0;
            size_t step = b->count / 128;
            for (size_t k = 0; k < b->count; k += step) {
                gain += can_match(f->required, f->required_field, b->columns, k);
                gain -= can_match(f->future, f->future_field, b->columns, k);
            }
            swap = gain > 0;
        }
        if (swap) early = f->future;
        if (early && !ranged && early->dense) {
            const dc_column *col = b->columns + (swap ? f->future_field : f->required_field);
            if (dc_in_domain(col, early->base, early->mask)) {
                probe = col;
                if (swap) future = false;
                else check_key = false;
            }
        }
        /* Stage selected row numbers before random lookups. A stop flag
         * needs exact early-exit accounting, so leave those probes scalar. */
        const uint8_t *keep = probe ? selected_keys(early) : NULL;
        bool direct = ranged && keys->narrow && !keys->index.has_null;
        if (f && !f->stop && !f->subset && (direct || keep)) {
            uint16_t rows[DC_LANES];
            size_t at = 0;
            while (at < b->count) {
                size_t begin = at, n = 0;
                if (direct) {
                    n = dc_range_rows(keys->data, &at, b->count, lo, width, rows);
                } else {
                    while (at < b->count && n < DC_LANES) {
                        size_t limit = dc_pass_end(at, b->count, n);
                        for (; at < limit; ++at) {
                            rows[n] = (uint16_t)at;
                            n += keep[(uint64_t)dc_number(probe, at) - early->base];
                        }
                    }
                }
                n = dc_filter_rows(&guard, guard.root, table, b->columns, rows, n);
                f->stats->scanned += at - begin - n;
                for (size_t j = 0; j < n; j++) {
                    size_t i = rows[j];
                    if ((future && !can_match(f->future, f->future_field, b->columns, i)) ||
                        (check_key && !possible(f, b->columns, i))) {
                        f->stats->scanned++;
                        continue;
                    }
                    TRY(emit_row(table, b->columns, i, f, emit, ctx));
                }
            }
            continue;
        }
        for (size_t i = 0; i < b->count; i++) {
            if (probe) {
                size_t start = i;
                const uint32_t *heads = early->heads;
                uint64_t base_key = early->base;
                const uint8_t *keep = selected_keys(early);
                if (keep) {
                    while (i < b->count && !keep[(uint64_t)dc_number(probe, i) - base_key]) ++i;
                } else {
                    while (i < b->count && !heads[(uint64_t)dc_number(probe, i) - base_key]) ++i;
                }
                f->stats->scanned += i - start;
                if (i == b->count) break;
            }
            if (ranged) {
                size_t next = dc_next(keys, i, b->count, lo, width);
                f->stats->scanned += next - i;
                if (next == b->count) break;
                i = next;
            }
            if (f && f->subset && f->subset->dense && !f->subset->has_null) {
                const dc_column *col = b->columns + f->subset_column;
                if ((!col->index.has_null || present(col, i)) && !r_in_bitmap(f->subset, dc_number(col, i))) {
                    f->stats->scanned++;
                    continue;
                }
            }
            if ((future && !can_match(f->future, f->future_field, b->columns, i)) ||
                (check_key && !possible(f, b->columns, i)) ||
                (guard.root && !dc_accept(&guard, guard.root, table, b->columns, i))) {
                f->stats->scanned++;
                continue;
            }
            TRY(emit_row(table, b->columns, i, f, emit, ctx));
            if (f && f->stop && *f->stop) return AUK_OK;
        }
    }
    if (mask) transfer_totals(f, &batch);
    return AUK_OK;
}

/* The caller takes one partition. Thread creation failure leaves that
 * partition to the caller as well, without replaying published results. */
void dc_parallel(unsigned n, void *(*fn)(void *), void *jobs, size_t stride) {
    pthread_t threads[R_WORKERS];
    unsigned started = 0;
    for (unsigned i = 1; i < n; i++) {
        void *job = (char *)jobs + stride * i;
        if (!pthread_create(&threads[started], NULL, fn, job)) started++;
        else fn(job);
    }
    fn(jobs);
    while (started) pthread_join(threads[--started], NULL);
}
