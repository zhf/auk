#ifndef AUK_INPUT_H
#define AUK_INPUT_H

#include "auk.h"

typedef struct {
    int64_t *values;
    uint8_t *validity;
} column_storage;

struct auk_input {
    column_storage columns[2];
    size_t rows;
    size_t capacity;
    auk_table *table;
    void *texts;
};

uint32_t auk_crc32(const uint8_t *bytes, size_t length);
auk_status auk_input_reserve(auk_input *input, size_t rows);
auk_status auk_index_input(auk_input *input, size_t block_rows);

#endif
