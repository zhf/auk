#ifndef AUK_STREAM_H
#define AUK_STREAM_H

#include "input.h"
#include "internal.h"

static inline auk_status emit_input(const auk_input *input, auk_emit emit, void *state) {
    if (!input->rows) return AUK_OK;
    const column_storage *cols = input->columns;
    return emit(state, (auk_column){cols[0].values, cols[0].validity},
                (auk_column){cols[1].values, cols[1].validity}, input->rows);
}

auk_status auk_scan_csv(const char *path, auk_type type, auk_emit emit, void *state, auk_error *error);
auk_status auk_scan_parquet(const char *path, const int64_t *filter, auk_emit emit, void *state,
                              auk_error *error);

#endif
