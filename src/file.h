#ifndef TEAL_FILE_H
#define TEAL_FILE_H
#include "teal.h"

/* Both snapshots and Parquet store little-endian integers in byte spans. */
static inline uint32_t teal_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint64_t teal_le64(const uint8_t *p) { return teal_le32(p) | (uint64_t)teal_le32(p + 4) << 32; }

teal_status teal_reserve_bytes(uint8_t **buffer, size_t *capacity, size_t bytes);
int teal_temp_file(void);
teal_status teal_read_at(int fd, uint64_t offset, void *dst, size_t length);
teal_status teal_write_at(int fd, uint64_t offset, const void *src, size_t length);
#endif
