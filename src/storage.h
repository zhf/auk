#ifndef TEAL_STORAGE_H
#define TEAL_STORAGE_H

#include "input.h"
#include "file.h"

#include <stdatomic.h>

struct teal_snapshot {
    atomic_size_t refs;
    teal_storage_info info;
    teal_table *table;
    uint8_t *manifest;
    uint64_t manifest_offset;
};

enum {
    TEAL_ROOT_BYTES = 4096,
    TEAL_DATA_START = 2 * TEAL_ROOT_BYTES,
    TEAL_MAX_BLOCK_ROWS = 131072,
    TEAL_MAX_ROWS = 16777216,
    TEAL_MAX_SEGMENTS = 1048576
};

static inline teal_status db_error(teal_error *error, teal_status rc, const char *message) {
    if (error) *error = (teal_error){.message = message};
    return rc;
}

/* Test binaries supply fail and crash points. The production build has
 * neither a runtime switch nor a dependency on the fault driver. */
#ifdef TEAL_STORAGE_TEST
int teal_storage_fault(const char *stage);
#else
static inline int teal_storage_fault(const char *stage) {
    (void)stage;
    return 0;
}
#endif

teal_status teal_sync_file(int fd);
teal_status teal_file_length(int fd, uint64_t *out);
typedef teal_status (*teal_visit_segment)(void *state, const teal_table *table);
teal_status teal_restore(int fd, bool streaming, teal_snapshot **out, teal_error *error);
teal_status teal_read_segments(int fd, const teal_snapshot *s, bool streaming, teal_visit_segment visit,
                               void *state);
teal_status teal_open_reader(const char *path, teal_db **db, teal_storage_info *info, teal_error *error);
teal_status teal_visit_reader(const teal_db *db, teal_visit_segment visit, void *state);
teal_status teal_commit(int fd, const teal_snapshot *previous, const teal_table *batch, size_t block_rows,
                        teal_type type, teal_snapshot **out, teal_error *error);

#endif
