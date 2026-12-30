#define _POSIX_C_SOURCE 200809L
#include "catalog.h"
#include "heap.h"
#include "storage.h"
#include <unistd.h>

/* The pack and the sorter share a checked, pointer-free record. */
_Static_assert(sizeof(cell) == 16 && sizeof(record_row) == 16, "unsupported slot layout");
auk_status r_encode(const cell *v, const dtype *types, int n, uint64_t serial, record_row **out) {
    size_t size = sizeof(record_row) + (size_t)n * sizeof(cell);
    for (int i = 0; i < n; i++)
        if (!v[i].is_null && r_span(types[i])) {
            if (v[i].length > AUK_MAX_TEXT) return AUK_RESOURCE_LIMIT;
            size += v[i].length;
        }
    record_row *r = malloc(size);
    if (!r) return AUK_NO_MEMORY;
    r->size = (uint32_t)size;
    r->serial = serial;
    size_t pos = sizeof(*r) + n * sizeof(cell);
    for (int i = 0; i < n; i++) {
        if (v[i].is_null) r->v[i] = (cell){.is_null = 1};
        else if (!r_span(types[i])) {
            r->v[i] = v[i];
            r->v[i].length = 0;
        } else {
            r->v[i] = (cell){.as.i = (int64_t)pos, .length = v[i].length};
            memcpy((char *)r + pos, v[i].as.text, v[i].length);
            pos += v[i].length;
        }
    }
    r->crc = 0;
    *out = r;
    return AUK_OK;
}
auk_status r_decode(const record_row *r, const dtype *types, int n, cell *v) {
    size_t pos = sizeof(*r) + n * sizeof(cell);
    if (pos > r->size) return AUK_CORRUPT;
    for (int i = 0; i < n; i++) {
        cell x = r->v[i];
        if (x.is_null) {
            if (x.as.i || x.length || x.is_null != 1) return AUK_CORRUPT;
        } else if (r_span(types[i])) {
            if (x.as.i != (int64_t)pos || x.length > r->size - pos) return AUK_CORRUPT;
            pos += x.length;
        } else if (x.length) return AUK_CORRUPT;
        v[i] = r_cell_at(r, i, types[i]);
        if (r_valid_span(types[i], v[i])) return AUK_CORRUPT;
    }
    return pos == r->size ? AUK_OK : AUK_CORRUPT;
}
static auk_status fetch(int fd, uint64_t *offset, void *data, size_t n) {
    if (*offset > INT64_MAX - n) return AUK_CORRUPT;
    TRY(auk_read_at(fd, *offset, data, n));
    *offset += n;
    return AUK_OK;
}
/* Each input run owns a small read window. Adjacent runs may share a
 * file descriptor, so no reader mutates the descriptor position. */
typedef struct read_window {
    size_t start, end;
    uint64_t left;
    uint8_t bytes[8192];
} read_window;
static auk_status read_part(FILE *stream, int fd, uint64_t *offset, read_window *w, void *dst, size_t bytes) {
    if (stream) return fread(dst, 1, bytes, stream) == bytes ? AUK_OK : AUK_CORRUPT;
    if (!w) return fetch(fd, offset, dst, bytes);
    while (bytes) {
        if (w->start == w->end) {
            if (!w->left) return AUK_CORRUPT;
            size_t size = w->left < sizeof(w->bytes) ? (size_t)w->left : sizeof(w->bytes);
            /* Keep the caller's offset at the logical cursor. A bounded
             * window may clone this position without copying the buffer. */
            uint64_t pos = *offset;
            TRY(fetch(fd, &pos, w->bytes, size));
            w->start = 0;
            w->end = size;
            w->left -= size;
        }
        size_t n = w->end - w->start;
        if (n > bytes) n = bytes;
        memcpy(dst, w->bytes + w->start, n);
        dst = (uint8_t *)dst + n;
        w->start += n;
        *offset += n;
        bytes -= n;
    }
    return AUK_OK;
}
static auk_status read_record(FILE *stream, int fd, uint64_t *offset, read_window *w, record_row **out,
                              size_t limit) {
    uint32_t header[2];
    TRY(read_part(stream, fd, offset, w, header, sizeof(header)));
    if (header[0] < sizeof(record_row) || header[0] > sizeof(record_row) + R_WIDTH * (AUK_MAX_TEXT + sizeof(cell)))
        return AUK_CORRUPT;
    if (header[0] > limit) return AUK_RESOURCE_LIMIT;
    record_row *r = malloc(header[0]);
    if (!r) return AUK_NO_MEMORY;
    memcpy(r, header, sizeof(header));
    size_t bytes = r->size - 8;
    uint8_t *body = (uint8_t *)r + 8;
    auk_status rc = read_part(stream, fd, offset, w, body, bytes);
    if (!rc && r->crc != auk_crc32((const uint8_t *)r + 8, r->size - 8)) rc = AUK_CORRUPT;
    if (rc) free(r);
    else *out = r;
    return rc;
}
auk_status r_read(int fd, uint64_t *offset, record_row **out) {
    return read_record(NULL, fd, offset, NULL, out, SIZE_MAX);
}
#ifdef AUK_AGENT
auk_status ag_read_record(int fd, uint64_t *offset, record_row **out, size_t limit, struct read_window **window,
                          uint64_t end) {
    if (*offset > end) return AUK_CORRUPT;
    if (!*window && limit >= sizeof(read_window)) {
        *window = calloc(1, sizeof(read_window));
        if (!*window) return AUK_NO_MEMORY;
        (*window)->left = end - *offset;
    }
    return read_record(NULL, fd, offset, *window, out, limit);
}
#endif
auk_status r_sequential(FILE *f, record_row **out) { return read_record(f, -1, NULL, NULL, out, SIZE_MAX); }
auk_status r_write(FILE *f, record_row *r) {
    r->crc = auk_crc32((const uint8_t *)r + 8, r->size - 8);
    return fwrite(r, 1, r->size, f) == r->size ? AUK_OK : AUK_SPILL_IO;
}
/* All scratch reads and writes use explicit offsets. Keep a private
 * buffer only while building a run. Seal before any reader can see it. */
enum { WRITE_WINDOW = 8192 };
spool *r_temp(void) {
    spool *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->fd = auk_temp_file();
    if (f->fd < 0) {
        free(f);
        return NULL;
    }
    return f;
}
void r_drop(spool *f) {
    if (!f) return;
    close(f->fd);
    free(f->bytes);
    free(f);
}
static auk_status drain(spool *f) {
    if (!f->buffered) return AUK_OK;
    if (auk_write_at(f->fd, f->length - f->buffered, f->bytes, f->buffered)) return AUK_SPILL_IO;
    f->buffered = 0;
    return AUK_OK;
}
auk_status r_seal(spool *f) {
    TRY(drain(f));
    free(f->bytes);
    f->bytes = NULL;
    return AUK_OK;
}
static auk_status append_bytes(spool *f, const void *data, size_t n) {
    if (n > INT64_MAX - f->length) return AUK_RESOURCE_LIMIT;
    if (n > WRITE_WINDOW - f->buffered) TRY(drain(f));
    if (n >= WRITE_WINDOW) {
        if (auk_write_at(f->fd, f->length, data, n)) return AUK_SPILL_IO;
    } else {
        if (!f->bytes) f->bytes = malloc(WRITE_WINDOW);
        if (!f->bytes) return AUK_NO_MEMORY;
        memcpy(f->bytes + f->buffered, data, n);
        f->buffered += n;
    }
    f->length += n;
    return AUK_OK;
}
auk_status r_spool_record(spool *f, record_row *r) {
    r->crc = auk_crc32((const uint8_t *)r + 8, r->size - 8);
    return append_bytes(f, r, r->size);
}
int r_cmp_rows(const row_store *s, const record_row *a, const record_row *b) {
    for (int i = 0; i < s->keys; i++) {
        sort_key k = s->key[i];
        dtype t = s->types[k.index];
        cell x = r_cell_at(a, k.index, t), y = r_cell_at(b, k.index, t);
        if (x.is_null != y.is_null) return x.is_null == k.first ? -1 : 1;
        int cmp = r_compare(x, y, t);
        if (cmp) return k.desc ? -cmp : cmp;
    }
    return 0;
}
static bool less(const row_store *s, const record_row *a, const record_row *b) {
    int cmp = r_cmp_rows(s, a, b);
    if (cmp) return cmp < 0;
    if (s->ties) return r_cmp_rows(s->ties, s->ties->list[a->serial], s->ties->list[b->serial]) < 0;
    return a->serial < b->serial;
}
AUK_HEAP(row_store *, record_row *, less)

/* A second pointer vector is budgeted as the run grows. Fixed-width
 * columns are processed one at a time, least significant sort key first.
 * Each byte pass preserves input order, including the order of exact ties. */
static uint64_t ordered_key(cell v, bool real, bool desc) {
    int64_t raw = real ? encode_double(v.as.real) : v.as.i;
    uint64_t u = (uint64_t)raw ^ (UINT64_C(1) << 63);
    return desc ? ~u : u;
}

static void radix_sort(row_store *s) {
    record_row **rows = s->list, **tmp = rows + s->capacity;
    for (int j = s->keys - 1; j >= 0; j--) {
        sort_key key = s->key[j];
        int col = key.index;
        bool real = r_real(s->types[col]);
        uint64_t min = UINT64_MAX, max = 0;
        size_t missing = 0;
        for (size_t i = 0; i < s->n; i++) {
            cell v = rows[i]->v[col];
            if (v.is_null) {
                missing++;
                continue;
            }
            uint64_t k = ordered_key(v, real, key.desc);
            if (k < min) min = k;
            if (k > max) max = k;
        }
        if (missing == s->n) continue;
        size_t begin = key.first ? missing : 0, end = begin + s->n - missing;
        if (missing) {
            size_t present = begin, absent = key.first ? 0 : end;
            for (size_t i = 0; i < s->n; i++) {
                record_row *r = rows[i];
                if (r->v[col].is_null) tmp[absent++] = r;
                else tmp[present++] = r;
            }
            memcpy(rows, tmp, s->n * sizeof(*rows));
        }
        for (unsigned shift = 0; shift < 64 && (max - min) >> shift; shift += 8) {
            size_t offsets[256] = {0};
            for (size_t i = begin; i < end; i++) {
                uint64_t k = ordered_key(rows[i]->v[col], real, key.desc) - min;
                offsets[(k >> shift) & 255]++;
            }
            size_t start = begin;
            for (unsigned i = 0; i < 256; i++) {
                size_t n = offsets[i];
                offsets[i] = start;
                start += n;
            }
            for (size_t i = begin; i < end; i++) {
                record_row *r = rows[i];
                uint64_t k = ordered_key(r->v[col], real, key.desc) - min;
                tmp[offsets[(k >> shift) & 255]++] = r;
            }
            if (missing) {
                if (key.first) memcpy(tmp, rows, missing * sizeof(*rows));
                else memcpy(tmp + end, rows + end, missing * sizeof(*rows));
            }
            record_row **swap = tmp;
            tmp = rows;
            rows = swap;
        }
    }
    if (rows != s->list) memcpy(s->list, rows, s->n * sizeof(*rows));
}

static size_t slot_bytes(const row_store *s) { return sizeof(record_row *) * (s->radix ? 2 : 1); }

/* Large pointer heaps chase two distant records per level. Merge
 * sequentially when one temporary pointer per row fits. */
static bool merge_memory(row_store *s) {
    workspace *w = s->work;
    if (s->n < 256 || w->spill || s->n > r_available(w) / sizeof(record_row *)) return false;
    size_t bytes = s->n * sizeof(record_row *);
    record_row **temp = malloc(bytes);
    if (!temp) return false;
    r_peak(w, bytes);
    record_row **src = s->list, **dst = temp;
    for (size_t width = 1; width < s->n; width *= 2) {
        for (size_t pos = 0; pos < s->n; pos += width * 2) {
            size_t mid = pos + width < s->n ? pos + width : s->n;
            size_t end = mid + width < s->n ? mid + width : s->n;
            size_t a = pos, b = mid, k = pos;
            while (a < mid && b < end) {
                if (less(s, src[b], src[a])) dst[k++] = src[b++];
                else dst[k++] = src[a++];
            }
            size_t rest = a < mid ? a : b;
            memcpy(dst + k, src + rest, (end - k) * sizeof(*src));
        }
        record_row **swap = src;
        src = dst;
        dst = swap;
    }
    if (src != s->list) memcpy(s->list, src, bytes);
    free(temp);
    return true;
}

/* Low-cardinality sort keys can be ranked once per distinct value.
 * Stable counting passes from the last key preserve original ties. */
enum { RANKS = 512 };
typedef struct {
    cell value;
    size_t count;
    dtype type;
    uint16_t id;
} rank_value;

static int rank_compare(const void *left, const void *right) {
    const rank_value *a = left, *b = right;
    return r_compare(a->value, b->value, a->type);
}
static size_t rank_slot(cell v, dtype type) {
    uint64_t h = (uint64_t)v.as.i;
    if (type.id == AUK_TEXT) {
        h = v.length;
        for (unsigned i = 0; i < v.length; i++) h = (h ^ (unsigned char)v.as.text[i]) * UINT64_C(1099511628211);
    }
    h = (h ^ (h >> 32)) * UINT64_C(0x9e3779b97f4a7c15);
    return (h ^ (h >> 32)) & (2 * RANKS - 1);
}
static bool count_keys(row_store *s) {
    workspace *w = s->work;
    if (s->n < 2048 || s->ties || s->top || w->spill) return false;
    for (size_t i = 1; i < s->n; i++)
        if (s->list[i]->serial <= s->list[i - 1]->serial) return false;
    size_t stride = sizeof(record_row *) + sizeof(uint16_t);
    size_t fixed = RANKS * sizeof(rank_value);
    if (r_available(w) < fixed || s->n > (r_available(w) - fixed) / stride) return false;
    size_t bytes = fixed + s->n * stride;
    rank_value *ranks = malloc(bytes);
    if (!ranks) return false;
    r_peak(w, bytes);
    record_row **tmp = (record_row **)(ranks + RANKS);
    uint16_t *ids = (uint16_t *)(tmp + s->n);
    for (int j = s->keys - 1; j >= 0; j--) {
        sort_key key = s->key[j];
        dtype type = s->types[key.index];
        if (type.id == AUK_HUGEINT || r_wide_decimal(type) || r_real(type)) goto fallback;
        uint16_t slots[2 * RANKS] = {0};
        unsigned count = 0;
        size_t missing = 0;
        for (size_t i = 0; i < s->n; i++) {
            cell v = r_cell_at(s->list[i], key.index, type);
            if (v.is_null) {
                missing++;
                ids[i] = 0;
                continue;
            }
            size_t pos = rank_slot(v, type);
            while (slots[pos]) {
                cell u = ranks[slots[pos] - 1].value;
                if (type.id == AUK_TEXT ? !r_compare(u, v, type) : u.as.i == v.as.i) break;
                pos = (pos + 1) & (2 * RANKS - 1);
            }
            if (!slots[pos]) {
                if (count == RANKS) goto fallback;
                slots[pos] = (uint16_t)(count + 1);
                ranks[count++] = (rank_value){v, 0, type, slots[pos]};
            }
            ids[i] = slots[pos];
            ranks[slots[pos] - 1].count++;
        }
        qsort(ranks, count, sizeof(*ranks), rank_compare);
        size_t offsets[RANKS + 1];
        offsets[0] = key.first ? 0 : s->n - missing;
        size_t at = key.first ? missing : 0;
        for (unsigned i = 0; i < count; i++) {
            const rank_value *r = ranks + (key.desc ? count - 1 - i : i);
            offsets[r->id] = at;
            at += r->count;
        }
        for (size_t i = 0; i < s->n; i++) tmp[offsets[ids[i]]++] = s->list[i];
        memcpy(s->list, tmp, s->n * sizeof(*tmp));
    }
    free(ranks);
    return true;
fallback:
    /* The comparison sort breaks ties by the original record serial,
     * even if some less significant keys have already been processed. */
    free(ranks);
    return false;
}

static void sort(row_store *s) {
    if (!s->keys) return;
    if (s->radix && s->n >= 64) {
        radix_sort(s);
        return;
    }
    if (count_keys(s) || merge_memory(s)) return;
    heap_finish(s, s->list, s->n, false);
}
static void clear(row_store *s) {
    for (size_t i = 0; i < s->n; i++) {
        s->work->used -= s->list[i]->size;
        free(s->list[i]);
    }
    if (s->list) s->work->used -= s->capacity * slot_bytes(s);
    free(s->list);
    s->list = NULL;
    s->n = s->capacity = 0;
}
void r_clean(row_store *s) {
    clear(s);
    if (s->file) r_drop(s->file);
    *s = (row_store){0};
}

typedef struct {
    uint64_t n, bytes;
} run;
auk_status r_flush(row_store *s) {
    if (!s->n) return AUK_OK;
    if (!s->work->spill) return AUK_RESOURCE_LIMIT;
    if (!s->file) s->file = r_temp();
    if (!s->file) return AUK_SPILL_IO;
    sort(s);
    run h = {.n = s->n};
    for (size_t i = 0; i < s->n; i++) h.bytes += s->list[i]->size;
    if (s->keys) TRY(append_bytes(s->file, &h, sizeof(h)));
    for (size_t i = 0; i < s->n; i++) TRY(r_spool_record(s->file, s->list[i]));
    s->work->stats.written += h.bytes + (s->keys ? sizeof(h) : 0);
    s->work->stats.runs++;
    s->runs++;
    clear(s);
    return AUK_OK;
}
/* The root of the bounded heap is the worst surviving row. Equal keys
 * keep the earlier row, including NULL ties and hidden ORDER BY fields. */
bool r_top_candidate(const row_store *s, const cell *v, unsigned keys) {
    if (!s->top || s->n < s->top) return true;
    const record_row *worst = s->list[0];
    for (unsigned i = 0; i < keys; i++) {
        sort_key k = s->key[i];
        dtype t = s->types[k.index];
        cell a = v[k.index], b = r_cell_at(worst, k.index, t);
        if (a.is_null != b.is_null) return a.is_null == k.first;
        int cmp = r_compare(a, b, t);
        if (cmp) return k.desc ? cmp > 0 : cmp < 0;
    }
    if (keys < (unsigned)s->keys) return true; /* A tie on a prefix still needs all remaining sort keys. */
    return s->ties && r_cmp_rows(s->ties, s->ties->list[s->sequence], s->ties->list[worst->serial]) < 0;
}

static auk_status store_record(row_store *s, record_row *r) {
    workspace *w = s->work;
    if (!s->n) {
        s->radix = s->keys && w->spill && w->max >= 16384;
        for (int k = 0; s->radix && k < s->keys; k++)
            if (r_span(s->types[s->key[k].index])) s->radix = false;
    }
    size_t growth = s->capacity == s->n ? (s->n ? s->n : 1) : 0;
    if (r->size > r_available(w) || growth > (r_available(w) - r->size) / slot_bytes(s)) {
        auk_status rc = r_flush(s);
        if (rc || r->size + sizeof(*s->list) > r_available(w)) {
            free(r);
            return rc ? rc : AUK_RESOURCE_LIMIT;
        }
        if (r->size + slot_bytes(s) > r_available(w)) s->radix = false;
        growth = 1;
    }
    if (growth) {
        size_t n = s->capacity + growth;
        record_row **p = realloc(s->list, n * slot_bytes(s));
        if (!p) {
            free(r);
            return AUK_NO_MEMORY;
        }
        s->capacity = n;
        s->list = p;
        w->used += growth * slot_bytes(s);
    }
    r_charge(w, r->size);
    s->list[s->n++] = r;
    s->count++;
    if (s->top && s->n == s->top) {
        heap_build(s, s->list, s->n);
        s->sequence = s->count;
    }
    return AUK_OK;
}
auk_status r_store_add(row_store *s, const cell *v) {
    AG_CHECK(AG_WORK, NULL);
    workspace *w = s->work;
    if (s->count == UINT64_MAX) return AUK_OVERFLOW;
    record_row *r = NULL;
    if (s->top && s->n == s->top) {
        if (s->sequence == UINT64_MAX) return AUK_OVERFLOW;
        if (!r_top_candidate(s, v, (unsigned)s->keys)) {
            s->sequence++;
            return AUK_OK;
        }
        TRY(r_encode(v, s->types, s->width, s->sequence++, &r));
        record_row *old = s->list[0];
        if (r->size > r_available(w) + old->size) {
            free(r);
            return AUK_RESOURCE_LIMIT;
        }
        w->used = w->used - old->size + r->size;
        r_peak(w, 0);
        free(old);
        s->list[0] = r;
        heap_sift(s, s->list, s->n, 0);
        return AUK_OK;
    }
    TRY(r_encode(v, s->types, s->width, s->count, &r));
    return store_record(s, r);
}

auk_status r_store_copy(row_store *s, const record_row *row) {
    record_row *copy = malloc(row->size);
    if (!copy) return AUK_NO_MEMORY;
    memcpy(copy, row, row->size);
    copy->serial = s->count;
    return store_record(s, copy);
}

typedef struct {
    run h;
    uint64_t pos;
    record_row *head;
    read_window window;
} side;
static auk_status take(int fd, side *p) {
    free(p->head);
    p->head = NULL;
    if (!p->h.n) return AUK_OK;
    p->h.n--;
    return read_record(NULL, fd, &p->pos, &p->window, &p->head, SIZE_MAX);
}
enum { FAN_IN = 8 };

static void sink_head(row_store *s, side **heap, size_t n, size_t i) {
    side *item = heap[i];
    while (i < n / 2) {
        size_t j = i * 2 + 1;
        if (j + 1 < n && less(s, heap[j + 1]->head, heap[j]->head)) j++;
        if (!less(s, heap[j]->head, item->head)) break;
        heap[i] = heap[j];
        i = j;
    }
    heap[i] = item;
}

/* One buffered reader per run. Reuse the already verified record checksum
 * when copying an unchanged row. An output pass never edits its inputs. */
static auk_status merge_group(row_store *s, spool *out, uint64_t *offset, size_t count, side *inputs) {
    int fd = s->file->fd;
    side *heap[FAN_IN];
    run combined = {0};
    for (size_t i = 0; i < count; i++) {
        side *p = inputs + i;
        TRY(fetch(fd, offset, &p->h, sizeof(run)));
        if (!p->h.n || p->h.n > p->h.bytes / sizeof(record_row) || *offset > s->file->length ||
            p->h.bytes > s->file->length - *offset)
            return AUK_CORRUPT;
        p->pos = *offset;
        *offset += p->h.bytes;
        p->window = (read_window){.left = p->h.bytes};
        combined.n += p->h.n;
        combined.bytes += p->h.bytes;
    }
    TRY(append_bytes(out, &combined, sizeof(run)));
    size_t n = count;
    for (size_t i = 0; i < n; i++) {
        heap[i] = inputs + i;
        TRY(take(fd, heap[i]));
    }
    for (size_t i = n / 2; i; i--) sink_head(s, heap, n, i - 1);
    while (n) {
        side *p = heap[0];
        TRY(append_bytes(out, p->head, p->head->size));
        TRY(take(fd, p));
        if (!p->head) {
            if (p->window.left || p->window.start != p->window.end) return AUK_CORRUPT;
            heap[0] = heap[--n];
        }
        if (n) sink_head(s, heap, n, 0);
    }
    s->work->stats.written += sizeof(run) + combined.bytes;
    return AUK_OK;
}

static auk_status merge_pass(row_store *s, spool *out) {
    uint64_t pos = 0;
    size_t width = s->runs < FAN_IN ? (size_t)s->runs : FAN_IN;
    side *inputs = calloc(width, sizeof(side));
    if (!inputs) return AUK_NO_MEMORY;
    auk_status rc = AUK_OK;
    for (uint64_t k = 0; k < s->runs && !rc; k += width) {
        size_t n = s->runs - k < width ? (size_t)(s->runs - k) : width;
        rc = merge_group(s, out, &pos, n, inputs);
    }
    for (size_t i = 0; i < width; i++) free(inputs[i].head);
    free(inputs);
    if (!rc && pos != s->file->length) rc = AUK_CORRUPT;
    return rc ? rc : r_seal(out);
}
auk_status r_finish(row_store *s) {
    if (!s->file) {
        sort(s);
        s->ties = NULL;
        return AUK_OK;
    }
    TRY(r_flush(s));
    TRY(r_seal(s->file));
    while (s->keys && s->runs > 1) {
        spool *out = r_temp();
        if (!out) return AUK_SPILL_IO;
        auk_status rc = merge_pass(s, out);
        if (rc) {
            r_drop(out);
            return rc;
        }
        r_drop(s->file);
        s->file = out;
        s->runs = (s->runs + FAN_IN - 1) / FAN_IN;
    }
    return AUK_OK;
}
void r_end_iter(row_iter *it) {
    free(it->window);
    free(it->owned);
    it->window = NULL;
    it->owned = NULL;
}
auk_status r_next(row_iter *it, const cell **out) {
    AG_CHECK(AG_POLL, NULL);
    const row_store *s = it->store;
    *out = NULL;
    while (it->position < s->count && it->emitted < s->limit) {
        record_row *old = it->owned, *next = NULL;
        if (s->file) {
            if (!it->position && s->keys) it->offset = sizeof(run);
            if (!it->window) {
                if (it->offset > s->file->length) return AUK_CORRUPT;
                it->window = calloc(1, sizeof(*it->window));
                if (!it->window) return AUK_NO_MEMORY;
                it->window->left = s->file->length - it->offset;
            }
            TRY(read_record(NULL, s->file->fd, &it->offset, it->window, &next, SIZE_MAX));
            it->owned = next;
        } else {
            old = it->position ? s->list[it->position - 1] : NULL;
            next = s->list[it->position];
        }
        it->position++;
        bool skip = s->distinct && old && !r_cmp_rows(s, old, next);
        if (s->file) free(old);
        if (skip) continue;
        if (it->skipped < s->skip) {
            ++it->skipped;
            continue;
        }
        TRY(r_decode(next, s->types, s->width, it->row));
        *out = it->row;
        it->emitted++;
        break;
    }
    return AUK_OK;
}
