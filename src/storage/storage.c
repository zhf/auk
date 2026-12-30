#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include "storage.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

struct teal_db {
    pthread_mutex_t writer;
    pthread_mutex_t publication;
    teal_snapshot *current;
    int fd;
    bool writable;
    bool uncertain;
};

teal_status teal_file_length(int fd, uint64_t *out) {
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) return TEAL_IO;
    *out = (uint64_t)st.st_size;
    return TEAL_OK;
}

teal_status teal_sync_file(int fd) {
    if (fsync(fd)) return TEAL_IO;
#ifdef __APPLE__
    if (fcntl(fd, F_FULLFSYNC, 0)) return TEAL_IO;
#endif
    return TEAL_OK;
}

void teal_snapshot_release(teal_snapshot *s) {
    if (!s || atomic_fetch_sub(&s->refs, 1) != 1) return;
    teal_table_destroy(s->table);
    free(s->manifest);
    free(s);
}

const teal_table *teal_snapshot_table(const teal_snapshot *s) { return s ? s->table : NULL; }

teal_storage_info teal_snapshot_info(const teal_snapshot *s) { return s ? s->info : (teal_storage_info){0}; }

teal_status teal_db_snapshot(teal_db *db, teal_snapshot **out) {
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!db) return TEAL_INVALID;
    pthread_mutex_lock(&db->publication);
    teal_snapshot *s = db->current;
    if (atomic_load(&s->refs) < SIZE_MAX) {
        atomic_fetch_add(&s->refs, 1);
        *out = s;
    }
    pthread_mutex_unlock(&db->publication);
    return *out ? TEAL_OK : TEAL_RESOURCE_LIMIT;
}

void teal_db_close(teal_db *db) {
    if (!db) return;
    teal_snapshot_release(db->current);
    close(db->fd);
    pthread_mutex_destroy(&db->publication);
    pthread_mutex_destroy(&db->writer);
    free(db);
}

/* Takes ownership of the descriptor even on failure. */
static teal_status own_file(int fd, bool writable, teal_db **out, teal_error *error) {
    if (flock(fd, LOCK_EX | LOCK_NB)) {
        teal_status rc = errno == EWOULDBLOCK ? TEAL_BUSY : TEAL_IO;
        close(fd);
        return db_error(error, rc, "cannot acquire exclusive file lock");
    }
    teal_db *db = calloc(1, sizeof(*db));
    if (!db) {
        close(fd);
        return TEAL_NO_MEMORY;
    }
    db->fd = fd;
    db->writable = writable;
    int rc = pthread_mutex_init(&db->writer, NULL);
    if (!rc) {
        rc = pthread_mutex_init(&db->publication, NULL);
        if (rc) pthread_mutex_destroy(&db->writer);
    }
    if (rc) {
        close(fd);
        free(db);
        return db_error(error, TEAL_IO, "mutex initialization failed");
    }
    *out = db;
    return TEAL_OK;
}

static teal_status open_mode(const char *path, bool writable, bool streaming, teal_db **out, teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!path || !*path) return TEAL_INVALID;
    int fd = open(path, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return db_error(error, TEAL_IO, "cannot open database file");
    teal_db *db = NULL;
    teal_status rc = own_file(fd, writable, &db, error);
    if (rc == TEAL_OK) rc = teal_restore(fd, streaming, &db->current, error);
    if (rc != TEAL_OK) teal_db_close(db);
    else *out = db;
    return rc;
}

teal_status teal_db_open(const char *path, bool writable, teal_db **out, teal_error *error) {
    return open_mode(path, writable, false, out, error);
}

/* A catalog reader holds the file lock and validated manifest. Only its
 * per-scan segment buffers are mutable. It never exposes a partial table. */
teal_status teal_open_reader(const char *path, teal_db **db, teal_storage_info *info, teal_error *error) {
    teal_status rc = open_mode(path, false, true, db, error);
    if (rc == TEAL_OK) *info = (*db)->current->info;
    return rc;
}

teal_status teal_visit_reader(const teal_db *db, teal_visit_segment visit, void *state) {
    return teal_read_segments(db->fd, db->current, true, visit, state);
}

static int parent_dir(char *copy) {
    char *slash = strrchr(copy, '/');
    if (!slash) return open(".", O_RDONLY | O_CLOEXEC);
    slash[slash == copy ? 1 : 0] = 0;
    return open(copy, O_RDONLY | O_CLOEXEC);
}

/* Stage in the destination directory. link() publishes only a complete file
 * and fails atomically if another creator already owns that name. */
teal_status teal_db_create(const char *path, const teal_table *initial, size_t block_rows, teal_db **out,
                           teal_error *error) {
    return teal_db_create_typed(path, initial, TEAL_BIGINT, block_rows, out, error);
}

teal_status teal_db_create_typed(const char *path, const teal_table *initial, teal_type type, size_t block_rows,
                                 teal_db **out, teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!path || !*path || !block_rows || block_rows > TEAL_MAX_BLOCK_ROWS) return TEAL_INVALID;
    if (type < TEAL_BIGINT || type > TEAL_TIMESTAMP) return TEAL_INVALID;
    if (initial && teal_table_amount_type(initial) != type)
        return db_error(error, TEAL_INCOMPATIBLE, "input does not match database schema");
    size_t n = strlen(path);
    const char suffix[] = ".tmp.XXXXXX";
    if (n > SIZE_MAX - sizeof(suffix)) return TEAL_INVALID;
    char *tmp = malloc(n + sizeof(suffix));
    if (!tmp) return TEAL_NO_MEMORY;
    memcpy(tmp, path, n + 1);
    int dir = parent_dir(tmp);
    memcpy(tmp, path, n);
    memcpy(tmp + n, suffix, sizeof(suffix));
    int fd = dir < 0 ? -1 : mkstemp(tmp);
    if (fd < 0) {
        if (dir >= 0) close(dir);
        free(tmp);
        return db_error(error, TEAL_IO, "cannot create staging file");
    }
    teal_db *db = NULL;
    teal_status rc = own_file(fd, true, &db, error);
    if (rc == TEAL_OK && (fcntl(fd, F_SETFD, FD_CLOEXEC) || ftruncate(fd, TEAL_DATA_START)))
        rc = db_error(error, TEAL_IO, "cannot initialize root slots");
    if (rc == TEAL_OK) rc = teal_commit(fd, NULL, initial, block_rows, type, &db->current, error);
    /* A staging failure cannot have changed the destination. */
    if (rc == TEAL_COMMIT_UNKNOWN) rc = db_error(error, TEAL_IO, "staging file flush failed");
    if (rc == TEAL_OK) {
        /* Reopen the committed representation before exposing its name. */
        teal_snapshot_release(db->current);
        db->current = NULL;
        rc = teal_restore(fd, false, &db->current, error);
    }
    if (rc == TEAL_OK) {
        if (teal_storage_fault("before_link") || link(tmp, path)) {
            rc = db_error(error, errno == EEXIST ? TEAL_EXISTS : TEAL_IO, "cannot publish new file");
        }
    }
    int removed = unlink(tmp);
    if (rc == TEAL_OK &&
        (removed || teal_storage_fault("directory_sync") || fsync(dir) || teal_sync_file(fd) != TEAL_OK))
        rc = db_error(error, TEAL_COMMIT_UNKNOWN, "cannot finalize directory entry");
    close(dir);
    free(tmp);
    if (rc == TEAL_OK) *out = db;
    else teal_db_close(db);
    return rc;
}

teal_status teal_db_append(teal_db *db, const teal_table *batch, teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!db || !batch) return TEAL_INVALID;
    pthread_mutex_lock(&db->writer);
    teal_status rc;
    if (!db->writable) rc = TEAL_READ_ONLY;
    else if (db->uncertain) rc = TEAL_COMMIT_UNKNOWN;
    else {
        teal_snapshot *next = NULL;
        teal_snapshot *previous = db->current;
        rc = teal_commit(db->fd, previous, batch, previous->info.block_rows, previous->info.amount_type, &next,
                         error);
        if (rc == TEAL_OK) {
            pthread_mutex_lock(&db->publication);
            db->current = next;
            pthread_mutex_unlock(&db->publication);
            teal_snapshot_release(previous);
        } else if (rc == TEAL_COMMIT_UNKNOWN) db->uncertain = true;
    }
    pthread_mutex_unlock(&db->writer);
    return rc;
}

teal_status teal_db_compact(teal_db *db, const char *destination, teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!db || !destination) return TEAL_INVALID;
    pthread_mutex_lock(&db->writer);
    teal_db *copy = NULL;
    teal_status rc = db->uncertain ? TEAL_COMMIT_UNKNOWN
                                   : teal_db_create_typed(destination, teal_snapshot_table(db->current),
                                                          db->current->info.amount_type,
                                                          db->current->info.block_rows, &copy, error);
    teal_db_close(copy);
    pthread_mutex_unlock(&db->writer);
    return rc;
}
