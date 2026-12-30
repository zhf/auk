#define NAPI_VERSION 8
#include <node_api.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "bridge.h"

/* No JS objects or borrowed JS buffers cross into engine work. */
typedef struct {
    napi_async_work work;
    napi_deferred deferred;
    napi_ref hold;
    auk_bridge_request request;
    auk_bridge_handle *out;
} job;

static const napi_type_tag handle_tag = {0xef1cb2b795c80072ULL, 0x61756b6462720100ULL};

static void release(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    auk_bridge_free(data);
}

static auk_bridge_handle *handle(napi_env env, napi_value value) {
    bool valid = false;
    void *p;
    if (napi_check_object_type_tag(env, value, &handle_tag, &valid) != napi_ok || !valid ||
        napi_get_value_external(env, value, &p) != napi_ok)
        return NULL;
    return p;
}

static char *copy(napi_env env, napi_value text) {
    size_t length, copied;
    if (napi_get_value_string_utf8(env, text, NULL, 0, &length) != napi_ok || length == SIZE_MAX) return NULL;
    char *p = malloc(length + 1);
    if (!p) return NULL;
    if (napi_get_value_string_utf8(env, text, p, length + 1, &copied) != napi_ok || copied != length ||
        memchr(p, 0, length)) {
        free(p);
        return NULL;
    }
    return p;
}

static napi_value str(napi_env env, const char *s) {
    napi_value value;
    return napi_create_string_utf8(env, s, NAPI_AUTO_LENGTH, &value) == napi_ok ? value : NULL;
}

static void worker(napi_env env, void *data) {
    (void)env;
    job *j = data;
    j->out = auk_bridge_run(&j->request);
}

static void cleanup(napi_env env, job *j) {
    if (j->work) napi_delete_async_work(env, j->work);
    if (j->hold) napi_delete_reference(env, j->hold);
    auk_bridge_clear(&j->request);
    free(j);
}

/* Return owned copies of the Arrow buffers. No record is converted to
 * strings or to a JS row during this transport. */
static napi_value arrow_batch(napi_env env, auk_bridge_handle *out) {
    struct ArrowArray *root = &out->as.batch.array;
    napi_value result, columns, n;
    if (!root->release) return napi_get_null(env, &result) == napi_ok ? result : NULL;
    if (napi_create_object(env, &result) != napi_ok ||
        napi_create_array_with_length(env, root->n_children, &columns) != napi_ok ||
        napi_create_uint32(env, (uint32_t)root->length, &n) != napi_ok ||
        napi_set_named_property(env, result, "length", n) != napi_ok ||
        napi_set_named_property(env, result, "columns", columns) != napi_ok)
        return NULL;
    for (unsigned i = 0; i < (unsigned)root->n_children; i++) {
        const struct ArrowArray *a = root->children[i];
        const struct ArrowSchema *s = out->as.batch.schema.children[i];
        napi_value column, buffers;
        if (napi_create_object(env, &column) != napi_ok || napi_set_element(env, columns, i, column) != napi_ok ||
            napi_set_named_property(env, column, "name", str(env, s->name)) != napi_ok ||
            napi_set_named_property(env, column, "format", str(env, s->format)) != napi_ok ||
            napi_create_array_with_length(env, a->n_buffers, &buffers) != napi_ok ||
            napi_set_named_property(env, column, "buffers", buffers) != napi_ok)
            return NULL;
        size_t len = (size_t)a->length, bits = (len + 7) / 8;
        char fmt = *s->format;
        size_t size = fmt == 'd'                                              ? 16
                      : fmt == 's'                                            ? 2
                      : fmt == 'i' || fmt == 'f' || !strcmp(s->format, "tdD") ? 4
                                                                              : 8;
        size_t bytes[] = {bits, fmt == 'u' ? 4 * (len + 1) : fmt == 'b' ? bits : len * size, 0};
        if (fmt == 'u') bytes[2] = ((const uint32_t *)a->buffers[1])[len];
        for (unsigned k = 0; k < (unsigned)a->n_buffers; k++) {
            napi_value buf;
            if (napi_create_buffer_copy(env, bytes[k], a->buffers[k], NULL, &buf) != napi_ok ||
                napi_set_element(env, buffers, k, buf) != napi_ok)
                return NULL;
        }
    }
    return result;
}

static void complete(napi_env env, napi_status status, void *data) {
    job *j = data;
    napi_value value = NULL;
    if (status == napi_ok && !j->request.error) {
        if (!j->out) napi_get_undefined(env, &value);
        else if (j->out->kind == AUK_BRIDGE_JSON || j->out->kind == AUK_BRIDGE_BATCH) {
            value = j->out->kind == AUK_BRIDGE_JSON ? str(env, j->out->as.json) : arrow_batch(env, j->out);
            auk_bridge_free(j->out);
            j->out = NULL;
        } else if (napi_create_external(env, j->out, release, NULL, &value) == napi_ok) {
            j->out = NULL;
            if (napi_type_tag_object(env, value, &handle_tag) != napi_ok) value = NULL;
        }
    }
    if (value) napi_resolve_deferred(env, j->deferred, value);
    else {
        auk_bridge_free(j->out);
        const char *text = j->request.error ? j->request.message : "native work interrupted";
        napi_value err, code;
        if (napi_create_error(env, NULL, str(env, text), &err) == napi_ok) {
            napi_create_int32(env, j->request.error, &code);
            napi_set_named_property(env, err, "code", code);
            napi_reject_deferred(env, j->deferred, err);
        }
    }
    cleanup(env, j);
}

static napi_value request(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4], promise;
    job *j = calloc(1, sizeof(*j));
    if (!j) {
        napi_throw_error(env, NULL, "out of memory");
        return NULL;
    }
    auk_bridge_request *r = &j->request;
    uint32_t count;
    if (napi_get_cb_info(env, info, &argc, args, NULL, NULL) != napi_ok || argc != 4 ||
        !(r->op = copy(env, args[0])) || !(r->text = copy(env, args[2])) ||
        napi_get_array_length(env, args[3], &count) != napi_ok ||
        count > (!strncmp(r->op, "agent.", 6) ? AUK_BRIDGE_OPTIONS : AUK_BRIDGE_MAX_ARGS))
        goto fail;
    if (strcmp(r->op, "open") && strncmp(r->op, "agent.", 6)) {
        r->parent = handle(env, args[1]);
        if (!r->parent || napi_create_reference(env, args[1], 1, &j->hold) != napi_ok) goto fail;
    }
    r->count = count;
    for (uint32_t i = 0; i < count; ++i) {
        auk_bridge_argument *a = r->args + i;
        napi_value entry, key, tag, val;
        char type[2];
        size_t n;
        if (napi_get_element(env, args[3], i, &entry) != napi_ok ||
            napi_get_element(env, entry, 0, &key) != napi_ok || napi_get_element(env, entry, 1, &tag) != napi_ok ||
            napi_get_element(env, entry, 2, &val) != napi_ok ||
            napi_get_value_string_utf8(env, tag, type, sizeof(type), &n) != napi_ok || n != 1 ||
            !(a->name = copy(env, key)) || !(a->value = copy(env, val)))
            goto fail;
        a->tag = type[0];
    }
    if (napi_create_async_work(env, NULL, str(env, "aukdb"), worker, complete, j, &j->work) != napi_ok ||
        napi_create_promise(env, &j->deferred, &promise) != napi_ok ||
        napi_queue_async_work(env, j->work) != napi_ok)
        goto fail;
    return promise;
fail:
    cleanup(env, j);
    napi_throw_type_error(env, NULL, "invalid request, embedded NUL or too many parameters");
    return NULL;
}

static napi_value cell(napi_env env, duckdb_result *r, idx_t col, idx_t row) {
    napi_value v = NULL;
    if (duckdb_value_is_null(r, col, row)) {
        napi_get_null(env, &v);
        return v;
    }
    switch (duckdb_column_type(r, col)) {
    case DUCKDB_TYPE_BOOLEAN: napi_get_boolean(env, duckdb_value_boolean(r, col, row), &v); break;
    case DUCKDB_TYPE_SMALLINT:
    case DUCKDB_TYPE_INTEGER: napi_create_int32(env, duckdb_value_int32(r, col, row), &v); break;
    case DUCKDB_TYPE_BIGINT: napi_create_bigint_int64(env, duckdb_value_int64(r, col, row), &v); break;
    case DUCKDB_TYPE_HUGEINT: {
        duckdb_hugeint h = duckdb_value_hugeint(r, col, row);
        uint64_t words[] = {h.lower, (uint64_t)h.upper};
        if (h.upper < 0) {
            words[0] = ~words[0] + 1;
            words[1] = ~words[1] + (words[0] == 0);
        }
        napi_create_bigint_words(env, h.upper < 0, 2, words, &v);
        break;
    }
    case DUCKDB_TYPE_FLOAT:
    case DUCKDB_TYPE_DOUBLE: napi_create_double(env, duckdb_value_double(r, col, row), &v); break;
    case DUCKDB_TYPE_VARCHAR: {
        duckdb_string text = duckdb_value_string_internal(r, col, row);
        if (text.data) napi_create_string_utf8(env, text.data, text.size, &v);
        break;
    }
    default: {
        duckdb_string text = duckdb_value_string(r, col, row);
        if (text.data) napi_create_string_utf8(env, text.data, text.size, &v);
        duckdb_free(text.data);
    }
    }
    return v;
}

static napi_value read_result(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3], out;
    if (napi_get_cb_info(env, info, &argc, args, NULL, NULL) != napi_ok || !(argc == 1 || argc == 3)) goto fail;
    auk_bridge_handle *h = handle(env, args[0]);
    if (!h || h->kind != AUK_BRIDGE_RESULT) goto fail;
    duckdb_result *r = &h->as.result;
    idx_t cols = duckdb_column_count(r), rows = duckdb_row_count(r);
    if (argc == 1) {
        napi_value names, types, size, changed;
        if (napi_create_object(env, &out) != napi_ok ||
            napi_create_array_with_length(env, cols, &names) != napi_ok ||
            napi_create_array_with_length(env, cols, &types) != napi_ok)
            goto fail;
        for (uint32_t i = 0; i < cols; ++i) {
            char buf[32];
            const char *type = auk_bridge_type(r, i, buf);
            if (!type || napi_set_element(env, names, i, str(env, duckdb_column_name(r, i))) != napi_ok ||
                napi_set_element(env, types, i, str(env, type)) != napi_ok)
                goto fail;
        }
        napi_create_int64(env, (int64_t)rows, &size);
        napi_create_bigint_uint64(env, duckdb_rows_changed(r), &changed);
        napi_set_named_property(env, out, "names", names);
        napi_set_named_property(env, out, "types", types);
        napi_set_named_property(env, out, "rowCount", size);
        napi_set_named_property(env, out, "rowsChanged", changed);
        return out;
    }
    int64_t start;
    uint32_t count;
    if (napi_get_value_int64(env, args[1], &start) != napi_ok || start < 0 || (idx_t)start > rows ||
        napi_get_value_uint32(env, args[2], &count) != napi_ok || count > 65536)
        goto fail;
    if (count > rows - start) count = (uint32_t)(rows - start);
    if (napi_create_array_with_length(env, count, &out) != napi_ok) goto fail;
    for (uint32_t i = 0; i < count; ++i) {
        napi_handle_scope scope;
        if (napi_open_handle_scope(env, &scope) != napi_ok) goto fail;
        napi_value row;
        bool ok = napi_create_array_with_length(env, cols, &row) == napi_ok;
        for (uint32_t j = 0; ok && j < cols; ++j) {
            napi_value data = cell(env, r, j, (idx_t)start + i);
            ok = data && napi_set_element(env, row, j, data) == napi_ok;
        }
        ok = ok && napi_set_element(env, out, i, row) == napi_ok;
        napi_close_handle_scope(env, scope);
        if (!ok) goto fail;
    }
    return out;
fail:
    napi_throw_error(env, NULL, "unable to read Auk result");
    return NULL;
}

NAPI_MODULE_INIT() {
    napi_value fn;
    napi_create_function(env, "request", NAPI_AUTO_LENGTH, request, NULL, &fn);
    napi_set_named_property(env, exports, "request", fn);
    napi_create_function(env, "read", NAPI_AUTO_LENGTH, read_result, NULL, &fn);
    napi_set_named_property(env, exports, "read", fn);
    return exports;
}
