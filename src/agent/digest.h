#ifndef AUK_DIGEST_H
#define AUK_DIGEST_H
#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint64_t length;
    uint32_t state[8];
    uint8_t block[64];
} ag_digest;
void ag_sha_init(ag_digest *);
void ag_sha_add(ag_digest *, const void *, size_t);
void ag_sha_end(ag_digest *, char hex[65]);
void ag_sha(const void *, size_t, char hex[65]);
#endif
