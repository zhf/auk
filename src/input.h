#ifndef TEAL_INPUT_H
#define TEAL_INPUT_H

#include "teal.h"

typedef struct {
    int64_t *values;
    uint8_t *validity;
} column_storage;

struct teal_input {
    column_storage columns[2];
    size_t rows;
    size_t capacity;
    teal_table *table;
    void *texts;
};

uint32_t teal_crc32(const uint8_t *bytes, size_t length);
teal_status teal_input_reserve(teal_input *input, size_t rows);
teal_status teal_index_input(teal_input *input, size_t block_rows);

#endif
