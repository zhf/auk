#ifndef TEAL_ARROW_H
#define TEAL_ARROW_H
#include "teal_catalog.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Arrow C Data and Stream ABI declarations. Applications using Arrow's own
 * headers can include arrow/c/abi.h before this header. */
#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE
#define ARROW_FLAG_DICTIONARY_ORDERED 1
#define ARROW_FLAG_NULLABLE 2
#define ARROW_FLAG_MAP_KEYS_SORTED 4
struct ArrowSchema {
    const char *format, *name, *metadata;
    int64_t flags, n_children;
    struct ArrowSchema **children, *dictionary;
    void (*release)(struct ArrowSchema *);
    void *private_data;
};
struct ArrowArray {
    int64_t length, null_count, offset, n_buffers, n_children;
    const void **buffers;
    struct ArrowArray **children, *dictionary;
    void (*release)(struct ArrowArray *);
    void *private_data;
};
#endif
#ifndef ARROW_C_STREAM_INTERFACE
#define ARROW_C_STREAM_INTERFACE
struct ArrowArrayStream {
    int (*get_schema)(struct ArrowArrayStream *, struct ArrowSchema *);
    int (*get_next)(struct ArrowArrayStream *, struct ArrowArray *);
    const char *(*get_last_error)(struct ArrowArrayStream *);
    void (*release)(struct ArrowArrayStream *);
    void *private_data;
};
#endif
/* Ownership of output passes to the stream on success. Each returned batch
 * owns its buffers independently of the stream. */
teal_status teal_output_stream(teal_output *output, size_t batch_rows, struct ArrowArrayStream *stream);
#ifdef __cplusplus
}
#endif
#endif
