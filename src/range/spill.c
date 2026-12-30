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
    return !auk_read_at(f->fd, pos, dest, n);
}

static auk_status write_bytes(auk_cursor *c, spill_file *f, uint64_t pos, const void *source, size_t n) {
    if (pos > INT64_MAX || n > INT64_MAX - pos || n > UINT64_MAX - c->written) return AUK_RESOURCE_LIMIT;
    if (f->fd < 0) f->fd = auk_temp_file();
    if (f->fd < 0) return AUK_SPILL_IO;
    if (auk_write_at(f->fd, pos, source, n)) return AUK_SPILL_IO;
    pos += n;
    c->written += n;
    if (pos > f->length) f->length = pos;
    return AUK_OK;
}

auk_cursor *auk_cursor_create(void) {
    auk_cursor *c = calloc(1, sizeof(*c));
    if (c) c->file.fd = -1;
    return c;
}

void auk_cursor_close(auk_cursor *c) {
    if (!c) return;
    if (c->file.fd >= 0) close(c->file.fd);
    auk_free_texts(c->read_texts);
    auk_rows_destroy(&c->result);
    free(c);
}

auk_cursor_info auk_cursor_metadata(const auk_cursor *c) {
    if (!c) return (auk_cursor_info){0};
    const auk_rows *r = &c->result;
    auk_cursor_info info = {r->row_count,    r->column_count, r->blocks_total, r->blocks_skipped, r->rows_scanned,
                             r->rows_matched, c->initial_runs, c->written,      c->join_bytes,     {0}};
    memcpy(info.types, r->types, sizeof(info.types));
    return info;
}

/* Projection output uses a row of lengths followed by inline text. No
 * source strings have to stay resident between spilled batches. */
static auk_status read_variable(auk_cursor *c, auk_row *rows, size_t *n) {
    auk_free_texts(c->read_texts);
    c->read_texts = NULL;
    uint64_t pos = c->offset;
    size_t got = 0;
    while (got < *n && auk_text_bytes(c->read_texts) < AUK_MAX_TEXT) {
        auk_row *row = rows + got;
        if (!read_bytes(&c->file, pos, row, sizeof(*row))) return AUK_SPILL_IO;
        pos += sizeof(*row);
        for (size_t j = 0; j < c->result.column_count; ++j) {
            if (c->result.types[j] != AUK_TEXT || (row->nulls & (1u << j))) continue;
            if ((uint64_t)row->values[j] > AUK_MAX_TEXT) return AUK_SPILL_IO;
            size_t len = (size_t)row->values[j];
            char *text = malloc(len + 1);
            if (!text) return AUK_NO_MEMORY;
            auk_status rc = read_bytes(&c->file, pos, text, len)
                                 ? auk_save_text(&c->read_texts, text, len, SIZE_MAX, &row->values[j])
                                 : AUK_SPILL_IO;
            free(text);
            if (rc != AUK_OK) return rc;
            pos += len;
        }
        ++got;
    }
    *n = got;
    c->offset = pos;
    return AUK_OK;
}

auk_status auk_cursor_read(auk_cursor *c, auk_row *rows, size_t capacity, size_t *count) {
    if (!count) return AUK_INVALID;
    *count = 0;
    if (!c || !capacity || !rows || capacity > SIZE_MAX / sizeof(*rows)) return AUK_INVALID;
    size_t n = c->result.row_count - c->position;
    if (n > capacity) n = capacity;
    if (!n) return AUK_OK;
    if (c->variable) {
        TRY(read_variable(c, rows, &n));
    } else if (c->file.fd >= 0) {
        if (!read_bytes(&c->file, c->position * sizeof(*rows), rows, n * sizeof(*rows))) return AUK_SPILL_IO;
    } else {
        memcpy(rows, c->result.rows + c->position, n * sizeof(*rows));
    }
    c->position += n;
    *count = n;
    return AUK_OK;
}

static auk_status append_run(auk_cursor *c, const void *data, size_t n, size_t width, bool sorted) {
    if (!n) return AUK_OK;
    if (n > SIZE_MAX / width) return AUK_RESOURCE_LIMIT;
    spill_file *f = &c->file;
    if (sorted) {
        TRY(write_bytes(c, f, f->length, &n, sizeof(n)));
        ++f->runs;
    }
    ++c->initial_runs;
    return write_bytes(c, f, f->length, data, n * width);
}

auk_status auk_spill_rows(auk_cursor *c, const auk_row *rows, size_t n, bool sorted) {
    if (!sorted) {
        for (size_t j = 0; j < c->result.column_count; ++j)
            if (c->result.types[j] == AUK_TEXT) c->variable = true;
    }
    if (!c->variable) return append_run(c, rows, n, sizeof(*rows), sorted);
    spill_file *f = &c->file;
    if (n > SIZE_MAX - c->position) return AUK_RESOURCE_LIMIT;
    for (size_t i = 0; i < n; ++i) {
        auk_row header = rows[i];
        for (size_t j = 0; j < c->result.column_count; ++j) {
            if (c->result.types[j] == AUK_TEXT && !(header.nulls & (1u << j)))
                header.values[j] = (int64_t)strlen(slot_text(rows[i].values[j]));
        }
        auk_status rc = write_bytes(c, f, f->length, &header, sizeof(header));
        if (rc != AUK_OK) return rc;
        for (size_t j = 0; j < c->result.column_count; ++j) {
            if (c->result.types[j] != AUK_TEXT || (header.nulls & (1u << j))) continue;
            rc = write_bytes(c, f, f->length, slot_text(rows[i].values[j]), (size_t)header.values[j]);
            if (rc != AUK_OK) return rc;
        }
    }
    c->position += n;
    ++c->initial_runs;
    return AUK_OK;
}

static int group_order(const auk_statement *s, const auk_group *a, const auk_group *b) {
    if (a->key_null != b->key_null) return a->key_null == s->nulls_first ? -1 : 1;
    if (a->key_null || a->key == b->key) return 0;
    int cmp = slot_order(a->key, b->key, s->types[0] == AUK_TEXT);
    return s->descending ? -cmp : cmp;
}

#define GROUP_BEFORE(s, a, b) (group_order(s, &(a), &(b)) < 0)
AUK_HEAP(const auk_statement *, auk_group, GROUP_BEFORE)
#undef GROUP_BEFORE

auk_status auk_spill_groups(auk_cursor *c, const auk_statement *s, auk_group *slots, size_t n) {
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
    auk_group group;
    auk_row row;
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

static void combine(auk_total *a, const auk_total *b, unsigned mask) {
    /* Runs represent disjoint subsets of the checked input cardinality. */
    if (b->nonnull) {
        bool text = (mask & AUK_TEXT_EXTREMA) != 0;
        if (!a->nonnull || slot_order(b->min, a->min, text) < 0) a->min = b->min;
        if (!a->nonnull || slot_order(b->max, a->max, text) > 0) a->max = b->max;
    }
    if (mask & AUK_FLOATING_SUM) a->real_sum += b->real_sum;
    else a->sum += b->sum;
    a->nonnull += b->nonnull;
    a->count += b->count;
}

static auk_status pair(auk_cursor *c, const auk_statement *s, int64_t threshold, size_t limit, spill_file *dst,
                        uint64_t *offset, bool two, bool final) {
    bool grouped = s->kind == GROUPED;
    const size_t width = grouped ? sizeof(auk_group) : sizeof(auk_row);
    const size_t out_width = final ? sizeof(auk_row) : width;
    reader left, right;
    if (!begin_run(&c->file, offset, width, &left) || (two && !begin_run(&c->file, offset, width, &right)))
        return AUK_SPILL_IO;
    uint64_t header = dst->length;
    size_t count = 0;
    if (!final) { TRY(write_bytes(c, dst, header, &count, sizeof(count))); }
    uint8_t buffer[BUFFER];
    size_t used = 0;
    record a, b;
    bool have_a = false, have_b = false;
    while (grouped || count < limit) {
        if (!have_a && left.remaining) {
            if (!next_record(&c->file, &left, width, &a)) return AUK_SPILL_IO;
            have_a = true;
        }
        if (two && !have_b && right.remaining) {
            if (!next_record(&c->file, &right, width, &b)) return AUK_SPILL_IO;
            have_b = true;
        }
        if (!have_a && !have_b) break;
        int order = !have_a   ? 1
                    : !have_b ? -1
                    : grouped ? group_order(s, &a.group, &b.group)
                              : auk_compare_rows(s, &a.row, &b.row);
        if (!order && grouped) {
            combine(&a.group.total, &b.group.total, s->aggregate_mask);
            have_b = false;
        }
        record *selected = order <= 0 ? &a : &b;
        if (order <= 0) have_a = false;
        else have_b = false;
        auk_row row = {0};
        const void *data = selected;
        if (grouped && final) {
            bool keep;
            TRY(auk_group_output(s, &selected->group, threshold, &row, &keep));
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
        return AUK_OK;
    }
    ++dst->runs;
    return write_bytes(c, dst, header, &count, sizeof(count));
}

auk_status auk_merge_runs(auk_cursor *c, const auk_statement *s, int64_t threshold, size_t limit) {
    if (!c->file.runs) {
        c->result.row_count = c->variable ? c->position : (size_t)(c->file.length / sizeof(auk_row));
        c->position = 0;
        return AUK_OK;
    }
    while (c->file.runs) {
        spill_file next = {.fd = -1};
        uint64_t offset = 0;
        for (size_t i = 0; i < c->file.runs; i += 2) {
            auk_status rc = pair(c, s, threshold, limit, &next, &offset, i + 1 < c->file.runs, c->file.runs <= 2);
            if (rc != AUK_OK) {
                if (next.fd >= 0) close(next.fd);
                return rc;
            }
        }
        close(c->file.fd);
        c->file = next;
    }
    return AUK_OK;
}
