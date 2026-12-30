#include "disk_join.h"
#include "stream.h"
#include "spill.h"

typedef struct {
    const char *path;
    const int64_t *bounds;
    auk_error *error;
    auk_file_format format;
    auk_type type;
} file_source;

static auk_status read_file(void *source, auk_emit emit, void *state) {
    file_source *file = source;
    if (file->format == AUK_CSV) return auk_scan_csv(file->path, file->type, emit, state, file->error);
    return auk_scan_parquet(file->path, file->bounds, emit, state, file->error);
}

static auk_status run_file(const char *path, const auk_file_options *options, const char *sql, size_t length,
                            const int64_t *values, size_t count, auk_rows *out, auk_error *error,
                            auk_cursor *cursor) {
    if (error) *error = (auk_error){0};
    if (!out) return AUK_INVALID;
    *out = (auk_rows){0};
    if (!path || !options || !sql || (count && !values) ||
        (options->format != AUK_CSV && options->format != AUK_PARQUET))
        return AUK_INVALID;
    if (options->amount_type < AUK_BIGINT || options->amount_type > AUK_TIMESTAMP ||
        (options->format != AUK_CSV && options->amount_type != AUK_BIGINT))
        return AUK_INVALID;
    const auk_table schema = {.amount_type = options->amount_type};
    auk_statement *s = NULL;
    auk_status rc = auk_prepare_ex(&schema, options->lookup, options->dialect, sql, length, &s, error);
    if (rc != AUK_OK) return rc;
    file_source file = {.path = path, .format = options->format, .error = error, .type = options->amount_type};
    if (options->parquet_pushdown) {
        if (options->format != AUK_PARQUET || options->lookup || !s->filtered) {
            if (error) error->message = "pushdown requires a single Parquet input with an event_id range";
            rc = AUK_INVALID;
        } else {
            file.bounds = count >= 2 ? values : s->bounds;
        }
    }
    if (rc == AUK_OK)
        rc = auk_execute_source(s, values, count, options->prune, options->max_bytes, read_file, &file, out,
                                 cursor);
    auk_release(s);
    return rc;
}

auk_status auk_query_file(const char *path, const auk_file_options *options, const char *sql, size_t length,
                            const int64_t *values, size_t count, auk_rows *out, auk_error *error) {
    return run_file(path, options, sql, length, values, count, out, error, NULL);
}

auk_status auk_query_file_cursor(const char *path, const auk_file_options *options, const char *sql,
                                   size_t length, const int64_t *values, size_t count, auk_cursor **out,
                                   auk_error *error) {
    if (error) *error = (auk_error){0};
    if (!out) return AUK_INVALID;
    *out = NULL;
    auk_cursor *c = auk_cursor_create();
    if (!c) return AUK_NO_MEMORY;
    auk_status rc = run_file(path, options, sql, length, values, count, &c->result, error, c);
    if (rc == AUK_OK) *out = c;
    else auk_cursor_close(c);
    return rc;
}

auk_status auk_disk_lookup_open(const char *path, auk_file_format format, auk_type type,
                                  auk_disk_lookup **out, auk_error *error) {
    if (error) *error = (auk_error){0};
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!path || type < AUK_BIGINT || type > AUK_TIMESTAMP || (format != AUK_CSV && format != AUK_PARQUET) ||
        (format == AUK_PARQUET && type != AUK_BIGINT))
        return AUK_INVALID;
    auk_disk_lookup *d = NULL;
    auk_status rc = auk_disk_begin(type, &d);
    file_source file = {.path = path, .format = format, .type = type, .error = error};
    if (rc == AUK_OK) rc = read_file(&file, auk_disk_add, d);
    if (rc == AUK_OK) rc = auk_disk_finish(d);
    if (rc == AUK_OK) *out = d;
    else auk_disk_lookup_destroy(d);
    return rc;
}
