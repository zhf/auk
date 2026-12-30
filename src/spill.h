#ifndef AUK_SPILL_H
#define AUK_SPILL_H

#include "internal.h"
#include "file.h"

typedef struct {
    auk_total total;
    int64_t key;
    bool key_null;
} auk_group;

typedef struct {
    int fd;
    uint64_t length;
    size_t runs;
} spill_file;

struct auk_cursor {
    auk_rows result;
    spill_file file;
    uint64_t written;
    uint64_t join_bytes;
    size_t initial_runs;
    size_t position;
    uint64_t offset;
    void *read_texts;
    bool variable;
};

auk_status auk_spill_groups(auk_cursor *cursor, const auk_statement *s, auk_group *groups, size_t n);
auk_status auk_spill_rows(auk_cursor *cursor, const auk_row *rows, size_t n, bool sorted);
auk_status auk_merge_runs(auk_cursor *cursor, const auk_statement *s, int64_t threshold, size_t limit);
int auk_compare_rows(const auk_statement *s, const auk_row *a, const auk_row *b);
auk_status auk_group_output(const auk_statement *s, const auk_group *slot, int64_t threshold, auk_row *row,
                              bool *keep);
auk_cursor *auk_cursor_create(void);

#endif
