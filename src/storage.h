#ifndef AUK_STORAGE_H
#define AUK_STORAGE_H

#include "input.h"
#include "file.h"

#include <stdatomic.h>

struct auk_snapshot {
    atomic_size_t refs;
    auk_storage_info info;
    auk_table *table;
    uint8_t *manifest;
    uint64_t manifest_offset;
};

enum {
    AUK_ROOT_BYTES = 4096,
    AUK_DATA_START = 2 * AUK_ROOT_BYTES,
    AUK_MAX_BLOCK_ROWS = 131072,
    AUK_MAX_ROWS = 16777216,
    AUK_MAX_SEGMENTS = 1048576
};

static inline auk_status db_error(auk_error *error, auk_status rc, const char *message) {
    if (error) *error = (auk_error){.message = message};
    return rc;
}

/* Test binaries supply fail and crash points. The production build has
 * neither a runtime switch nor a dependency on the fault driver. */
#ifdef AUK_STORAGE_TEST
int auk_storage_fault(const char *stage);
#else
static inline int auk_storage_fault(const char *stage) {
    (void)stage;
    return 0;
}
#endif

auk_status auk_sync_file(int fd);
auk_status auk_file_length(int fd, uint64_t *out);
typedef auk_status (*auk_visit_segment)(void *state, const auk_table *table);
auk_status auk_restore(int fd, bool streaming, auk_snapshot **out, auk_error *error);
auk_status auk_read_segments(int fd, const auk_snapshot *s, bool streaming, auk_visit_segment visit,
                               void *state);
auk_status auk_open_reader(const char *path, auk_db **db, auk_storage_info *info, auk_error *error);
auk_status auk_visit_reader(const auk_db *db, auk_visit_segment visit, void *state);
auk_status auk_commit(int fd, const auk_snapshot *previous, const auk_table *batch, size_t block_rows,
                        auk_type type, auk_snapshot **out, auk_error *error);

#endif
