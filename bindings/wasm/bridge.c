/* One catalog per dedicated worker. Only the worker sees Wasm pointers. */
#include "adapter.h"
#include "auk_arrow.h"
#include <emscripten.h>

typedef struct {
    struct ArrowArrayStream stream;
    struct ArrowArray batch;
} cursor;

static auk_catalog *catalog;
static dc_database columns;
static unsigned partitions;

EM_JS(void, report, (int code, const char *category, const char *message, size_t offset, size_t row, size_t field), {
    Module['failure'] = {code, category: UTF8ToString(category), message: UTF8ToString(message),
                         offset, row, field};
});

static void *fail(auk_status rc, const auk_error *e) {
    const auk_error empty = {0};
    if (!e) e = &empty;
    report(rc, auk_catalog_error_class(rc), e->message ? e->message : auk_status_string(rc),
           e->offset, e->row, e->field);
    return NULL;
}

EMSCRIPTEN_KEEPALIVE int web_init(unsigned threads, size_t cache_bytes) {
    auk_status rc = auk_catalog_create(&catalog);
    if (rc) {
        fail(rc, NULL);
        return 0;
    }
    catalog->workers = threads;
    columns.catalog = catalog;
    columns.memory.max = cache_bytes;
    return 1;
}

EMSCRIPTEN_KEEPALIVE void web_shutdown(void) {
    for (int i = 0; i < catalog->n; i++) dc_free_columns(catalog->entries[i].store);
    auk_catalog_destroy(catalog);
    catalog = NULL;
}

static auk_status append(void *store, const cell *row) { return dc_bulk_row(store, row, NULL); }

static void parallel(unsigned n, void *(*fn)(void *), void *jobs, size_t stride) {
    if (n > partitions) partitions = n;
    dc_parallel(n, fn, jobs, stride);
}

/* Use Auk's resident column provider. Publish only after a complete,
 * validated scan. Failed imports leave the registered file queryable. */
EMSCRIPTEN_KEEPALIVE int web_cache(const char *name) {
    source *s = r_find(catalog, name);
    if (!s) {
        fail(AUK_BINDING, NULL);
        return 0;
    }
    if (s->kind == R_STORED) return 1;
    column_store *store = dc_new_store(&columns, &s->spec.schema);
    auk_error e = {0};
    auk_status rc = store ? r_scan(s, append, store, &e, NULL) : AUK_NO_MEMORY;
    if (rc) {
        dc_free_columns(store);
        fail(rc, &e);
        return 0;
    }
    dc_seal_block(store);
    s->kind = R_STORED;
    s->store = store;
    s->rows = store->n;
    s->scan_columns = dc_scan;
    s->parallel = parallel;
    return 1;
}

EMSCRIPTEN_KEEPALIVE int web_file(const char *name, const char *path, const char *schema) {
    auk_error e = {0};
    auk_status rc = auk_catalog_file(catalog, name, path, schema, &e);
    if (rc) fail(rc, &e);
    return !rc;
}

EM_JS(void, attached, (const char *name), { Module['attached'].push(UTF8ToString(name)); });

EMSCRIPTEN_KEEPALIVE int web_attach(const char *alias, const char *path) {
    int before = catalog->n;
    auk_error e = {0};
    auk_status rc = auk_catalog_attach_duckdb(catalog, path, alias, &e);
    if (rc) fail(rc, &e);
    else for (int i = before; i < catalog->n; ++i) attached(catalog->entries[i].spec.name);
    return !rc;
}

EMSCRIPTEN_KEEPALIVE auk_program *web_prepare(const char *sql, const char **spec, unsigned count) {
    if (count > R_PARAMS) return fail(AUK_ARGUMENT_COUNT, NULL);
    auk_dtype types[R_PARAMS];
    for (unsigned i = 0; i < count; i++) {
        auk_status rc = auk_dtype_parse(spec[i], types + i);
        if (rc) return fail(rc, NULL);
    }
    auk_program *p = NULL;
    auk_error e = {0};
    auk_status rc = auk_compile(catalog, sql, types, count, &p, &e);
    return rc ? fail(rc, &e) : p;
}

EMSCRIPTEN_KEEPALIVE void web_finalize(auk_program *p) { auk_program_destroy(p); }

EMSCRIPTEN_KEEPALIVE void web_release(cursor *c) {
    if (c->batch.release) c->batch.release(&c->batch);
    c->stream.release(&c->stream);
    free(c);
}

EM_JS(void, describe, (const char *name, const char *format, const char *type), {
    Module['fields'].push({name: UTF8ToString(name), format: UTF8ToString(format), type: UTF8ToString(type)});
});

EM_JS(void, metrics, (double scanned, double skipped, double runs, double written, double joinBytes,
                     double peakBytes, unsigned partitions, size_t cachedBytes), {
    Module['stats'] = {scanned, skipped, runs, written, joinBytes, peakBytes, partitions, cachedBytes};
});

EMSCRIPTEN_KEEPALIVE cursor *web_run(const auk_program *p, const char **values, unsigned count,
                                     unsigned batch, size_t budget, int spill, int no_prune) {
    if (count != p->params) return fail(AUK_ARGUMENT_COUNT, NULL);
    auk_datum args[R_PARAMS];
    for (unsigned i = 0; i < count; i++) {
        auk_status rc = auk_datum_parse(p->args[i], values[i], args + i);
        if (rc) return fail(rc, NULL);
    }
    auk_run_options options = {.max_bytes = budget, .spill = spill, .no_prune = no_prune};
    auk_output *out = NULL;
    auk_error e = {0};
    partitions = 1;
    auk_status rc = auk_run(catalog, p, args, count, &options, &out, &e);
    if (rc) return fail(rc, &e);

    cursor *c = calloc(1, sizeof(*c));
    rc = c ? auk_output_stream(out, batch, &c->stream) : AUK_NO_MEMORY;
    if (rc) {
        auk_output_destroy(out);
        free(c);
        return fail(rc, NULL);
    }
    struct ArrowSchema schema = {0};
    if (c->stream.get_schema(&c->stream, &schema)) {
        web_release(c);
        return fail(AUK_NO_MEMORY, NULL);
    }
    const auk_schema *result = auk_output_schema(out);
    for (unsigned i = 0; i < result->count; ++i) {
        char label[32];
        describe(schema.children[i]->name, schema.children[i]->format, r_type_name(result->fields[i].type, label));
    }
    schema.release(&schema);
    auk_run_stats s = auk_output_stats(out);
    metrics(s.scanned, s.skipped, s.runs, s.written, s.join_bytes, s.peak_bytes, partitions, columns.memory.used);
    return c;
}

/* Exported Arrow buffers are borrowed until the next fetch or release.
 * The worker copies only their used bytes before transferring ownership. */
EMSCRIPTEN_KEEPALIVE int web_next(cursor *c) {
    if (c->batch.release) c->batch.release(&c->batch);
    if (c->stream.get_next(&c->stream, &c->batch)) {
        const char *msg = c->stream.get_last_error(&c->stream);
        report(AUK_IO, "Arrow stream", msg ? msg : "cannot read result", 0, 0, 0);
        return -1;
    }
    return c->batch.release ? (int)c->batch.length : 0;
}

EMSCRIPTEN_KEEPALIVE const void *web_buffer(const cursor *c, unsigned column, unsigned index) {
    return c->batch.children[column]->buffers[index];
}

EMSCRIPTEN_KEEPALIVE int web_nulls(const cursor *c, unsigned column) {
    return (int)c->batch.children[column]->null_count;
}
