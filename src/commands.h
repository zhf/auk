#ifndef AUK_COMMANDS_H
#define AUK_COMMANDS_H

#include "auk.h"
#include "integer.h"
#include <string.h>

static inline bool cli_bytes(const char *s, size_t *out) {
    int64_t n;
    if (!auk_parse_i64(s, strlen(s), &n) || n <= 0 || (uint64_t)n > SIZE_MAX) return false;
    *out = (size_t)n;
    return true;
}

typedef struct {
    auk_input *input;
    auk_disk_lookup *disk;
    auk_db *db;
    auk_snapshot *snapshot;
    const auk_table *table;
} cli_source;

bool cli_type(const char *name, auk_type *type);
bool cli_print_text(const char *s, size_t n);
bool cli_print_value(int64_t slot, auk_type type);
bool cli_format(const char *format);
auk_status cli_load(const char *path, const char *format, auk_type type, cli_source *source, auk_error *error);
const char *cli_input_format(const char *path, const char *format);
void cli_release(cli_source *source);
void cli_diagnostic(auk_status rc, const char *path, const auk_error *error);
int cli_storage(int argc, char **argv);

#endif
