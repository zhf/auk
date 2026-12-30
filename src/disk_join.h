#ifndef AUK_DISK_JOIN_H
#define AUK_DISK_JOIN_H

#include "internal.h"

typedef struct {
    uint64_t next;
    uint8_t *text;
    size_t capacity;
} auk_disk_probe;

auk_status auk_disk_begin(auk_type type, auk_disk_lookup **out);
auk_status auk_disk_add(void *lookup, auk_column ids, auk_column values, size_t rows);
auk_status auk_disk_finish(auk_disk_lookup *lookup);
auk_status auk_disk_from_table(const auk_table *t, auk_disk_lookup **out);
auk_status auk_disk_match(const auk_disk_lookup *lookup, auk_disk_probe *probe, int64_t key, bool first,
                            bool *found, int64_t *value, bool *missing);

#endif
