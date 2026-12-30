#ifndef TEAL_STREAM_H
#define TEAL_STREAM_H

#include "input.h"
#include "internal.h"

static inline teal_status emit_input(const teal_input *input, teal_emit emit, void *state) {
    if (!input->rows) return TEAL_OK;
    const column_storage *cols = input->columns;
    return emit(state, (teal_column){cols[0].values, cols[0].validity},
                (teal_column){cols[1].values, cols[1].validity}, input->rows);
}

teal_status teal_scan_csv(const char *path, teal_type type, teal_emit emit, void *state, teal_error *error);
teal_status teal_scan_parquet(const char *path, const int64_t *filter, teal_emit emit, void *state,
                              teal_error *error);

#endif
