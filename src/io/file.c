#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include "file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Callers validate format limits before requesting a byte count. Reuse
 * the largest allocation and preserve ownership on a failed resize. */
auk_status auk_reserve_bytes(uint8_t **buffer, size_t *capacity, size_t bytes) {
    if (bytes <= *capacity) return AUK_OK;
    uint8_t *p = realloc(*buffer, bytes);
    if (!p) return AUK_NO_MEMORY;
    *buffer = p;
    *capacity = bytes;
    return AUK_OK;
}

/* Scratch files contain only process-local records. They never become
 * database files. Unlink immediately so process death releases the storage. */
int auk_temp_file(void) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    const char suffix[] = "/auk-spill-XXXXXX";
    size_t n = strlen(dir);
    if (n > SIZE_MAX - sizeof(suffix)) return -1;
    char *path = malloc(n + sizeof(suffix));
    if (!path) return -1;
    memcpy(path, dir, n);
    memcpy(path + n, suffix, sizeof(suffix));
    int fd = mkstemp(path);
    if (fd >= 0 && (unlink(path) || fcntl(fd, F_SETFD, FD_CLOEXEC))) {
        close(fd);
        fd = -1;
    }
    free(path);
    return fd;
}

/* Position-independent I/O for shared snapshots, spill runs and disk joins.
 * Keep the two public signatures const-correct and distinguish EOF from I/O failure. */
static auk_status transfer(int fd, uint64_t pos, uint8_t *dst, const uint8_t *src, size_t n) {
    if (pos > INT64_MAX || n > INT64_MAX - pos) return AUK_RESOURCE_LIMIT;
    for (size_t done = 0; done < n;) {
        off_t at = (off_t)(pos + done);
        ssize_t k = src ? pwrite(fd, src + done, n - done, at) : pread(fd, dst + done, n - done, at);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return !k && !src ? AUK_CORRUPT : AUK_IO;
        done += (size_t)k;
    }
    return AUK_OK;
}

auk_status auk_read_at(int fd, uint64_t pos, void *dst, size_t n) { return transfer(fd, pos, dst, NULL, n); }
auk_status auk_write_at(int fd, uint64_t pos, const void *src, size_t n) {
#ifdef AUK_AGENT
    if (ag_active() && ag_scratch(n)) return AUK_RESOURCE_LIMIT;
#endif
    return transfer(fd, pos, NULL, src, n);
}
