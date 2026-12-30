#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include "spill.h"
#include "heap.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool read_bytes(const spill_file *f, uint64_t pos, void *dest, size_t n) {
    if (pos > f->length || n > f->length - pos) return false;
    return !teal_read_at(f->fd, pos, dest, n);
}

static teal_status write_bytes(teal_cursor *c, spill_file *f, uint64_t pos, const void *source, size_t n) {
    if (pos > INT64_MAX || n > INT64_MAX - pos || n > UINT64_MAX - c->written) return TEAL_RESOURCE_LIMIT;
    if (f->fd < 0) f->fd = teal_temp_file();
    if (f->fd < 0) return TEAL_SPILL_IO;
    if (teal_write_at(f->fd, pos, source, n)) return TEAL_SPILL_IO;
    pos += n;
    c->written += n;
    if (pos > f->length) f->length = pos;
    return TEAL_OK;
}

teal_cursor *teal_cursor_create(void) {
    teal_cursor *c = calloc(1, sizeof(*c));
    if (c) c->file.fd = -1;
    return c;
}

void teal_cursor_close(teal_cursor *c) {
    if (!c) return;
    if (c->file.fd >= 0) close(c->file.fd);
    teal_free_texts(c->read_texts);
    teal_rows_destroy(&c->result);
    free(c);
}

teal_cursor_info teal_cursor_metadata(const teal_cursor *c) {
    if (!c) return (teal_cursor_info){0};
    const teal_rows *r = &c->result;
    teal_cursor_info info = {r->row_count,    r->column_count, r->blocks_total, r->blocks_skipped, r->rows_scanned,
                             r->rows_matched, c->initial_runs, c->written,      c->join_bytes,     {0}};
    memcpy(info.types, r->types, sizeof(info.types));
    return info;
}

/* Projection output uses a row of lengths followed by inline text. No
 * source strings have to stay resident between spilled batches. */
static teal_status read_variable(teal_cursor *c, teal_row *rows, size_t *n) {
    teal_free_texts(c->read_texts);
    c->read_texts = NULL;
    uint64_t pos = c->offset;
    size_t got = 0;
    while (got < *n && teal_text_bytes(c->read_texts) < TEAL_MAX_TEXT) {
        teal_row *row = rows + got;
        if (!read_bytes(&c->file, pos, row, sizeof(*row))) return TEAL_SPILL_IO;
        pos += sizeof(*row);
        for (size_t j = 0; j < c->result.column_count; ++j) {
            if (c->result.types[j] != TEAL_TEXT || (row->nulls & (1u << j))) continue;
            if ((uint64_t)row->values[j] > TEAL_MAX_TEXT) return TEAL_SPILL_IO;
            size_t len = (size_t)row->values[j];
            char *text = malloc(len + 1);
            if (!text) return TEAL_NO_MEMORY;
            teal_status rc = read_bytes(&c->file, pos, text, len)
                                 ? teal_save_text(&c->read_texts, text, len, SIZE_MAX, &row->values[j])
                                 : TEAL_SPILL_IO;
            free(text);
            if (rc != TEAL_OK) return rc;
            pos += len;
        }
        ++got;
    }
    *n = got;
    c->offset = pos;
    return TEAL_OK;
}

teal_status teal_cursor_read(teal_cursor *c, teal_row *rows, size_t capacity, size_t *count) {
    if (!count) return TEAL_INVALID;
    *count = 0;
    if (!c || !capacity || !rows || capacity > SIZE_MAX / sizeof(*rows)) return TEAL_INVALID;
    size_t n = c->result.row_count - c->position;
    if (n > capacity) n = capacity;
    if (!n) return TEAL_OK;
    if (c->variable) {
        TRY(read_variable(c, rows, &n));
    } else if (c->file.fd >= 0) {
        if (!read_bytes(&c->file, c->position * sizeof(*rows), rows, n * sizeof(*rows))) return TEAL_SPILL_IO;
    } else {
        memcpy(rows, c->result.rows + c->position, n * sizeof(*rows));
    }
    c->position += n;
    *count = n;
    return TEAL_OK;
}

static teal_status append_run(teal_cursor *c, const void *data, size_t n, size_t width, bool sorted) {
    if (!n) return TEAL_OK;
    if (n > SIZE_MAX / width) return TEAL_RESOURCE_LIMIT;
    spill_file *f = &c->file;
    if (sorted) {
        TRY(write_bytes(c, f, f->length, &n, sizeof(n)));
        ++f->runs;
    }
    ++c->initial_runs;
    return write_bytes(c, f, f->length, data, n * width);
}

teal_status teal_spill_rows(teal_cursor *c, const teal_row *rows, size_t n, bool sorted) {
    if (!sorted) {
        for (size_t j = 0; j < c->result.column_count; ++j)
            if (c->result.types[j] == TEAL_TEXT) c->variable = true;
    }
    if (!c->variable) return append_run(c, rows, n, sizeof(*rows), sorted);
    spill_file *f = &c->file;
    if (n > SIZE_MAX - c->position) return TEAL_RESOURCE_LIMIT;
    for (size_t i = 0; i < n; ++i) {
        teal_row header = rows[i];
        for (size_t j = 0; j < c->result.column_count; ++j) {
            if (c->result.types[j] == TEAL_TEXT && !(header.nulls & (1u << j)))
                header.values[j] = (int64_t)strlen(slot_text(rows[i].values[j]));
        }
        teal_status rc = write_bytes(c, f, f->length, &header, sizeof(header));
        if (rc != TEAL_OK) return rc;
        for (size_t j = 0; j < c->result.column_count; ++j) {
            if (c->result.types[j] != TEAL_TEXT || (header.nulls & (1u << j))) continue;
            rc = write_bytes(c, f, f->length, slot_text(rows[i].values[j]), (size_t)header.values[j]);
            if (rc != TEAL_OK) return rc;
        }
    }
    c->position += n;
    ++c->initial_runs;
    return TEAL_OK;
}

static int group_order(const teal_statement *s, const teal_group *a, const teal_group *b) {
    if (a->key_null != b->key_null) return a->key_null == s->nulls_first ? -1 : 1;
    if (a->key_null || a->key == b->key) return 0;
    int cmp = slot_order(a->key, b->key, s->types[0] == TEAL_TEXT);
    return s->descending ? -cmp : cmp;
}

#define GROUP_BEFORE(s, a, b) (group_order(s, &(a), &(b)) < 0)
TEAL_HEAP(const teal_statement *, teal_group, GROUP_BEFORE)
#undef GROUP_BEFORE

teal_status teal_spill_groups(teal_cursor *c, const teal_statement *s, teal_group *slots, size_t n) {
    heap_finish(s, slots, n, false);
    return append_run(c, slots, n, sizeof(*slots), true);
}

/* Pairwise external merge. Two files, two input buffers and one output
 * buffer suffice regardless of the number of sorted runs. */
enum { BUFFER = 4096 };
typedef struct {
    uint64_t next;
    size_t remaining;
    size_t pos, length;
    uint8_t bytes[BUFFER];
} reader;

typedef union {
    teal_group group;
    teal_row row;
} record;

static bool begin_run(const spill_file *src, uint64_t *offset, size_t width, reader *r) {
    size_t n;
    if (!read_bytes(src, *offset, &n, sizeof(n))) return false;
    *offset += sizeof(n);
    if (!n || n > (src->length - *offset) / width) return false;
    r->next = *offset;
    r->remaining = n;
    r->pos = r->length = 0;
    *offset += n * width;
    return true;
}

static bool next_record(const spill_file *src, reader *r, size_t width, record *v) {
    if (r->pos == r->length) {
        size_t n = BUFFER / width;
        if (n > r->remaining) n = r->remaining;
        r->pos = 0;
        r->length = n * width;
        if (!read_bytes(src, r->next, r->bytes, r->length)) return false;
        r->next += r->length;
    }
    memcpy(v, r->bytes + r->pos, width);
    r->pos += width;
    --r->remaining;
    return true;
}

static void combine(teal_total *a, const teal_total *b, unsigned mask) {
    /* Runs represent disjoint subsets of the checked input cardinality. */
    if (b->nonnull) {
        bool text = (mask & TEAL_TEXT_EXTREMA) != 0;
        if (!a->nonnull || slot_order(b->min, a->min, text) < 0) a->min = b->min;
        if (!a->nonnull || slot_order(b->max, a->max, text) > 0) a->max = b->max;
    }
    if (mask & TEAL_FLOATING_SUM) a->real_sum += b->real_sum;
    else a->sum += b->sum;
    a->nonnull += b->nonnull;
    a->count += b->count;
}

static teal_status pair(teal_cursor *c, const teal_statement *s, int64_t threshold, size_t limit, spill_file *dst,
                        uint64_t *offset, bool two, bool final) {
    bool grouped = s->kind == GROUPED;
    const size_t width = grouped ? sizeof(teal_group) : sizeof(teal_row);
    const size_t out_width = final ? sizeof(teal_row) : width;
    reader left, right;
    if (!begin_run(&c->file, offset, width, &left) || (two && !begin_run(&c->file, offset, width, &right)))
        return TEAL_SPILL_IO;
    uint64_t header = dst->length;
    size_t count = 0;
    if (!final) { TRY(write_bytes(c, dst, header, &count, sizeof(count))); }
    uint8_t buffer[BUFFER];
    size_t used = 0;
    record a, b;
    bool have_a = false, have_b = false;
    while (grouped || count < limit) {
        if (!have_a && left.remaining) {
            if (!next_record(&c->file, &left, width, &a)) return TEAL_SPILL_IO;
            have_a = true;
        }
        if (two && !have_b && right.remaining) {
            if (!next_record(&c->file, &right, width, &b)) return TEAL_SPILL_IO;
            have_b = true;
        }
        if (!have_a && !have_b) break;
        int order = !have_a   ? 1
                    : !have_b ? -1
                    : grouped ? group_order(s, &a.group, &b.group)
                              : teal_compare_rows(s, &a.row, &b.row);
        if (!order && grouped) {
            combine(&a.group.total, &b.group.total, s->aggregate_mask);
            have_b = false;
        }
        record *selected = order <= 0 ? &a : &b;
        if (order <= 0) have_a = false;
        else have_b = false;
        teal_row row = {0};
        const void *data = selected;
        if (grouped && final) {
            bool keep;
            TRY(teal_group_output(s, &selected->group, threshold, &row, &keep));
            if (!keep) continue;
            data = &row;
        }
        if (used + out_width > BUFFER) {
            TRY(write_bytes(c, dst, dst->length, buffer, used));
            used = 0;
        }
        memcpy(buffer + used, data, out_width);
        used += out_width;
        ++count;
    }
    if (used) { TRY(write_bytes(c, dst, dst->length, buffer, used)); }
    if (final) {
        c->result.row_count = count;
        return TEAL_OK;
    }
    ++dst->runs;
    return write_bytes(c, dst, header, &count, sizeof(count));
}

teal_status teal_merge_runs(teal_cursor *c, const teal_statement *s, int64_t threshold, size_t limit) {
    if (!c->file.runs) {
        c->result.row_count = c->variable ? c->position : (size_t)(c->file.length / sizeof(teal_row));
        c->position = 0;
        return TEAL_OK;
    }
    while (c->file.runs) {
        spill_file next = {.fd = -1};
        uint64_t offset = 0;
        for (size_t i = 0; i < c->file.runs; i += 2) {
            teal_status rc = pair(c, s, threshold, limit, &next, &offset, i + 1 < c->file.runs, c->file.runs <= 2);
            if (rc != TEAL_OK) {
                if (next.fd >= 0) close(next.fd);
                return rc;
            }
        }
        close(c->file.fd);
        c->file = next;
    }
    return TEAL_OK;
}
