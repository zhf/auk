#ifndef TEAL_COMMANDS_H
#define TEAL_COMMANDS_H

#include "teal.h"
#include "integer.h"
#include <string.h>

static inline bool cli_bytes(const char *s, size_t *out) {
    int64_t n;
    if (!teal_parse_i64(s, strlen(s), &n) || n <= 0 || (uint64_t)n > SIZE_MAX) return false;
    *out = (size_t)n;
    return true;
}

typedef struct {
    teal_input *input;
    teal_disk_lookup *disk;
    teal_db *db;
    teal_snapshot *snapshot;
    const teal_table *table;
} cli_source;

bool cli_type(const char *name, teal_type *type);
bool cli_print_text(const char *s, size_t n);
bool cli_print_value(int64_t slot, teal_type type);
bool cli_format(const char *format);
teal_status cli_load(const char *path, const char *format, teal_type type, cli_source *source, teal_error *error);
const char *cli_input_format(const char *path, const char *format);
void cli_release(cli_source *source);
void cli_diagnostic(teal_status rc, const char *path, const teal_error *error);
int cli_storage(int argc, char **argv);

#endif
