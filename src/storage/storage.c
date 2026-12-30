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

struct auk_db {
    pthread_mutex_t writer;
    pthread_mutex_t publication;
    auk_snapshot *current;
    int fd;
    bool writable;
    bool uncertain;
};

auk_status auk_file_length(int fd, uint64_t *out) {
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) return AUK_IO;
    *out = (uint64_t)st.st_size;
    return AUK_OK;
}

auk_status auk_sync_file(int fd) {
    if (fsync(fd)) return AUK_IO;
#ifdef __APPLE__
    if (fcntl(fd, F_FULLFSYNC, 0)) return AUK_IO;
#endif
    return AUK_OK;
}

void auk_snapshot_release(auk_snapshot *s) {
    if (!s || atomic_fetch_sub(&s->refs, 1) != 1) return;
    auk_table_destroy(s->table);
    free(s->manifest);
    free(s);
}

const auk_table *auk_snapshot_table(const auk_snapshot *s) { return s ? s->table : NULL; }

auk_storage_info auk_snapshot_info(const auk_snapshot *s) { return s ? s->info : (auk_storage_info){0}; }

auk_status auk_db_snapshot(auk_db *db, auk_snapshot **out) {
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!db) return AUK_INVALID;
    pthread_mutex_lock(&db->publication);
    auk_snapshot *s = db->current;
    if (atomic_load(&s->refs) < SIZE_MAX) {
        atomic_fetch_add(&s->refs, 1);
        *out = s;
    }
    pthread_mutex_unlock(&db->publication);
    return *out ? AUK_OK : AUK_RESOURCE_LIMIT;
}

void auk_db_close(auk_db *db) {
    if (!db) return;
    auk_snapshot_release(db->current);
    close(db->fd);
    pthread_mutex_destroy(&db->publication);
    pthread_mutex_destroy(&db->writer);
    free(db);
}

/* Takes ownership of the descriptor even on failure. */
static auk_status own_file(int fd, bool writable, auk_db **out, auk_error *error) {
    if (flock(fd, LOCK_EX | LOCK_NB)) {
        auk_status rc = errno == EWOULDBLOCK ? AUK_BUSY : AUK_IO;
        close(fd);
        return db_error(error, rc, "cannot acquire exclusive file lock");
    }
    auk_db *db = calloc(1, sizeof(*db));
    if (!db) {
        close(fd);
        return AUK_NO_MEMORY;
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
        return db_error(error, AUK_IO, "mutex initialization failed");
    }
    *out = db;
    return AUK_OK;
}

static auk_status open_mode(const char *path, bool writable, bool streaming, auk_db **out, auk_error *error) {
    if (error) *error = (auk_error){0};
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!path || !*path) return AUK_INVALID;
    int fd = open(path, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return db_error(error, AUK_IO, "cannot open database file");
    auk_db *db = NULL;
    auk_status rc = own_file(fd, writable, &db, error);
    if (rc == AUK_OK) rc = auk_restore(fd, streaming, &db->current, error);
    if (rc != AUK_OK) auk_db_close(db);
    else *out = db;
    return rc;
}

auk_status auk_db_open(const char *path, bool writable, auk_db **out, auk_error *error) {
    return open_mode(path, writable, false, out, error);
}

/* A catalog reader holds the file lock and validated manifest. Only its
 * per-scan segment buffers are mutable. It never exposes a partial table. */
auk_status auk_open_reader(const char *path, auk_db **db, auk_storage_info *info, auk_error *error) {
    auk_status rc = open_mode(path, false, true, db, error);
    if (rc == AUK_OK) *info = (*db)->current->info;
    return rc;
}

auk_status auk_visit_reader(const auk_db *db, auk_visit_segment visit, void *state) {
    return auk_read_segments(db->fd, db->current, true, visit, state);
}

static int parent_dir(char *copy) {
    char *slash = strrchr(copy, '/');
    if (!slash) return open(".", O_RDONLY | O_CLOEXEC);
    slash[slash == copy ? 1 : 0] = 0;
    return open(copy, O_RDONLY | O_CLOEXEC);
}

/* Stage in the destination directory. link() publishes only a complete file
 * and fails atomically if another creator already owns that name. */
auk_status auk_db_create(const char *path, const auk_table *initial, size_t block_rows, auk_db **out,
                           auk_error *error) {
    return auk_db_create_typed(path, initial, AUK_BIGINT, block_rows, out, error);
}

auk_status auk_db_create_typed(const char *path, const auk_table *initial, auk_type type, size_t block_rows,
                                 auk_db **out, auk_error *error) {
    if (error) *error = (auk_error){0};
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!path || !*path || !block_rows || block_rows > AUK_MAX_BLOCK_ROWS) return AUK_INVALID;
    if (type < AUK_BIGINT || type > AUK_TIMESTAMP) return AUK_INVALID;
    if (initial && auk_table_amount_type(initial) != type)
        return db_error(error, AUK_INCOMPATIBLE, "input does not match database schema");
    size_t n = strlen(path);
    const char suffix[] = ".tmp.XXXXXX";
    if (n > SIZE_MAX - sizeof(suffix)) return AUK_INVALID;
    char *tmp = malloc(n + sizeof(suffix));
    if (!tmp) return AUK_NO_MEMORY;
    memcpy(tmp, path, n + 1);
    int dir = parent_dir(tmp);
    memcpy(tmp, path, n);
    memcpy(tmp + n, suffix, sizeof(suffix));
    int fd = dir < 0 ? -1 : mkstemp(tmp);
    if (fd < 0) {
        if (dir >= 0) close(dir);
        free(tmp);
        return db_error(error, AUK_IO, "cannot create staging file");
    }
    auk_db *db = NULL;
    auk_status rc = own_file(fd, true, &db, error);
    if (rc == AUK_OK && (fcntl(fd, F_SETFD, FD_CLOEXEC) || ftruncate(fd, AUK_DATA_START)))
        rc = db_error(error, AUK_IO, "cannot initialize root slots");
    if (rc == AUK_OK) rc = auk_commit(fd, NULL, initial, block_rows, type, &db->current, error);
    /* A staging failure cannot have changed the destination. */
    if (rc == AUK_COMMIT_UNKNOWN) rc = db_error(error, AUK_IO, "staging file flush failed");
    if (rc == AUK_OK) {
        /* Reopen the committed representation before exposing its name. */
        auk_snapshot_release(db->current);
        db->current = NULL;
        rc = auk_restore(fd, false, &db->current, error);
    }
    if (rc == AUK_OK) {
        if (auk_storage_fault("before_link") || link(tmp, path)) {
            rc = db_error(error, errno == EEXIST ? AUK_EXISTS : AUK_IO, "cannot publish new file");
        }
    }
    int removed = unlink(tmp);
    if (rc == AUK_OK &&
        (removed || auk_storage_fault("directory_sync") || fsync(dir) || auk_sync_file(fd) != AUK_OK))
        rc = db_error(error, AUK_COMMIT_UNKNOWN, "cannot finalize directory entry");
    close(dir);
    free(tmp);
    if (rc == AUK_OK) *out = db;
    else auk_db_close(db);
    return rc;
}

auk_status auk_db_append(auk_db *db, const auk_table *batch, auk_error *error) {
    if (error) *error = (auk_error){0};
    if (!db || !batch) return AUK_INVALID;
    pthread_mutex_lock(&db->writer);
    auk_status rc;
    if (!db->writable) rc = AUK_READ_ONLY;
    else if (db->uncertain) rc = AUK_COMMIT_UNKNOWN;
    else {
        auk_snapshot *next = NULL;
        auk_snapshot *previous = db->current;
        rc = auk_commit(db->fd, previous, batch, previous->info.block_rows, previous->info.amount_type, &next,
                         error);
        if (rc == AUK_OK) {
            pthread_mutex_lock(&db->publication);
            db->current = next;
            pthread_mutex_unlock(&db->publication);
            auk_snapshot_release(previous);
        } else if (rc == AUK_COMMIT_UNKNOWN) db->uncertain = true;
    }
    pthread_mutex_unlock(&db->writer);
    return rc;
}

auk_status auk_db_compact(auk_db *db, const char *destination, auk_error *error) {
    if (error) *error = (auk_error){0};
    if (!db || !destination) return AUK_INVALID;
    pthread_mutex_lock(&db->writer);
    auk_db *copy = NULL;
    auk_status rc = db->uncertain ? AUK_COMMIT_UNKNOWN
                                   : auk_db_create_typed(destination, auk_snapshot_table(db->current),
                                                          db->current->info.amount_type,
                                                          db->current->info.block_rows, &copy, error);
    auk_db_close(copy);
    pthread_mutex_unlock(&db->writer);
    return rc;
}
