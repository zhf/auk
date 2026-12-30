#ifndef TEAL_SPILL_H
#define TEAL_SPILL_H

#include "internal.h"
#include "file.h"

typedef struct {
    teal_total total;
    int64_t key;
    bool key_null;
} teal_group;

typedef struct {
    int fd;
    uint64_t length;
    size_t runs;
} spill_file;

struct teal_cursor {
    teal_rows result;
    spill_file file;
    uint64_t written;
    uint64_t join_bytes;
    size_t initial_runs;
    size_t position;
    uint64_t offset;
    void *read_texts;
    bool variable;
};

teal_status teal_spill_groups(teal_cursor *cursor, const teal_statement *s, teal_group *groups, size_t n);
teal_status teal_spill_rows(teal_cursor *cursor, const teal_row *rows, size_t n, bool sorted);
teal_status teal_merge_runs(teal_cursor *cursor, const teal_statement *s, int64_t threshold, size_t limit);
int teal_compare_rows(const teal_statement *s, const teal_row *a, const teal_row *b);
teal_status teal_group_output(const teal_statement *s, const teal_group *slot, int64_t threshold, teal_row *row,
                              bool *keep);
teal_cursor *teal_cursor_create(void);

#endif
