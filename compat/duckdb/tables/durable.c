#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _FILE_OFFSET_BITS 64
/* TDB v1. Segments are immutable and named by a database-wide revision.
 * Two alternating manifests retain the last two publications. The catalog
 * directory itself is locked, so replacing a manifest cannot drop the lock. */
#include "adapter.h"
#include "storage.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    uint64_t generation, high, ids[R_TABLES];
    unsigned count;
} root;
struct dc_disk {
    int dir;
    bool uncertain;
    root current, prior;
};

enum { PAGE = 65536 };
typedef struct {
    uint64_t offset, length;
    unsigned at, end;
    int fd;
    bool write;
    uint8_t bytes[PAGE];
} stream;

static const char *const roots[] = {"catalog.0", "catalog.1"};
static void encode(uint8_t *p, uint64_t value, unsigned n) {
    for (unsigned i = 0; i < n; ++i) p[i] = (uint8_t)(value >> (8 * i));
}
static uint64_t decode(const uint8_t *p, unsigned n) {
    uint64_t value = 0;
    for (unsigned i = 0; i < n; ++i) value |= (uint64_t)p[i] << (8 * i);
    return value;
}
static teal_status flush(stream *s) {
    if (!s->at) return TEAL_OK;
    uint8_t header[8];
    encode(header, s->at, 4);
    encode(header + 4, teal_crc32(s->bytes, s->at), 4);
    TRY(teal_write_at(s->fd, s->offset, header, sizeof(header)));
    s->offset += sizeof(header);
    if (teal_storage_fault("catalog_short_write")) {
        TRY(teal_write_at(s->fd, s->offset, s->bytes, s->at / 2));
        return TEAL_IO;
    }
    TRY(teal_write_at(s->fd, s->offset, s->bytes, s->at));
    s->offset += s->at;
    s->at = 0;
    return TEAL_OK;
}
static teal_status refill(stream *s) {
    uint8_t header[8];
    if (s->length - s->offset < sizeof(header)) return TEAL_CORRUPT;
    TRY(teal_read_at(s->fd, s->offset, header, sizeof(header)));
    s->offset += sizeof(header);
    s->at = 0;
    s->end = (unsigned)decode(header, 4);
    if (!s->end || s->end > PAGE || s->end > s->length - s->offset) return TEAL_CORRUPT;
    TRY(teal_read_at(s->fd, s->offset, s->bytes, s->end));
    if (teal_crc32(s->bytes, s->end) != decode(header + 4, 4)) return TEAL_CORRUPT;
    s->offset += s->end;
    return TEAL_OK;
}
static teal_status put(stream *s, const void *data, size_t bytes) {
    const uint8_t *p = data;
    while (bytes) {
        if (s->at == PAGE) TRY(flush(s));
        size_t n = bytes < PAGE - s->at ? bytes : PAGE - s->at;
        memcpy(s->bytes + s->at, p, n);
        s->at += (unsigned)n;
        p += n;
        bytes -= n;
    }
    return TEAL_OK;
}
static teal_status get(stream *s, void *data, size_t bytes) {
    uint8_t *p = data;
    while (bytes) {
        if (s->at == s->end) TRY(refill(s));
        size_t n = bytes < s->end - s->at ? bytes : s->end - s->at;
        memcpy(p, s->bytes + s->at, n);
        p += n;
        bytes -= n;
        s->at += (unsigned)n;
    }
    return TEAL_OK;
}
static teal_status put_num(stream *s, uint64_t value, unsigned n) {
    uint8_t buf[8];
    encode(buf, value, n);
    return put(s, buf, n);
}
static teal_status get_num(stream *s, uint64_t *value, unsigned n) {
    uint8_t buf[8];
    TRY(get(s, buf, n));
    *value = decode(buf, n);
    return TEAL_OK;
}
static teal_status number(stream *s, uint64_t *value) {
    return s->write ? put_num(s, *value, 8) : get_num(s, value, 8);
}
static teal_status label(stream *s, char *name, size_t cap) {
    if (s->write) {
        size_t n = strlen(name);
        TRY(put_num(s, n, 2));
        return put(s, name, n);
    }
    uint64_t n;
    TRY(get_num(s, &n, 2));
    if (n == 0 || n >= cap) return TEAL_CORRUPT;
    TRY(get(s, name, n));
    name[n] = 0;
    return teal_valid_text(name, n) ? TEAL_OK : TEAL_CORRUPT;
}
static teal_status format(stream *s, const char *magic) {
    if (s->write) return put(s, magic, 8);
    uint8_t bytes[8];
    TRY(get(s, bytes, sizeof(bytes)));
    return memcmp(magic, bytes, 8) ? TEAL_CORRUPT : TEAL_OK;
}

typedef struct {
    stream *file;
    const column_store *store;
} writer;
static teal_status write_row(void *ctx, const cell *row) {
    writer *w = ctx;
    for (int i = 0; i < w->store->width; ++i) {
        cell v = row[i];
        TRY(put_num(w->file, v.is_null, 1));
        if (v.is_null) continue;
        if (r_span(w->store->types[i])) {
            TRY(put_num(w->file, v.length, 4));
            TRY(put(w->file, v.as.text, v.length));
        } else {
            uint64_t bits;
            memcpy(&bits, &v.as, sizeof(bits));
            TRY(put_num(w->file, bits, 8));
        }
    }
    return TEAL_OK;
}
/* Creation and recovery must consume exactly the same schema bytes. */
static teal_status table_header(stream *s, relation *spec, uint64_t id, uint64_t *rows) {
    TRY(format(s, "TDB1DATA"));
    uint64_t revision = id, width = spec->schema.count;
    TRY(number(s, &revision));
    if (revision != id) return TEAL_CORRUPT;
    TRY(label(s, spec->name, TEAL_NAME));
    if (s->write) TRY(put_num(s, width, 1));
    else TRY(get_num(s, &width, 1));
    if (!width || width > TEAL_FIELDS) return TEAL_CORRUPT;
    spec->schema.count = (uint32_t)width;
    for (unsigned j = 0; j < width; ++j) {
        teal_field *f = spec->schema.fields + j;
        TRY(label(s, f->name, TEAL_NAME));
        uint8_t type[3] = {f->type.id, f->type.precision, f->type.scale};
        if (s->write) TRY(put(s, type, sizeof(type)));
        else TRY(get(s, type, sizeof(type)));
        f->type = (dtype){type[0], type[1], type[2]};
    }
    if (!r_schema(&spec->schema, true)) return TEAL_CORRUPT;
    return number(s, rows);
}
static teal_status write_table(stream *s, const source *src) {
    relation spec = src->spec;
    uint64_t rows = src->store->n;
    TRY(table_header(s, &spec, src->store->revision, &rows));
    writer w = {s, src->store};
    return dc_scan(src->store, write_row, &w, NULL);
}
static teal_status read_row(stream *s, column_store *t, cell *row, size_t *capacity) {
    size_t used = 0;
    for (int i = 0; i < t->width; ++i) {
        uint64_t n;
        TRY(get_num(s, &n, 1));
        if (n > 1) return TEAL_CORRUPT;
        row[i].is_null = (uint32_t)n;
        if (n) continue;
        dtype type = t->types[i];
        if (r_span(type)) {
            TRY(get_num(s, &n, 4));
            if (n > (type.id == TEAL_TEXT ? TEAL_MAX_TEXT : 40)) return TEAL_CORRUPT;
            if (n + 1 > t->work->max - used) return TEAL_RESOURCE_LIMIT;
            used += n + 1;
            if (n + 1 > capacity[i]) {
                void *p = realloc((void *)row[i].as.text, n + 1);
                if (!p) return TEAL_NO_MEMORY;
                row[i].as.text = p;
                capacity[i] = n + 1;
            }
            TRY(get(s, (char *)row[i].as.text, n));
            ((char *)row[i].as.text)[n] = 0;
            row[i].length = (uint32_t)n;
        } else {
            TRY(get_num(s, &n, 8));
            memcpy(&row[i].as, &n, sizeof(n));
        }
        if (r_valid_span(type, row[i])) return TEAL_CORRUPT;
    }
    return dc_append(t, &(dc_dictionary){0}, row);
}
static teal_status read_table(stream *s, dc_database *db, uint64_t id) {
    relation spec = {0};
    uint64_t count = 0;
    TRY(table_header(s, &spec, id, &count));
    if (r_find(db->catalog, spec.name) || count > s->length / spec.schema.count) return TEAL_CORRUPT;
    column_store *t = dc_new_store(db, &spec.schema);
    if (!t) return TEAL_NO_MEMORY;
    t->identity = ++db->generation;
    t->revision = id;
    cell row[TEAL_FIELDS] = {0};
    size_t capacity[TEAL_FIELDS] = {0};
    teal_status rc = TEAL_OK;
    for (uint64_t i = 0; !rc && i < count; ++i) rc = read_row(s, t, row, capacity);
    for (int i = 0; i < t->width; ++i)
        if (capacity[i]) free((void *)row[i].as.text);
    if (!rc) rc = dc_register_store(db->catalog, spec.name, &spec.schema, t);
    if (rc) dc_free_columns(t);
    return rc;
}

static teal_status manifest(stream *s, root *r, r_macro *macros, int *macro_count) {
    TRY(format(s, "TDB1ROOT"));
    TRY(number(s, &r->generation));
    TRY(number(s, &r->high));
    uint64_t n = r->count;
    TRY(number(s, &n));
    if (!r->generation || n > R_TABLES || r->high == UINT64_MAX) return TEAL_CORRUPT;
    r->count = (unsigned)n;
    for (unsigned i = 0; i < r->count; ++i) {
        TRY(number(s, r->ids + i));
        if (!r->ids[i] || r->ids[i] > r->high) return TEAL_CORRUPT;
        for (unsigned j = 0; j < i; ++j)
            if (r->ids[i] == r->ids[j]) return TEAL_CORRUPT;
    }
    n = (uint64_t)*macro_count;
    TRY(number(s, &n));
    if (n > R_MACROS) return TEAL_CORRUPT;
    *macro_count = (int)n;
    for (int i = 0; i < *macro_count; ++i) {
        r_macro *m = macros + i;
        TRY(label(s, m->name, sizeof(m->name)));
        n = (uint64_t)m->count;
        TRY(number(s, &n));
        if (n > R_MACRO_ARGS) return TEAL_CORRUPT;
        m->count = (int)n;
        for (int j = 0; j < m->count; ++j) TRY(label(s, m->args[j], TEAL_NAME));
        TRY(label(s, m->body, sizeof(m->body)));
    }
    return TEAL_OK;
}

static void segment(char buf[40], uint64_t id) { snprintf(buf, 40, "table-%016" PRIx64 ".tseg", id); }
static bool contains(const root *r, uint64_t id) {
    for (unsigned i = 0; i < r->count; ++i)
        if (r->ids[i] == id) return true;
    return false;
}

static void reclaim(struct dc_disk *disk, const root *obsolete) {
    for (unsigned i = 0; i < obsolete->count; ++i) {
        uint64_t id = obsolete->ids[i];
        if (!contains(&disk->current, id) && !contains(&disk->prior, id)) {
            char file[40];
            segment(file, id);
            unlinkat(disk->dir, file, 0);
        }
    }
}

/* A crash can leave a temporary file and segments newer than the root.
 * Only collect reserved segment names inside an already validated catalog. */
static teal_status recover_orphans(struct dc_disk *disk) {
    int fd = openat(disk->dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return TEAL_IO;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return TEAL_IO;
    }
    teal_status rc = TEAL_OK;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) rc = TEAL_IO;
            break;
        }
        const char *name = entry->d_name;
        if (strcmp(name, ".pending")) {
            if (strlen(name) != 27 || strncmp(name, "table-", 6) || strcmp(name + 22, ".tseg") ||
                strspn(name + 6, "0123456789abcdef") != 16)
                continue;
            uint64_t id = strtoull(name + 6, NULL, 16);
            if (contains(&disk->current, id) || contains(&disk->prior, id)) continue;
        }
        if (unlinkat(disk->dir, name, 0)) {
            rc = TEAL_IO;
            break;
        }
    }
    closedir(dir);
    return rc;
}

static teal_status publish_file(struct dc_disk *disk, const char *name, const source *table, root *next,
                                const teal_catalog *catalog) {
    int fd = openat(disk->dir, ".pending", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return TEAL_IO;
    stream s = {.fd = fd, .write = true};
    teal_status rc;
    if (table) rc = write_table(&s, table);
    else {
        r_macro macros[R_MACROS];
        memcpy(macros, catalog->macros, sizeof(macros));
        int n = catalog->macro_count;
        rc = manifest(&s, next, macros, &n);
    }
    if (!rc) rc = flush(&s);
    if (!rc && (teal_storage_fault(table ? "segment_sync" : "manifest_sync") || teal_sync_file(fd))) rc = TEAL_IO;
    if (close(fd) && !rc) rc = TEAL_IO;
    if (!rc && (teal_storage_fault(table ? "segment_rename" : "manifest_rename") ||
                renameat(disk->dir, ".pending", disk->dir, name)))
        rc = TEAL_IO;
    if (rc) unlinkat(disk->dir, ".pending", 0);
    return rc;
}

teal_status dc_disk_write(dc_database *db, const teal_catalog *catalog) {
    struct dc_disk *disk = db->disk;
    if (disk->uncertain || db->options.read_only) return TEAL_READ_ONLY;
    if (disk->current.generation == UINT64_MAX || db->revision == UINT64_MAX) return TEAL_RESOURCE_LIMIT;
    root next = {.generation = disk->current.generation + 1, .high = db->revision};
    teal_status rc = TEAL_OK;
    for (int i = 0; !rc && i < catalog->n; ++i) {
        const source *src = catalog->entries + i;
        if (!src->store) continue;
        uint64_t id = src->store->revision;
        next.ids[next.count++] = id;
        if (!contains(&disk->current, id)) {
            char file[40];
            segment(file, id);
            rc = publish_file(disk, file, src, NULL, NULL);
        }
    }
    if (!rc && (teal_storage_fault("segments_sync") || fsync(disk->dir))) rc = TEAL_IO;
    if (!rc) rc = publish_file(disk, roots[next.generation & 1], NULL, &next, catalog);
    if (rc) {
        reclaim(disk, &next);
        return rc;
    }
    /* The new root is visible. If directory sync fails, either version may
     * survive a crash. Forbid further publication until the caller reopens. */
    if (teal_storage_fault("publication_sync") || fsync(disk->dir)) {
        disk->uncertain = true;
        return TEAL_IO;
    }
    root obsolete = disk->prior;
    disk->prior = disk->current;
    disk->current = next;
    reclaim(disk, &obsolete);
    (void)teal_storage_fault("published");
    return TEAL_OK;
}

static teal_status read_file(dc_database *db, const char *name, uint64_t id, root *r, r_macro *macros, int *count,
                             bool *missing) {
    int fd = openat(db->disk->dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (missing) *missing = errno == ENOENT;
        return errno == ENOENT ? TEAL_CORRUPT : TEAL_IO;
    }
    stream s = {.fd = fd};
    teal_status rc = teal_file_length(fd, &s.length);
    if (!rc) rc = id ? read_table(&s, db, id) : manifest(&s, r, macros, count);
    if (!rc && (s.at != s.end || s.length != s.offset)) rc = TEAL_CORRUPT;
    close(fd);
    return rc;
}

typedef struct {
    root header;
    int count;
    r_macro macros[R_MACROS];
    bool missing;
} record;

static teal_status restore(dc_database *db, const record *rec) {
    const root *r = &rec->header;
    for (unsigned j = 0; j < r->count; ++j) {
        char name[40];
        segment(name, r->ids[j]);
        TRY(read_file(db, name, r->ids[j], NULL, NULL, NULL, NULL));
    }
    db->catalog->macro_count = rec->count;
    memcpy(db->catalog->macros, rec->macros, sizeof(rec->macros));
    db->revision = r->high;
    for (int i = 0; i < db->catalog->n; ++i) dc_index_columns(db->catalog->entries[i].store);
    return TEAL_OK;
}

static teal_status load(dc_database *db) {
    struct dc_disk *disk = db->disk;
    record slots[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        record *slot = slots + i;
        teal_status rc = read_file(db, roots[i], 0, &slot->header, slot->macros, &slot->count, &slot->missing);
        if (rc && rc != TEAL_CORRUPT) return rc;
        if (rc || (slot->header.generation & 1) != i) slot->header = (root){0};
    }
    int chosen = slots[1].header.generation > slots[0].header.generation;
    const record *latest = slots + chosen, *previous = slots + !chosen;
    disk->current = latest->header;
    disk->prior = previous->header;
    if (!disk->current.generation) return TEAL_CORRUPT;
    bool intact = disk->current.generation == disk->prior.generation + 1 &&
                  (disk->prior.generation || previous->missing) && disk->current.high >= disk->prior.high;
    if (!intact && !db->options.read_only) return TEAL_CORRUPT;
    teal_status rc = restore(db, latest);
    if (rc == TEAL_CORRUPT && db->options.read_only && disk->prior.generation) {
        while (db->catalog->n) {
            int i = db->catalog->n - 1;
            dc_free_columns(db->catalog->entries[i].store);
            r_remove_source(db->catalog, (size_t)i);
        }
        rc = restore(db, previous);
    }
    if (rc || db->options.read_only) return rc;
    return recover_orphans(disk);
}

teal_status dc_disk_open(dc_database *db, const char *path, teal_error *e) {
    struct dc_disk *disk = calloc(1, sizeof(*disk));
    if (!disk) return TEAL_NO_MEMORY;
    db->disk = disk;
    disk->dir = -1;
    bool created = !db->options.read_only && mkdir(path, 0700) == 0;
    if (!created && !db->options.read_only && errno != EEXIST)
        return db_error(e, TEAL_IO, "cannot create catalog directory");
    disk->dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (disk->dir < 0) return db_error(e, TEAL_IO, "cannot open catalog directory");
    if (flock(disk->dir, (db->options.read_only ? LOCK_SH : LOCK_EX) | LOCK_NB))
        return db_error(e, TEAL_BUSY, "catalog lock unavailable");
    if (!created) {
        teal_status rc = load(db);
        if (rc == TEAL_CORRUPT)
            return db_error(e, rc, "damaged catalog, inspect a backup or reopen read-only for recovery");
        return rc;
    }
    int parent = openat(disk->dir, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) return TEAL_IO;
    teal_status rc = dc_disk_write(db, db->catalog);
    if (!rc && fsync(parent)) rc = TEAL_IO;
    close(parent);
    return rc;
}

void dc_disk_close(dc_database *db) {
    if (db->disk) {
        if (db->disk->dir >= 0) close(db->disk->dir);
        free(db->disk);
    }
}
