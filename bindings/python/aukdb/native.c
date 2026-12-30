#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "bridge.h"
#include <string.h>

#define CAPSULE "aukdb.handle"
static void release(PyObject *o) { auk_bridge_free(PyCapsule_GetPointer(o, CAPSULE)); }

static char *copy(PyObject *value) {
    Py_ssize_t n;
    const char *bytes = PyUnicode_AsUTF8AndSize(value, &n);
    if (!bytes) return NULL;
    if (memchr(bytes, 0, (size_t)n)) {
        PyErr_SetString(PyExc_ValueError, "embedded NUL in SQL, path or parameter");
        return NULL;
    }
    char *out = malloc((size_t)n + 1);
    if (!out) PyErr_NoMemory();
    else memcpy(out, bytes, (size_t)n + 1);
    return out;
}

static void release_stream(PyObject *capsule) {
    struct ArrowArrayStream *s = PyCapsule_GetPointer(capsule, PyCapsule_GetName(capsule));
    if (s && s->release) s->release(s);
    free(s);
}

static PyObject *request(PyObject *module, PyObject *args) {
    (void)module;
    PyObject *op, *handle, *text, *bindings;
    if (!PyArg_ParseTuple(args, "UOUO!:request", &op, &handle, &text, &PyTuple_Type, &bindings)) return NULL;
    auk_bridge_request job = {0};
    if (handle != Py_None && !(job.parent = PyCapsule_GetPointer(handle, CAPSULE))) return NULL;
    job.count = (size_t)PyTuple_GET_SIZE(bindings);
    const char *operation = PyUnicode_AsUTF8(op);
    if (!operation) return NULL;
    if (job.count > (!strncmp(operation, "agent.", 6) ? AUK_BRIDGE_OPTIONS : AUK_BRIDGE_MAX_ARGS))
        return PyErr_Format(PyExc_ValueError, "at most %u parameters", (unsigned)AUK_BRIDGE_MAX_ARGS);
    if (!(job.op = copy(op)) || !(job.text = copy(text))) goto fail;
    for (size_t i = 0; i < job.count; ++i) {
        auk_bridge_argument *a = job.args + i;
        PyObject *key, *value;
        int tag;
        if (!PyArg_ParseTuple(PyTuple_GET_ITEM(bindings, i), "UCU", &key, &tag, &value)) goto fail;
        if (!(a->name = copy(key)) || !(a->value = copy(value))) goto fail;
        a->tag = (char)tag;
    }
    auk_bridge_handle *out;
    Py_BEGIN_ALLOW_THREADS out = auk_bridge_run(&job);
    Py_END_ALLOW_THREADS auk_bridge_clear(&job);
    if (job.error) {
        PyObject *info = Py_BuildValue("(is)", job.error, job.message);
        if (info) {
            PyErr_SetObject(PyExc_RuntimeError, info);
            Py_DECREF(info);
        }
        return NULL;
    }
    if (!out) Py_RETURN_NONE;
    if (out->kind == AUK_BRIDGE_JSON) {
        PyObject *value = PyUnicode_FromString(out->as.json);
        auk_bridge_free(out);
        return value;
    }
    if (out->kind == AUK_BRIDGE_STREAM) {
        struct ArrowArrayStream *s = malloc(sizeof(*s));
        if (!s) {
            auk_bridge_free(out);
            return PyErr_NoMemory();
        }
        *s = out->as.stream;
        out->as.stream.release = NULL;
        auk_bridge_free(out);
        PyObject *value = PyCapsule_New(s, "arrow_array_stream", release_stream);
        if (!value) {
            s->release(s);
            free(s);
        }
        return value;
    }
    PyObject *object = PyCapsule_New(out, CAPSULE, release);
    if (!object) auk_bridge_free(out);
    return object;
fail:
    auk_bridge_clear(&job);
    return NULL;
}

static duckdb_result *get_result(PyObject *capsule) {
    auk_bridge_handle *h = PyCapsule_GetPointer(capsule, CAPSULE);
    if (!h) return NULL;
    if (h->kind != AUK_BRIDGE_RESULT) {
        PyErr_SetString(PyExc_ValueError, "not an open result");
        return NULL;
    }
    return &h->as.result;
}

static PyObject *describe(PyObject *module, PyObject *capsule) {
    (void)module;
    duckdb_result *r = get_result(capsule);
    if (!r) return NULL;
    idx_t columns = duckdb_column_count(r);
    PyObject *desc = PyTuple_New((Py_ssize_t)columns);
    if (!desc) return NULL;
    for (idx_t j = 0; j < columns; ++j) {
        char buf[32];
        const char *type = auk_bridge_type(r, j, buf);
        PyObject *pair = type ? Py_BuildValue("(ss)", duckdb_column_name(r, j), type) : PyErr_NoMemory();
        if (!pair) {
            Py_DECREF(desc);
            return NULL;
        }
        PyTuple_SET_ITEM(desc, j, pair);
    }
    long long changed =
        duckdb_result_return_type(*r) == DUCKDB_RESULT_TYPE_CHANGED_ROWS ? (long long)duckdb_rows_changed(r) : -1;
    return Py_BuildValue("(NL)", desc, changed);
}

static PyObject *get_cell(duckdb_result *r, idx_t j, idx_t i) {
    if (duckdb_value_is_null(r, j, i)) Py_RETURN_NONE;
    switch (duckdb_column_type(r, j)) {
    case DUCKDB_TYPE_INTEGER:
    case DUCKDB_TYPE_SMALLINT:
    case DUCKDB_TYPE_BIGINT: return PyLong_FromLongLong(duckdb_value_int64(r, j, i));
    case DUCKDB_TYPE_FLOAT:
    case DUCKDB_TYPE_DOUBLE: return PyFloat_FromDouble(duckdb_value_double(r, j, i));
    case DUCKDB_TYPE_BOOLEAN: return PyBool_FromLong(duckdb_value_boolean(r, j, i));
    case DUCKDB_TYPE_VARCHAR: {
        duckdb_string s = duckdb_value_string_internal(r, j, i);
        return PyUnicode_DecodeUTF8(s.data, (Py_ssize_t)s.size, NULL);
    }
    default: {
        duckdb_string s = duckdb_value_string(r, j, i);
        if (!s.data) return PyErr_NoMemory();
        PyObject *value = PyUnicode_DecodeUTF8(s.data, (Py_ssize_t)s.size, NULL);
        duckdb_free(s.data);
        return value;
    }
    }
}

static PyObject *fetch(PyObject *module, PyObject *args) {
    (void)module;
    PyObject *handle;
    Py_ssize_t start, count;
    if (!PyArg_ParseTuple(args, "Onn:fetch", &handle, &start, &count)) return NULL;
    duckdb_result *r = get_result(handle);
    if (!r) return NULL;
    idx_t total = duckdb_row_count(r), columns = duckdb_column_count(r);
    if (start < 0 || count < 0 || (idx_t)start > total)
        return PyErr_Format(PyExc_ValueError, "invalid fetch range");
    if ((idx_t)count > total - (idx_t)start) count = (Py_ssize_t)(total - (idx_t)start);
    PyObject *rows = PyList_New(count);
    if (!rows) return NULL;
    for (Py_ssize_t i = 0; i < count; ++i) {
        PyObject *row = PyTuple_New((Py_ssize_t)columns);
        if (!row) goto fail;
        PyList_SET_ITEM(rows, i, row);
        for (idx_t j = 0; j < columns; ++j) {
            PyObject *value = get_cell(r, j, (idx_t)(start + i));
            if (!value) goto fail;
            PyTuple_SET_ITEM(row, j, value);
        }
    }
    return rows;
fail:
    Py_DECREF(rows);
    return NULL;
}

static PyMethodDef methods[] = {{"request", request, METH_VARARGS, NULL},
                                {"describe", describe, METH_O, NULL},
                                {"fetch", fetch, METH_VARARGS, NULL},
                                {NULL, NULL, 0, NULL}};
static struct PyModuleDef module = {PyModuleDef_HEAD_INIT, "_native", NULL, 0, methods, NULL, NULL, NULL, NULL};
PyMODINIT_FUNC PyInit__native(void) { return PyModule_Create(&module); }
