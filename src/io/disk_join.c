#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include "disk_join.h"
#include "spill.h"

#include <stdlib.h>
#include <unistd.h>

/* The private file contains fixed-size records followed by a sparse array
 * of one-based chain heads. Variable-size strings live in a second file.
 * Only a bounded batch of records and one probe value are needed in RAM. */
typedef struct {
    int64_t key, value;
    uint64_t next;
    uint32_t length;
    bool missing;
} disk_record;

struct teal_disk_lookup {
    teal_table table;
    uint64_t count, buckets, text_bytes;
    int fd, text_fd;
};

teal_status teal_disk_begin(teal_type type, teal_disk_lookup **out) {
    teal_disk_lookup *d = calloc(1, sizeof(*d));
    if (!d) return TEAL_NO_MEMORY;
    d->fd = teal_temp_file();
    d->text_fd = -1;
    if (d->fd < 0) {
        free(d);
        return TEAL_SPILL_IO;
    }
    d->table.disk = d;
    d->table.amount_type = type;
    *out = d;
    return TEAL_OK;
}

void teal_disk_lookup_destroy(teal_disk_lookup *d) {
    if (!d) return;
    close(d->fd);
    if (d->text_fd >= 0) close(d->text_fd);
    free(d);
}

const teal_table *teal_disk_lookup_table(const teal_disk_lookup *d) { return d ? &d->table : NULL; }

uint64_t teal_disk_lookup_bytes(const teal_disk_lookup *d) {
    return d ? d->count * sizeof(disk_record) + d->buckets * sizeof(uint64_t) + d->text_bytes : 0;
}

enum { RECORDS = 128 };

teal_status teal_disk_add(void *lookup, teal_column ids, teal_column values, size_t rows) {
    teal_disk_lookup *d = lookup;
    disk_record batch[RECORDS];
    size_t used = 0;
    if (rows > SIZE_MAX - d->table.rows) return TEAL_RESOURCE_LIMIT;
    d->table.rows += rows;
    for (size_t i = 0; i < rows; ++i) {
        if (!valid_at(ids, i)) continue;
        disk_record *r = &batch[used++];
        *r = (disk_record){.key = ids.values[i], .missing = !valid_at(values, i)};
        if (!r->missing && d->table.amount_type == TEAL_TEXT) {
            const char *text = slot_text(values.values[i]);
            size_t length = strlen(text);
            if (d->text_fd < 0) d->text_fd = teal_temp_file();
            if (d->text_fd < 0 || teal_write_at(d->text_fd, d->text_bytes, text, length)) return TEAL_SPILL_IO;
            r->value = (int64_t)d->text_bytes;
            r->length = (uint32_t)length;
            d->text_bytes += length;
        } else if (!r->missing) r->value = values.values[i];
        if (used == RECORDS) {
            if (teal_write_at(d->fd, d->count * sizeof(*r), batch, sizeof(batch))) return TEAL_SPILL_IO;
            d->count += used;
            used = 0;
        }
    }
    if (used && teal_write_at(d->fd, d->count * sizeof(*batch), batch, used * sizeof(*batch)))
        return TEAL_SPILL_IO;
    d->count += used;
    return TEAL_OK;
}

static uint64_t head_offset(const teal_disk_lookup *d, int64_t key) {
    size_t bucket = teal_bucket(key, d->buckets - 1);
    return d->count * sizeof(disk_record) + bucket * sizeof(uint64_t);
}

teal_status teal_disk_finish(teal_disk_lookup *d) {
    if (!d->count) return TEAL_OK;
    d->buckets = 1;
    while (d->buckets < d->count) d->buckets *= 2;
    uint64_t end = d->count * sizeof(disk_record) + d->buckets * sizeof(uint64_t);
    if (end > INT64_MAX) return TEAL_RESOURCE_LIMIT;
    if (ftruncate(d->fd, (off_t)end)) return TEAL_SPILL_IO;

    /* Buffer a contiguous slice of heads. Up to eight sequential passes
     * avoid a positioned read and write per record. Cap both workspace and
     * pass count. Very large indexes retain the constant-space algorithm. */
    enum { WINDOW = 16384 };
    size_t window = d->buckets < WINDOW ? (size_t)d->buckets : WINDOW;
    uint64_t *heads = d->buckets <= WINDOW * 8u ? calloc(window, sizeof(*heads)) : NULL;
    disk_record batch[RECORDS];
    uint64_t base = d->count * sizeof(*batch);
    for (uint64_t first = 0; first < d->buckets; first += window) {
        if (heads) memset(heads, 0, window * sizeof(*heads));
        for (uint64_t last = d->count; last;) {
            size_t n = last < RECORDS ? (size_t)last : RECORDS;
            uint64_t pos = (last - n) * sizeof(*batch);
            if (teal_read_at(d->fd, pos, batch, n * sizeof(*batch))) goto io_error;
            bool dirty = false;
            for (size_t i = n; i; --i) {
                disk_record *r = &batch[i - 1];
                uint64_t head = head_offset(d, r->key), row = last - n + i;
                if (heads) {
                    uint64_t slot = (head - base) / sizeof(*heads) - first;
                    if (slot >= window) continue;
                    r->next = heads[slot];
                    heads[slot] = row;
                } else if (teal_read_at(d->fd, head, &r->next, sizeof(r->next)) ||
                           teal_write_at(d->fd, head, &row, sizeof(row)))
                    goto io_error;
                dirty |= r->next != 0;
            }
            if (dirty && teal_write_at(d->fd, pos, batch, n * sizeof(*batch))) goto io_error;
            last -= n;
        }
        if (!heads) break;
        if (teal_write_at(d->fd, base + first * sizeof(*heads), heads, window * sizeof(*heads))) goto io_error;
    }
    free(heads);
    return TEAL_OK;
io_error:
    free(heads);
    return TEAL_SPILL_IO;
}

teal_status teal_disk_from_table(const teal_table *t, teal_disk_lookup **out) {
    teal_status rc = teal_disk_begin(t->amount_type, out);
    if (rc != TEAL_OK) return rc;
    if (!t->chunks) rc = teal_disk_add(*out, t->keys, t->amounts, t->rows);
    else
        for (size_t i = 0; i < t->blocks && rc == TEAL_OK; ++i) {
            teal_view v = view_block(t, i);
            rc = teal_disk_add(*out, v.keys, v.amounts, v.end);
        }
    if (rc == TEAL_OK) rc = teal_disk_finish(*out);
    return rc;
}

teal_status teal_disk_match(const teal_disk_lookup *d, teal_disk_probe *p, int64_t key, bool first, bool *found,
                            int64_t *value, bool *missing) {
    *found = false;
    *missing = true;
    *value = 0;
    if (!d->count) return TEAL_OK;
    if (first && teal_read_at(d->fd, head_offset(d, key), &p->next, sizeof(p->next))) return TEAL_SPILL_IO;
    while (p->next) {
        uint64_t row = p->next;
        disk_record r;
        if (row > d->count || teal_read_at(d->fd, (row - 1) * sizeof(r), &r, sizeof(r)) ||
            (r.next && r.next <= row))
            return TEAL_SPILL_IO;
        p->next = r.next;
        if (r.key != key) continue;
        *found = true;
        *missing = r.missing;
        if (r.missing) return TEAL_OK;
        if (d->table.amount_type != TEAL_TEXT) {
            *value = r.value;
            return TEAL_OK;
        }
        if (r.length > TEAL_MAX_TEXT || (uint64_t)r.value > d->text_bytes ||
            r.length > d->text_bytes - (uint64_t)r.value)
            return TEAL_SPILL_IO;
        TRY(teal_reserve_bytes(&p->text, &p->capacity, (size_t)r.length + 1));
        if (teal_read_at(d->text_fd, (uint64_t)r.value, p->text, r.length)) return TEAL_SPILL_IO;
        p->text[r.length] = 0;
        *value = (int64_t)(intptr_t)p->text;
        return TEAL_OK;
    }
    return TEAL_OK;
}
