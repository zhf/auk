#ifndef TEAL_DISK_JOIN_H
#define TEAL_DISK_JOIN_H

#include "internal.h"

typedef struct {
    uint64_t next;
    uint8_t *text;
    size_t capacity;
} teal_disk_probe;

teal_status teal_disk_begin(teal_type type, teal_disk_lookup **out);
teal_status teal_disk_add(void *lookup, teal_column ids, teal_column values, size_t rows);
teal_status teal_disk_finish(teal_disk_lookup *lookup);
teal_status teal_disk_from_table(const teal_table *t, teal_disk_lookup **out);
teal_status teal_disk_match(const teal_disk_lookup *lookup, teal_disk_probe *probe, int64_t key, bool first,
                            bool *found, int64_t *value, bool *missing);

#endif
