#include "input.h"

#include <pthread.h>

/* Reflected CRC-32 for both native records and Parquet pages. Each successive
 * table advances the checksum of one byte by one more zero byte. */
static uint32_t crc[8][256];
static pthread_once_t initialized = PTHREAD_ONCE_INIT;

static void init_crc(void) {
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t v = i;
        for (unsigned j = 0; j < 8; ++j) v = (v >> 1) ^ ((v & 1) ? UINT32_C(0xedb88320) : 0);
        crc[0][i] = v;
    }
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t v = crc[0][i];
        for (unsigned k = 1; k < 8; ++k) {
            v = (v >> 8) ^ crc[0][v & 255];
            crc[k][i] = v;
        }
    }
}

uint32_t teal_crc32(const uint8_t *p, size_t n) {
    pthread_once(&initialized, init_crc);
    uint32_t c = UINT32_MAX;
    while (n >= 8) {
        c = crc[7][(uint8_t)c ^ p[0]] ^ crc[6][(uint8_t)(c >> 8) ^ p[1]] ^ crc[5][(uint8_t)(c >> 16) ^ p[2]] ^
            crc[4][(c >> 24) ^ p[3]] ^ crc[3][p[4]] ^ crc[2][p[5]] ^ crc[1][p[6]] ^ crc[0][p[7]];
        p += 8;
        n -= 8;
    }
    for (size_t i = 0; i < n; ++i) c = (c >> 8) ^ crc[0][(uint8_t)c ^ p[i]];
    return ~c;
}
