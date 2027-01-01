#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include "duckfile/reader.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>

/* DuckDB's ordinary, unencrypted checkpoint has three 4 KiB headers.
 * Both database headers must be intact. Only the latest generation is
 * visible and no recovery or file creation is attempted here. */
static bool checksum(const uint8_t *p, size_t n) {
    uint64_t sum = 5381;
    for (size_t i = 8; i < n; i += 8) sum ^= auk_le64(p + i) * UINT64_C(0xbf58476d1ce4e5b9);
    return sum == auk_le64(p);
}

void df_fail(df_reader *r, auk_status code, const char *message) {
    if (!r->status) {
        r->status = code;
        r->message = message;
    }
}

const uint8_t *df_block(df_reader *r, uint64_t id) {
    df_file *file = r->file;
    if (r->status) return NULL;
    if (id >= file->blocks) {
        df_fail(r, AUK_CORRUPT, "invalid DuckDB block pointer");
        return NULL;
    }
    if (!r->data) {
        r->data = malloc(file->block);
        if (!r->data) {
            df_fail(r, AUK_NO_MEMORY, "cannot allocate DuckDB block");
            return NULL;
        }
        r->loaded = UINT64_MAX;
    }
    if (r->loaded != id) {
        auk_status rc = auk_read_at(file->fd, DF_START + id * file->block, r->data, file->block);
        if (rc || !checksum(r->data, file->block)) {
            df_fail(r, rc ? rc : AUK_CORRUPT, "DuckDB block read or checksum failed");
            return NULL;
        }
        r->loaded = id;
    }
    return r->data + 8;
}

/* Metadata pointers split the block number (low 56 bits) from the
 * page number. Each page begins with a link to the next page. */
static void read_bytes(df_stream *s, void *dst, size_t bytes) {
    df_reader *r = s->reader;
    if (bytes > DF_MAX_META - s->consumed) df_fail(r, AUK_RESOURCE_LIMIT, "DuckDB metadata limit exceeded");
    if (r->status) return;
    s->consumed += bytes;
    size_t size = (r->file->block - 8) / 64 & ~(size_t)7;
    while (bytes) {
        size_t page = s->ptr.page >> 56;
        if (page >= 64 || s->ptr.offset > size || (s->ptr.offset && s->ptr.offset < 8)) {
            df_fail(r, AUK_CORRUPT, "invalid DuckDB metadata page");
            return;
        }
        const uint8_t *block = df_block(r, s->ptr.page & UINT64_C(0x00ffffffffffffff));
        if (!block) return;
        const uint8_t *p = block + page * size;
        if (!s->ptr.offset) s->ptr.offset = 8;
        if (s->ptr.offset == size) {
            s->ptr = (df_pointer){auk_le64(p), 8};
            continue;
        }
        size_t n = size - s->ptr.offset;
        if (n > bytes) n = bytes;
        if (dst) {
            memcpy(dst, p + s->ptr.offset, n);
            dst = (uint8_t *)dst + n;
        }
        s->ptr.offset += (uint32_t)n;
        bytes -= n;
    }
}

static void corrupt(df_stream *s) { df_fail(s->reader, AUK_CORRUPT, "malformed DuckDB checkpoint metadata"); }
static void unsupported(df_stream *s) {
    df_fail(s->reader, AUK_INCOMPATIBLE, "unsupported DuckDB checkpoint metadata");
}
static uint64_t fixed(df_stream *s, size_t bytes) {
    uint8_t b[8] = {0};
    read_bytes(s, b, bytes);
    return auk_le64(b);
}
static uint64_t leb(df_stream *s, bool sign) {
    uint64_t result = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        uint64_t b = fixed(s, 1);
        if (shift == 63 && b != 0 && b != (sign ? 127u : 1u)) corrupt(s);
        result |= (b & 127) << shift;
        if (!(b & 128)) {
            if (sign && shift < 57 && (b & 64)) result |= UINT64_MAX << (shift + 7);
            return result;
        }
    }
    corrupt(s);
    return 0;
}
uint64_t df_uint(df_stream *s) { return leb(s, false); }
uint32_t df_limit(df_stream *s, uint32_t max) {
    uint64_t n = df_uint(s);
    if (n > max) {
        corrupt(s);
        return 0;
    }
    return (uint32_t)n;
}

bool df_field(df_stream *s, unsigned tag) {
    if (s->reader->status) return false;
    if (!s->pending) s->pending = (uint16_t)fixed(s, 2);
    if (s->pending != tag) return false;
    s->pending = 0;
    return true;
}
void df_need(df_stream *s, unsigned tag) {
    if (!df_field(s, tag)) corrupt(s);
}
void df_end(df_stream *s) {
    if (!df_field(s, UINT16_MAX)) unsupported(s);
}
static void skip_blob(df_stream *s) {
    size_t n = df_limit(s, DF_MAX_META);
    read_bytes(s, NULL, n);
}
static void name(df_stream *s, char *out) {
    uint64_t n = df_uint(s);
    if (!n || n >= AUK_NAME) {
        df_fail(s->reader, AUK_INCOMPATIBLE, "invalid or oversized DuckDB identifier");
        return;
    }
    read_bytes(s, out, (size_t)n);
    out[n] = 0;
    if (!s->reader->status && !auk_valid_text(out, (size_t)n)) corrupt(s);
}
static void present(df_stream *s) {
    if (fixed(s, 1) != 1) corrupt(s);
}
df_pointer df_pointer_read(df_stream *s) {
    df_pointer p = {0};
    if (df_field(s, 100)) p.page = df_uint(s);
    if (df_field(s, 101)) p.offset = df_limit(s, UINT32_MAX);
    df_end(s);
    return p;
}

static dtype logical_type(df_stream *s, uint8_t *width) {
    df_need(s, 100);
    unsigned id = df_limit(s, 255);
    dtype t = {0};
    switch (id) {
    case 10: t.id = AUK_BOOLEAN; *width = 1; break;
    case 11: t.id = AUK_SMALLINT; *width = 1; break;
    case 12: t.id = AUK_SMALLINT; *width = 2; break;
    case 13: t.id = AUK_INTEGER; *width = 4; break;
    case 14: t.id = AUK_BIGINT; *width = 8; break;
    case 15: t.id = AUK_DATE; *width = 4; break;
    case 16: t.id = AUK_TIME; *width = 8; break;
    case 19: t.id = AUK_TIMESTAMP; *width = 8; break;
    case 20: t.id = AUK_TIMESTAMP_NS; *width = 8; break;
    case 21:
        t.id = AUK_DECIMAL;
        df_need(s, 101);
        present(s);
        df_need(s, 100);
        if (df_uint(s) != 2) unsupported(s);
        df_need(s, 200);
        t.precision = (uint8_t)df_limit(s, 38);
        if (df_field(s, 201)) t.scale = (uint8_t)df_limit(s, t.precision);
        if (!t.precision || t.precision > 18) unsupported(s);
        *width = t.precision <= 4 ? 2 : t.precision <= 9 ? 4 : 8;
        df_end(s);
        break;
    case 22: t.id = AUK_FLOAT; *width = 4; break;
    case 23: t.id = AUK_DOUBLE; *width = 8; break;
    case 25: t.id = AUK_TEXT; *width = 0; break;
    case 32: t.id = AUK_TIMESTAMP_TZ; *width = 8; break;
    default: df_fail(s->reader, AUK_INCOMPATIBLE, "unsupported DuckDB column type");
    }
    df_end(s);
    return t;
}

static bool numeric_stat(df_stream *s, dtype t, unsigned width, uint64_t *value) {
    df_need(s, 100);
    bool set = df_limit(s, 1);
    if (set) {
        df_need(s, 101);
        *value = r_real(t) ? fixed(s, width) : leb(s, t.id != AUK_BOOLEAN);
    }
    df_end(s);
    return set;
}

void df_stats(df_stream *s, dtype t, unsigned width, df_segment *seg) {
    df_need(s, 100);
    seg->has_null = df_limit(s, 1);
    df_need(s, 101);
    seg->has_value = df_limit(s, 1);
    df_need(s, 102);
    df_uint(s);
    df_need(s, 103);
    if (t.id == AUK_TEXT) {
        if (df_field(s, 200)) skip_blob(s);
        if (df_field(s, 201)) skip_blob(s);
        if (df_field(s, 202)) df_uint(s);
        if (df_field(s, 203)) df_uint(s);
        if (df_field(s, 204)) df_uint(s);
        if (df_field(s, 205)) skip_blob(s);
        if (df_field(s, 206)) df_uint(s);
        if (df_field(s, 207)) df_uint(s);
    } else if (df_field(s, 200)) {
        seg->bounds = numeric_stat(s, t, width, &seg->min);
        df_need(s, 201);
        if (!numeric_stat(s, t, width, &seg->max)) seg->bounds = false;
    }
    df_end(s);
    df_end(s);
}

/* Optimizer samples are not rows. Consume their typed representation to
 * reach the row group directory without searching for byte patterns. */
static void sample(df_stream *s, const auk_schema *schema) {
    present(s);
    if (df_field(s, 100)) {
        present(s);
        if (df_field(s, 100)) df_uint(s);
        df_need(s, 101);
        fixed(s, 8);
        for (unsigned j = 102; j <= 104; j++) if (df_field(s, j)) df_uint(s);
        if (df_field(s, 105)) {
            uint32_t n = df_limit(s, 65536);
            for (uint32_t j = 0; j < n && !s->reader->status; j++) {
                df_need(s, 0);
                fixed(s, 8);
                df_need(s, 1);
                df_uint(s);
                df_end(s);
            }
        }
        df_end(s);
    }
    df_need(s, 101);
    if (df_uint(s) != 1) unsupported(s);
    if (df_field(s, 102)) df_uint(s);
    if (df_field(s, 200)) df_uint(s);
    if (df_field(s, 201)) {
        present(s);
        df_need(s, 100);
        df_limit(s, 65536);
        df_need(s, 101);
        if (df_uint(s) != schema->count) unsupported(s);
        for (unsigned i = 0; i < schema->count; i++) {
            uint8_t width;
            dtype t = logical_type(s, &width);
            if (!r_same(t, schema->fields[i].type)) unsupported(s);
        }
        df_need(s, 102);
        if (df_uint(s) != schema->count) corrupt(s);
        for (unsigned i = 0; i < schema->count; i++) {
            if (df_field(s, 90)) df_uint(s);
            df_need(s, 100);
            df_uint(s);
            if (df_field(s, 101)) skip_blob(s);
            if (df_field(s, 102)) {
                if (schema->fields[i].type.id == AUK_TEXT) {
                    uint32_t n = df_limit(s, 65536);
                    for (uint32_t j = 0; j < n && !s->reader->status; j++) skip_blob(s);
                } else skip_blob(s);
            }
            if (df_field(s, 107)) df_uint(s);
            if (df_field(s, 108)) skip_blob(s);
            if (df_field(s, 109)) skip_blob(s);
            df_end(s);
        }
        df_end(s);
    }
    df_end(s);
}

static void table_stats(df_stream *s, const source *src) {
    const auk_schema *schema = &src->spec.schema;
    df_need(s, 100);
    if (df_uint(s) != schema->count) corrupt(s);
    for (unsigned i = 0; i < schema->count && !s->reader->status; i++) {
        present(s);
        df_need(s, 100);
        df_segment stats = {0};
        df_stats(s, schema->fields[i].type, src->duck->widths[i], &stats);
        if (df_field(s, 101)) {
            present(s);
            if (df_field(s, 100)) df_uint(s);
            if (df_field(s, 101)) df_uint(s);
            if (df_field(s, 102)) {
                present(s);
                df_need(s, 100);
                df_uint(s);
                df_need(s, 101);
                skip_blob(s);
                df_end(s);
            }
            df_end(s);
        }
        df_end(s);
    }
    if (df_field(s, 101)) sample(s, schema);
    df_end(s);
}

static void number_list(df_stream *s) {
    uint32_t n = df_limit(s, DF_MAX_ROWS);
    for (uint32_t i = 0; i < n && !s->reader->status; i++) df_uint(s);
}

/* A checkpoint stores committed deletes per vector. A set bit means the
 * physical row must be hidden, even on a count-only or projected scan. */
static void deletes(df_stream *s, df_group *g, size_t *budget) {
    uint32_t pointers = df_limit(s, DF_MAX_ROWS);
    if (!pointers || s->reader->status) return;
    df_stream mask = {.reader = s->reader, .ptr = df_pointer_read(s)};
    for (uint32_t j = 1; j < pointers && !s->reader->status; ++j) df_pointer_read(s);
    unsigned vectors = (g->count + 2047) / 2048;
    size_t bytes = vectors * 256;
    if (bytes > *budget) {
        df_fail(s->reader, AUK_RESOURCE_LIMIT, "DuckDB deletion metadata too large");
        return;
    }
    *budget -= bytes;
    g->deleted = calloc(1, bytes);
    if (!g->deleted) {
        df_fail(s->reader, AUK_NO_MEMORY, "cannot allocate DuckDB deletion mask");
        return;
    }
    uint64_t count = fixed(&mask, 8), next = 0;
    if (!count || count > vectors) corrupt(&mask);
    for (uint64_t j = 0; j < count && !s->reader->status; ++j) {
        uint64_t index = fixed(&mask, 8);
        if (index < next || index >= vectors) {
            corrupt(&mask);
            return;
        }
        next = index + 1;
        uint8_t *bits = g->deleted + index * 256;
        uint64_t kind = fixed(&mask, 1);
        if (kind == 2) continue;
        fixed(&mask, 8); /* stored vector start */
        if (kind == 0) {
            memset(bits, 255, 256);
            continue;
        }
        if (kind != 1) {
            corrupt(&mask);
            return;
        }
        uint64_t form = fixed(&mask, 1);
        if (!form) read_bytes(&mask, bits, 256);
        else {
            uint64_t n = fixed(&mask, 4);
            if (n > 2048 || form > 2) {
                corrupt(&mask);
                return;
            }
            if (form == 2) memset(bits, 255, 256);
            unsigned low = 0;
            for (unsigned k = 0; k < n; ++k) {
                unsigned at = (unsigned)fixed(&mask, 2);
                if (at < low || at >= 2048) {
                    corrupt(&mask);
                    return;
                }
                low = at + 1;
                bits[at / 8] ^= (uint8_t)(1u << (at % 8));
            }
        }
    }
}

static void directory(df_reader *r, df_pointer ptr, source *src, uint64_t next_id) {
    df_stream s = {.reader = r, .ptr = ptr};
    table_stats(&s, src);
    uint64_t n = fixed(&s, 8);
    if (r->status) return;
    if (n > src->rows || n > DF_MAX_META / sizeof(df_group)) {
        df_fail(r, AUK_RESOURCE_LIMIT, "DuckDB row group directory too large");
        return;
    }
    df_table *t = src->duck;
    t->count = (size_t)n;
    if (n && !(t->groups = calloc((size_t)n, sizeof(df_group)))) {
        df_fail(r, AUK_NO_MEMORY, "cannot allocate DuckDB row group directory");
        return;
    }
    size_t budget = DF_MAX_META;
    uint64_t start = 0, previous_end = 0;
    for (size_t i = 0; i < n && !r->status; ++i) {
        df_group *g = t->groups + i;
        df_need(&s, 100);
        uint64_t row_id = df_uint(&s);
        df_need(&s, 101);
        g->count = df_limit(&s, DF_MAX_ROWS);
        /* Storage 69 can reclaim whole groups and leave gaps in row IDs.
         * Parallel partitions use dense physical offsets, independent of IDs. */
        if (row_id < previous_end || row_id > next_id || !g->count || g->count > next_id - row_id ||
            g->count > src->rows - start) {
            corrupt(&s);
            return;
        }
        previous_end = row_id + g->count;
        g->start = start;
        start += g->count;
        df_need(&s, 102);
        if (df_uint(&s) != src->spec.schema.count) corrupt(&s);
        for (unsigned j = 0; j < src->spec.schema.count; j++) g->columns[j] = df_pointer_read(&s);
        df_need(&s, 103);
        deletes(&s, g, &budget);
        if (df_field(&s, 104)) df_limit(&s, 1);
        if (df_field(&s, 105)) number_list(&s);
        if (df_field(&s, 106)) df_limit(&s, 1);
        if (df_field(&s, 107)) number_list(&s);
        df_end(&s);
    }
    if (start != src->rows || previous_end != next_id) corrupt(&s);
}

static void names(df_stream *s, char *schema) {
    unsigned n = df_limit(s, 64);
    if (schema && n != 3) unsupported(s);
    for (unsigned i = 0; i < n; i++) {
        if (schema && i == 1) name(s, schema);
        else skip_blob(s);
    }
}
static void dependencies(df_stream *s) {
    df_need(s, 100);
    unsigned n = df_limit(s, 1024);
    for (unsigned i = 0; i < n && !s->reader->status; i++) {
        df_need(s, 100);
        df_need(s, 100);
        df_uint(s);
        if (df_field(s, 101)) skip_blob(s);
        if (df_field(s, 102)) skip_blob(s);
        if (df_field(s, 103)) names(s, NULL);
        if (df_field(s, 104)) skip_blob(s);
        df_end(s);
        if (df_field(s, 101)) skip_blob(s);
        if (df_field(s, 102)) {
            df_need(s, 100);
            df_uint(s);
            df_end(s);
        }
        df_end(s);
    }
    df_end(s);
}
static void constraints(df_stream *s) {
    unsigned n = df_limit(s, 1024);
    for (unsigned i = 0; i < n && !s->reader->status; i++) {
        present(s);
        df_need(s, 100);
        unsigned type = df_limit(s, 255);
        if (type != 1 && type != 3) unsupported(s);
        if (df_field(s, 200)) df_uint(s);
        if (df_field(s, 201)) df_uint(s);
        if (df_field(s, 202)) names(s, NULL);
        df_end(s);
    }
}

/* Index directories are not needed for a table scan. Decode their
 * structural fields, but never follow pointers into index blocks. */
static void indexes(df_stream *s) {
    unsigned n = df_limit(s, 1024);
    for (unsigned i = 0; i < n && !s->reader->status; i++) {
        if (df_field(s, 100)) skip_blob(s);
        if (df_field(s, 101)) df_uint(s);
        if (df_field(s, 102)) {
            unsigned m = df_limit(s, 1024);
            for (unsigned j = 0; j < m && !s->reader->status; j++) {
                if (df_field(s, 100)) df_uint(s);
                if (df_field(s, 101)) number_list(s);
                if (df_field(s, 102)) {
                    unsigned count = df_limit(s, DF_MAX_ROWS);
                    for (unsigned k = 0; k < count && !s->reader->status; k++) df_pointer_read(s);
                }
                for (unsigned k = 103; k <= 105; k++) if (df_field(s, k)) number_list(s);
                df_end(s);
            }
        }
        if (df_field(s, 103)) {
            unsigned count = df_limit(s, 64);
            for (unsigned k = 0; k < count; ++k) {
                df_need(s, 0);
                skip_blob(s);
                df_need(s, 1);
                df_need(s, 100);
                df_need(s, 100);
                uint64_t id = df_uint(s);
                if (id != 10 && id != 31) unsupported(s);
                df_end(s);
                df_need(s, 101);
                if (!df_uint(s)) {
                    df_need(s, 102);
                    df_uint(s);
                }
                df_end(s);
                df_end(s);
            }
        }
        df_end(s);
    }
}

static void entry(df_stream *s, auk_catalog *catalog, const char *alias) {
    df_reader *r = s->reader;
    df_need(s, 99);
    unsigned kind = df_limit(s, 255);
    if (kind != 1 && kind != 2) {
        df_fail(r, AUK_INCOMPATIBLE, "unsupported DuckDB catalog entry");
        return;
    }
    df_need(s, 100);
    present(s);
    df_need(s, 100);
    if (df_uint(s) != kind) corrupt(s);
    char schema[AUK_NAME] = "main";
    if (df_field(s, 101)) skip_blob(s);
    if (df_field(s, 102)) name(s, schema);
    if (df_field(s, 103)) df_uint(s);
    if (df_field(s, 104)) df_uint(s);
    df_need(s, 105);
    df_uint(s);
    if (df_field(s, 106)) skip_blob(s);
    if (df_field(s, 109)) dependencies(s);
    if (df_field(s, 111)) {
        df_need(s, 100);
        names(s, kind == 1 ? schema : NULL);
        df_end(s);
    }
    if (kind == 2) {
        df_end(s);
        df_end(s);
        return;
    }
    char table[AUK_NAME] = {0}, full[AUK_NAME];
    df_need(s, 200);
    name(s, table);
    df_need(s, 201);
    df_need(s, 100);
    source src = {.kind = R_DUCKFILE};
    auk_schema *cols = &src.spec.schema;
    cols->count = df_limit(s, AUK_FIELDS);
    if (!cols->count) unsupported(s);
    df_table info = {.file = r->file};
    for (unsigned i = 0; i < cols->count && !r->status; i++) {
        auk_field *f = cols->fields + i;
        df_need(s, 100);
        name(s, f->name);
        df_need(s, 101);
        f->type = logical_type(s, info.widths + i);
        df_need(s, 103);
        if (df_uint(s)) unsupported(s);
        df_need(s, 104);
        df_uint(s);
        df_end(s);
    }
    df_end(s);
    if (df_field(s, 202)) constraints(s);
    df_end(s);
    df_need(s, 101);
    df_pointer ptr = df_pointer_read(s);
    df_need(s, 102);
    src.rows = df_uint(s);
    if (df_field(s, 103) && df_uint(s)) unsupported(s);
    if (df_field(s, 104)) indexes(s);
    uint64_t next_id = df_field(s, 105) ? df_uint(s) : src.rows;
    if (next_id < src.rows || next_id > INT64_MAX) corrupt(s);
    df_end(s);
    if (r->status) return;

    int len = snprintf(full, sizeof(full), "%s%s%s%s%s", alias ? alias : "", alias ? "." : "",
                       strcasecmp(schema, "main") ? schema : "", strcasecmp(schema, "main") ? "." : "", table);
    if (len < 1 || len >= AUK_NAME || catalog->n >= R_TABLES) {
        df_fail(r, AUK_RESOURCE_LIMIT, "DuckDB table name or catalog exceeds Auk limits");
        return;
    }
    src.duck = malloc(sizeof(info));
    if (!src.duck) {
        df_fail(r, AUK_NO_MEMORY, "cannot allocate DuckDB table");
        return;
    }
    *src.duck = info;
    r->file->refs++;
    directory(r, ptr, &src, next_id);
#ifndef __EMSCRIPTEN__
    if (src.duck->count > 1) src.parallel = r_parallel;
#endif
    if (!r->status) {
        auk_status rc = r_register(catalog, full, &src);
        if (rc) df_fail(r, rc, "duplicate or invalid DuckDB table name");
    }
    if (r->status) df_release(src.duck);
}

#ifndef __EMSCRIPTEN__
/* POSIX record locks belong to the process. Closing even a second
 * descriptor for the inode would drop the first reader's lock. Share
 * the descriptor between Auk catalogs until their last reader closes. */
typedef struct df_pin {
    struct df_pin *next;
    dev_t device;
    ino_t inode;
    size_t refs;
    int fd;
} df_pin;

static pthread_mutex_t pin_lock = PTHREAD_MUTEX_INITIALIZER;
static df_pin *pins;

static auk_status acquire(df_file *file, const char *path) {
    struct stat st;
    if (lstat(path, &st) || !S_ISREG(st.st_mode)) return AUK_IO;
    size_t n = strlen(path);
    if (n > SIZE_MAX - sizeof(".wal.checkpoint")) return AUK_RESOURCE_LIMIT;
    file->path = strdup(path);
    if (!file->path) return AUK_NO_MEMORY;
    if (pthread_mutex_lock(&pin_lock)) return AUK_BUSY;
    auk_status rc = AUK_OK;
    df_pin *pin = pins;
    while (pin && (pin->device != st.st_dev || pin->inode != st.st_ino)) pin = pin->next;
    if (!pin) {
        pin = calloc(1, sizeof(*pin));
        if (!pin) rc = AUK_NO_MEMORY;
        else {
            pin->fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET};
            struct stat opened;
            if (pin->fd < 0 || fstat(pin->fd, &opened) || opened.st_dev != st.st_dev ||
                opened.st_ino != st.st_ino || !S_ISREG(opened.st_mode)) rc = AUK_IO;
            else if (fcntl(pin->fd, F_SETLK, &lock)) rc = errno == EAGAIN || errno == EACCES ? AUK_BUSY : AUK_IO;
            if (rc) {
                if (pin->fd >= 0) close(pin->fd);
                free(pin);
            } else {
                pin->device = st.st_dev;
                pin->inode = st.st_ino;
                pin->next = pins;
                pins = pin;
            }
        }
    }
    if (!rc) {
        pin->refs++;
        file->pin = pin;
        file->fd = pin->fd;
        file->original = st;
    }
    pthread_mutex_unlock(&pin_lock);
    return rc;
}

static void unpin(df_file *file) {
    df_pin *pin = file->pin;
    if (!pin) return;
    pthread_mutex_lock(&pin_lock);
    if (!--pin->refs) {
        df_pin **p = &pins;
        while (*p != pin) p = &(*p)->next;
        *p = pin->next;
        close(pin->fd);
        free(pin);
    }
    pthread_mutex_unlock(&pin_lock);
}

bool df_check_file(df_file *file) {
    struct stat st;
    if (lstat(file->path, &st) || st.st_dev != file->original.st_dev || st.st_ino != file->original.st_ino ||
        st.st_size != file->original.st_size || st.st_mtime != file->original.st_mtime ||
        st.st_ctime != file->original.st_ctime) return false;
#if defined(__APPLE__) && !defined(__FTLC__)
    if (st.st_mtimespec.tv_nsec != file->original.st_mtimespec.tv_nsec ||
        st.st_ctimespec.tv_nsec != file->original.st_ctimespec.tv_nsec) return false;
#else
    if (st.st_mtim.tv_nsec != file->original.st_mtim.tv_nsec ||
        st.st_ctim.tv_nsec != file->original.st_ctim.tv_nsec) return false;
#endif
    static const char *const wal[] = {".wal", ".wal.checkpoint", ".wal.recovery"};
    size_t n = strlen(file->path);
    char *path = malloc(n + sizeof(".wal.checkpoint"));
    if (!path) return false;
    memcpy(path, file->path, n);
    bool clean = true;
    for (size_t i = 0; i < sizeof(wal) / sizeof(*wal); i++) {
        strcpy(path + n, wal[i]);
        if (!lstat(path, &st) || errno != ENOENT) clean = false;
    }
    free(path);
    return clean;
}
#else
/* Only immutable, worker-owned snapshots are exposed by the browser API. */
static auk_status acquire(df_file *file, const char *path) {
    file->fd = open(path, O_RDONLY);
    return file->fd < 0 || fstat(file->fd, &file->original) ? AUK_IO : AUK_OK;
}
static void unpin(df_file *file) {
    if (file->fd >= 0) close(file->fd);
}
bool df_check_file(df_file *file) { return file->fd >= 0; }
#endif

static void release_file(df_file *file) {
    if (--file->refs) return;
    unpin(file);
    free(file->path);
    free(file);
}
void df_release(df_table *table) {
    if (!table) return;
    release_file(table->file);
    if (table->groups)
        for (size_t i = 0; i < table->count; ++i) free(table->groups[i].deleted);
    free(table->groups);
    free(table);
}

/* DuckDB can truncate trailing free blocks after writing the active header.
 * Require the sorted free list to account for the entire missing suffix. */
static bool reclaimed_tail(df_reader *r, uint64_t page, uint64_t declared) {
    if (page == UINT64_MAX) return false;
    df_stream free_list = {.reader = r, .ptr = {page, 0}};
    uint64_t n = fixed(&free_list, 8), first = r->file->blocks;
    if (n > declared || n < declared - first || n > DF_MAX_META / 8) return false;
    uint64_t previous = 0;
    for (uint64_t i = 0; i < n; ++i) {
        uint64_t id = fixed(&free_list, 8);
        if (r->status || (i && id <= previous) || id >= declared) return false;
        if (id > first) return false;
        if (id == first) ++first;
        previous = id;
    }
    return first == declared;
}

static void open_checkpoint(df_reader *r, const char *path, auk_catalog *catalog, const char *alias) {
    df_file *file = r->file;
    auk_status rc = acquire(file, path);
    if (rc) {
        df_fail(r, rc, rc == AUK_BUSY ? "conflicting DuckDB writer" : "cannot open or lock DuckDB file read-only");
        return;
    }
    if (!df_check_file(file)) {
        df_fail(r, AUK_BUSY, "DuckDB file changed or WAL present; checkpoint and close the writer first");
        return;
    }
    uint8_t headers[DF_START];
    if (file->original.st_size < DF_START || auk_read_at(file->fd, 0, headers, sizeof(headers)) ||
        memcmp(headers + 8, "DUCK", 4)) {
        df_fail(r, AUK_INCOMPATIBLE, "not a DuckDB database");
        return;
    }
    for (unsigned i = 20; i < 52; i++) if (headers[i]) {
        df_fail(r, AUK_INCOMPATIBLE, "encrypted or flagged DuckDB file is unsupported");
        return;
    }
    for (unsigned i = 0; i < DF_START; i += DF_HEADER) {
        if (!checksum(headers + i, DF_HEADER)) {
            df_fail(r, AUK_CORRUPT, "DuckDB header checksum failed");
            return;
        }
    }
    const uint8_t *a = headers + DF_HEADER, *b = a + DF_HEADER;
    const uint8_t *h = auk_le64(a + 8) > auk_le64(b + 8) ? a : b;
    uint64_t main_version = auk_le64(headers + 12), version = auk_le64(h + 56);
    if (main_version == 64 && version <= 1) file->version = 64;
    else if (main_version == 999 && version == 69) file->version = 69;
    else {
        df_fail(r, AUK_INCOMPATIBLE, "unsupported DuckDB storage version");
        return;
    }
    uint64_t block = auk_le64(h + 40);
    if (block < 16384 || block > 262144 || (block & (block - 1)) || auk_le64(h + 48) != 2048) {
        df_fail(r, AUK_INCOMPATIBLE, "unsupported DuckDB block or vector size");
        return;
    }
    file->block = (uint32_t)block;
    uint64_t declared = auk_le64(h + 32), bytes = (uint64_t)file->original.st_size - DF_START;
    file->blocks = declared < bytes / block ? declared : bytes / block;
    if (declared > file->blocks && (bytes % block || !reclaimed_tail(r, auk_le64(h + 24), declared))) {
        df_fail(r, AUK_CORRUPT, "truncated DuckDB file");
        return;
    }
    df_stream root = {.reader = r, .ptr = {auk_le64(h + 16), 0}};
    if (root.ptr.page == UINT64_MAX && !file->blocks) return;
    df_need(&root, 100);
    uint32_t n = df_limit(&root, 65536);
    for (uint32_t i = 0; i < n && !r->status; ++i) entry(&root, catalog, alias);
    df_end(&root);
    if (!r->status && !df_check_file(file)) df_fail(r, AUK_BUSY, "DuckDB file changed during registration");
}

auk_status auk_catalog_attach_duckdb(auk_catalog *catalog, const char *path, const char *alias, auk_error *error) {
    if (error) *error = (auk_error){0};
    if (!catalog || !path || !*path || (alias && (!*alias || strlen(alias) >= AUK_NAME || strchr(alias, '.'))))
        return AUK_INVALID;
    df_file *file = calloc(1, sizeof(*file));
    if (!file) return AUK_NO_MEMORY;
    file->refs = 1;
    int initial = catalog->n;
    df_reader reader = {.file = file};
    open_checkpoint(&reader, path, catalog, alias);
    if (reader.status) {
        while (catalog->n > initial) r_remove_source(catalog, catalog->n - 1);
        if (error) error->message = reader.message;
    }
    free(reader.data);
    release_file(file);
    return reader.status;
}
