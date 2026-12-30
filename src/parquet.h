#ifndef TEAL_PARQUET_H
#define TEAL_PARQUET_H

#include "input.h"
#include "file.h"
#include "teal_catalog.h"

/* All spans borrow a single file buffer or a decompressed page. */
typedef struct {
    const uint8_t *p;
    size_t n;
} pq_span;

static inline bool pq_take(pq_span *s, size_t n, pq_span *out) {
    if (n > s->n) return false;
    if (out) *out = (pq_span){s->p, n};
    s->p += n;
    s->n -= n;
    return true;
}

/* Field numbers follow Apache parquet-format's parquet.thrift. Unknown
 * fields are skipped within their enclosing slice, without allocation. */
enum {
    PQ_TRUE = 1,
    PQ_FALSE,
    PQ_BYTE,
    PQ_I16,
    PQ_I32,
    PQ_I64,
    PQ_DOUBLE,
    PQ_BINARY,
    PQ_LIST,
    PQ_SET,
    PQ_MAP,
    PQ_STRUCT
};
typedef struct {
    pq_span value[16];
    uint8_t type[16];
} pq_record;

bool pq_varint(pq_span *s, uint64_t *out);
bool pq_read(pq_span *s, pq_record *out);
bool pq_subrecord(const pq_record *r, int id, pq_record *out);
bool pq_number(const pq_record *r, int id, int type, int64_t *out);
bool pq_size(const pq_record *r, int id, int type, size_t *out);
typedef struct {
    teal_dtype type;
    uint32_t physical, width;
    void **texts;
} pq_layout;
teal_status pq_decode_chunk(pq_span data, size_t data_offset, bool snappy, bool optional, column_storage *column,
                            size_t row, size_t count, const pq_layout *layout);

#endif
