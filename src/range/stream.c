#include "disk_join.h"
#include "stream.h"
#include "spill.h"

typedef struct {
    const char *path;
    const int64_t *bounds;
    teal_error *error;
    teal_file_format format;
    teal_type type;
} file_source;

static teal_status read_file(void *source, teal_emit emit, void *state) {
    file_source *file = source;
    if (file->format == TEAL_CSV) return teal_scan_csv(file->path, file->type, emit, state, file->error);
    return teal_scan_parquet(file->path, file->bounds, emit, state, file->error);
}

static teal_status run_file(const char *path, const teal_file_options *options, const char *sql, size_t length,
                            const int64_t *values, size_t count, teal_rows *out, teal_error *error,
                            teal_cursor *cursor) {
    if (error) *error = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = (teal_rows){0};
    if (!path || !options || !sql || (count && !values) ||
        (options->format != TEAL_CSV && options->format != TEAL_PARQUET))
        return TEAL_INVALID;
    if (options->amount_type < TEAL_BIGINT || options->amount_type > TEAL_TIMESTAMP ||
        (options->format != TEAL_CSV && options->amount_type != TEAL_BIGINT))
        return TEAL_INVALID;
    const teal_table schema = {.amount_type = options->amount_type};
    teal_statement *s = NULL;
    teal_status rc = teal_prepare_ex(&schema, options->lookup, options->dialect, sql, length, &s, error);
    if (rc != TEAL_OK) return rc;
    file_source file = {.path = path, .format = options->format, .error = error, .type = options->amount_type};
    if (options->parquet_pushdown) {
        if (options->format != TEAL_PARQUET || options->lookup || !s->filtered) {
            if (error) error->message = "pushdown requires a single Parquet input with an event_id range";
            rc = TEAL_INVALID;
        } else {
            file.bounds = count >= 2 ? values : s->bounds;
        }
    }
    if (rc == TEAL_OK)
        rc = teal_execute_source(s, values, count, options->prune, options->max_bytes, read_file, &file, out,
                                 cursor);
    teal_release(s);
    return rc;
}

teal_status teal_query_file(const char *path, const teal_file_options *options, const char *sql, size_t length,
                            const int64_t *values, size_t count, teal_rows *out, teal_error *error) {
    return run_file(path, options, sql, length, values, count, out, error, NULL);
}

teal_status teal_query_file_cursor(const char *path, const teal_file_options *options, const char *sql,
                                   size_t length, const int64_t *values, size_t count, teal_cursor **out,
                                   teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = NULL;
    teal_cursor *c = teal_cursor_create();
    if (!c) return TEAL_NO_MEMORY;
    teal_status rc = run_file(path, options, sql, length, values, count, &c->result, error, c);
    if (rc == TEAL_OK) *out = c;
    else teal_cursor_close(c);
    return rc;
}

teal_status teal_disk_lookup_open(const char *path, teal_file_format format, teal_type type,
                                  teal_disk_lookup **out, teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!path || type < TEAL_BIGINT || type > TEAL_TIMESTAMP || (format != TEAL_CSV && format != TEAL_PARQUET) ||
        (format == TEAL_PARQUET && type != TEAL_BIGINT))
        return TEAL_INVALID;
    teal_disk_lookup *d = NULL;
    teal_status rc = teal_disk_begin(type, &d);
    file_source file = {.path = path, .format = format, .type = type, .error = error};
    if (rc == TEAL_OK) rc = read_file(&file, teal_disk_add, d);
    if (rc == TEAL_OK) rc = teal_disk_finish(d);
    if (rc == TEAL_OK) *out = d;
    else teal_disk_lookup_destroy(d);
    return rc;
}
