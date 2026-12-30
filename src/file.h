#ifndef AUK_FILE_H
#define AUK_FILE_H
#include "auk.h"
#include "agent/hooks.h"

/* Both snapshots and Parquet store little-endian integers in byte spans. */
static inline uint32_t auk_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint64_t auk_le64(const uint8_t *p) { return auk_le32(p) | (uint64_t)auk_le32(p + 4) << 32; }

auk_status auk_reserve_bytes(uint8_t **buffer, size_t *capacity, size_t bytes);
int auk_temp_file(void);
auk_status auk_read_at(int fd, uint64_t offset, void *dst, size_t length);
auk_status auk_write_at(int fd, uint64_t offset, const void *src, size_t length);
#endif
