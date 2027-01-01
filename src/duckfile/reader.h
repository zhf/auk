#ifndef AUK_DUCKFILE_H
#define AUK_DUCKFILE_H
#include "catalog.h"
#include <sys/stat.h>

enum { DF_HEADER = 4096, DF_START = 3 * DF_HEADER, DF_MAX_ROWS = 1048576, DF_MAX_META = 64 * 1024 * 1024 };
enum { DF_GROUP_BYTES = 256 * 1024 * 1024 };
/* On-disk compression IDs. Other encodings must be rejected explicitly. */
enum {
    DF_PLAIN = 1, DF_CONSTANT = 2, DF_RLE = 3, DF_DICT = 4, DF_BITPACK = 6, DF_FSST = 7,
    DF_ALP = 10, DF_ALPRD = 11, DF_ROARING = 13, DF_EMBEDDED = 14, DF_DICT_FSST = 15
};
typedef struct {
    int fd;
    unsigned version, refs;
    uint32_t block;
    uint64_t blocks;
    struct stat original;
    char *path;
    struct df_pin *pin;
} df_file;

typedef struct {
    uint64_t page;
    uint32_t offset;
} df_pointer;

typedef struct {
    uint64_t start;
    uint32_t count;
    df_pointer columns[AUK_FIELDS];
    uint8_t *deleted;
} df_group;

struct df_table {
    df_file *file;
    size_t count;
    df_group *groups;
    uint8_t widths[AUK_FIELDS];
};

typedef struct {
    uint64_t block, min, max;
    uint32_t offset, bytes, count, codec;
    bool has_null, has_value, bounds;
} df_segment;

typedef struct {
    df_file *file;
    uint8_t *data;
    uint64_t loaded;
    auk_status status;
    const char *message;
} df_reader;

typedef struct {
    df_reader *reader;
    df_pointer ptr;
    size_t consumed;
    uint16_t pending;
} df_stream;

typedef struct df_buffer {
    struct df_buffer *next;
    uint8_t data[];
} df_buffer;

typedef struct {
    df_reader meta, data;
    df_buffer *strings;
    size_t remaining;
} df_scan;

void df_fail(df_reader *, auk_status, const char *);
const uint8_t *df_block(df_reader *, uint64_t);
bool df_check_file(df_file *);
bool df_field(df_stream *, unsigned);
void df_need(df_stream *, unsigned);
void df_end(df_stream *);
uint64_t df_uint(df_stream *);
uint32_t df_limit(df_stream *, uint32_t);
df_pointer df_pointer_read(df_stream *);
void df_stats(df_stream *, dtype, unsigned, df_segment *);
auk_status df_decode(df_scan *, const df_segment *, dtype, unsigned, cell *);
auk_status df_validity(df_scan *, const df_segment *, cell *);
#endif
