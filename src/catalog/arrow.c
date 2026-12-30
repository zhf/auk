#define _POSIX_C_SOURCE 200809L
#include "catalog.h"
#include "auk_arrow.h"
#include <errno.h>

typedef struct ArrowSchema description;
typedef struct ArrowArray array;
typedef struct ArrowArrayStream stream;

static const char *formats[] = {"l", "g", "b", "u", "tdD", "tsu:UTC"};
static auk_status arrow_type(const description *f, dtype *out) {
    if (!f || !f->format || (f->flags & ~ARROW_FLAG_NULLABLE) || !f->release || f->dictionary || f->n_children)
        return AUK_INCOMPATIBLE;
    for (int k = 0; k < 6; k++)
        if (!strcmp(formats[k], f->format)) {
            *out = KIND(k);
            return AUK_OK;
        }
    if (!strcmp(f->format, "f")) {
        *out = KIND(AUK_FLOAT);
        return AUK_OK;
    }
    if (!strcmp(f->format, "i")) {
        *out = KIND(AUK_INTEGER);
        return AUK_OK;
    }
    if (!strcmp(f->format, "d:38,0") || !strcmp(f->format, "d:38,0,128")) {
        *out = KIND(AUK_HUGEINT);
        return AUK_OK;
    }
    if (!strcmp(f->format, "tsu:")) {
        *out = KIND(AUK_TIMESTAMP);
        return AUK_OK;
    }
    if (!strncmp(f->format, "d:", 2) && strlen(f->format) < 16) {
        char buf[40];
        snprintf(buf, sizeof(buf), "decimal(%s)", f->format + 2);
        return auk_dtype_parse(buf, out);
    }
    return AUK_INCOMPATIBLE;
}
static auk_status arrow_schema(const description *d, auk_schema *s) {
    if (!d || !d->release || d->dictionary || !d->format || strcmp(d->format, "+s") || d->n_children < 1 ||
        d->n_children > AUK_FIELDS || !d->children)
        return AUK_INCOMPATIBLE;
    s->count = (uint32_t)d->n_children;
    for (unsigned k = 0; k < s->count; k++) {
        const description *f = d->children[k];
        TRY(arrow_type(f, &s->fields[k].type));
        if (!f->name || strlen(f->name) >= AUK_NAME) return AUK_INPUT;
        strcpy(s->fields[k].name, f->name);
    }
    return r_schema(s, true) ? AUK_OK : AUK_BINDING;
}
static auk_status arrow_layout(const auk_schema *s, const array *a) {
    if (!a || !a->release || a->length < 0 || a->offset < 0 || a->length > INT64_MAX - a->offset ||
        a->null_count || a->n_children != s->count || !a->children || a->dictionary || a->n_buffers != 1)
        return AUK_INPUT;
    for (unsigned j = 0; j < s->count; ++j) {
        const array *f = a->children[j];
        int id = s->fields[j].type.id;
        if (!f || !f->release || f->offset < 0 || f->length < a->length + a->offset ||
            f->length > INT64_MAX / 16 - f->offset || f->n_children || f->dictionary || !f->buffers ||
            f->null_count < -1 || f->null_count > f->length || (f->null_count > 0 && !f->buffers[0]) ||
            f->n_buffers != (id == AUK_TEXT ? 3 : 2) || (f->length && !f->buffers[1]))
            return AUK_INPUT;
    }
    return AUK_OK;
}
auk_status auk_catalog_arrow(auk_catalog *c, const char *name, const description *d, const array *a) {
    source s = {.kind = R_ARROW, .array = a};
    TRY(arrow_schema(d, &s.spec.schema));
    TRY(arrow_layout(&s.spec.schema, a));
    return r_register(c, name, &s);
}
static bool bit(const void *p, size_t i) { return (((const uint8_t *)p)[i / 8] >> (i % 8)) & 1; }
static void setbit(void *p, size_t i) { ((uint8_t *)p)[i / 8] |= (uint8_t)(1u << (i % 8)); }
auk_status r_scan_arrow(const source *s, visitor emit, void *ctx) {
    const array *a = s->array;
    const auk_schema *schema = &s->spec.schema;
    TRY(arrow_layout(schema, a));
    char wide[AUK_FIELDS][41];
    for (int64_t i = 0; i < a->length; i++) {
        cell v[AUK_FIELDS] = {0};
        for (unsigned j = 0; j < schema->count; j++) {
            const array *f = a->children[j];
            size_t idx = (size_t)(a->offset + i + f->offset);
            dtype t = schema->fields[j].type;
            if (f->buffers[0] && !bit(f->buffers[0], idx)) {
                v[j].is_null = 1;
                continue;
            }
            const uint8_t *data = f->buffers[1];
            if (t.id == AUK_BOOLEAN) v[j].as.i = bit(data, idx);
            else if (t.id == AUK_TEXT) {
                int32_t lo, hi;
                memcpy(&lo, data + 4 * idx, 4);
                memcpy(&hi, data + 4 * idx + 4, 4);
                if (lo < 0 || hi < lo || (!f->buffers[2] && hi)) return AUK_INPUT;
                v[j].length = (uint32_t)(hi - lo);
                v[j].as.text = hi ? (const char *)f->buffers[2] + lo : "";
            } else if (t.id == AUK_FLOAT) {
                float value;
                memcpy(&value, data + 4 * idx, 4);
                v[j].as.real = value;
            } else if ((t.id == AUK_DATE || t.id == AUK_INTEGER)) {
                int32_t days;
                memcpy(&days, data + 4 * idx, 4);
                v[j].as.i = days;
            } else if (t.id == AUK_HUGEINT) {
                __int128 coeff;
                memcpy(&coeff, data + 16 * idx, 16);
                r_wide_cell(coeff, v + j, wide[j]);
                if (v[j].length - (v[j].as.text[0] == '-') > 38) return AUK_OVERFLOW;
            } else if (t.id == AUK_DECIMAL) {
                __int128 coeff;
                memcpy(&coeff, data + 16 * idx, 16);
                if (coeff < INT64_MIN || coeff > INT64_MAX) return AUK_OVERFLOW;
                v[j].as.i = (int64_t)coeff;
            } else memcpy(&v[j].as.i, data + 8 * idx, 8);
            TRY(r_valid(t, v[j]));
        }
        TRY(emit(ctx, v));
    }
    return AUK_OK;
}
static auk_status store_row(void *state, const cell *v) {
    source *s = state;
    record_row *row;
    dtype types[AUK_FIELDS];
    for (unsigned j = 0; j < s->spec.schema.count; j++) types[j] = s->spec.schema.fields[j].type;
    TRY(r_encode(v, types, (int)s->spec.schema.count, s->rows++, &row));
    auk_status rc = r_spool_record(s->file, row);
    free(row);
    return rc;
}
auk_status auk_catalog_stream(auk_catalog *cat, const char *name, stream *input) {
    if (!cat || !name || !input || !input->get_schema || !input->get_next || !input->release) return AUK_INVALID;
    description d = {0};
    source s = {.kind = R_STREAM};
    if (input->get_schema(input, &d)) return AUK_INPUT;
    auk_status rc = arrow_schema(&d, &s.spec.schema);
    if (d.release) d.release(&d);
    if (rc) return rc;
    s.file = r_temp();
    if (!s.file) return AUK_SPILL_IO;
    while (!rc) {
        array a = {0};
        if (input->get_next(input, &a)) {
            rc = AUK_INPUT;
            break;
        }
        if (!a.release) break;
        s.array = &a;
        rc = r_scan_arrow(&s, store_row, &s);
        a.release(&a);
        s.array = NULL;
    }
    if (!rc && r_seal(s.file)) rc = AUK_SPILL_IO;
    if (!rc) rc = r_register(cat, name, &s);
    if (rc) r_drop(s.file);
    return rc;
}

static void release_desc(description *d) {
    if (!d || !d->release) return;
    for (int64_t i = 0; i < d->n_children; i++) {
        release_desc(d->children[i]);
        free(d->children[i]);
    }
    free(d->children);
    free(d->private_data);
    d->release = NULL;
}
static void release_array(array *a) {
    if (!a || !a->release) return;
    for (int64_t i = 0; i < a->n_children; i++) {
        release_array(a->children[i]);
        free(a->children[i]);
    }
    if (a->buffers)
        for (int64_t i = 0; i < a->n_buffers; i++) free((void *)a->buffers[i]);
    free(a->buffers);
    free(a->children);
    a->release = NULL;
}
static auk_status export_schema(const auk_schema *s, description *out) {
    *out = (description){.format = "+s", .name = "", .release = release_desc};
    out->children = calloc(s->count, sizeof(description *));
    if (!out->children) return AUK_NO_MEMORY;
    for (unsigned i = 0; i < s->count; i++) {
        description *q = calloc(1, sizeof(*q));
        if (!q) return AUK_NO_MEMORY;
        q->release = release_desc;
        q->flags = ARROW_FLAG_NULLABLE;
        out->children[out->n_children++] = q;
        char *text = calloc(1, AUK_NAME + 32);
        if (!text) return AUK_NO_MEMORY;
        q->private_data = text;
        strcpy(text, s->fields[i].name);
        q->name = text;
        dtype t = s->fields[i].type;
        if (t.id == AUK_DECIMAL) {
            snprintf(text + AUK_NAME, 32, "d:%u,%u", t.precision, t.scale);
            q->format = text + AUK_NAME;
        } else if (t.id == AUK_INTEGER) q->format = "i";
        else if (t.id == AUK_HUGEINT) q->format = "d:38,0";
        else if (t.id == AUK_FLOAT) q->format = "f";
        else if (t.id == AUK_TIMESTAMP_TZ) q->format = "tsu:UTC";
        else if (t.id == AUK_TIME) q->format = "ttu";
        else if (t.id == AUK_TIMESTAMP_NS) q->format = "tsn:";
        else if (t.id == AUK_SMALLINT) q->format = "s";
        else if (t.id == AUK_SQLNULL) return AUK_INCOMPATIBLE;
        else q->format = formats[t.id];
    }
    return AUK_OK;
}
static auk_status resize_buffer(array *a, int index, size_t n) {
    void *p = realloc((void *)a->buffers[index], n ? n : 1);
    if (!p) return AUK_NO_MEMORY;
    a->buffers[index] = p;
    return AUK_OK;
}
static auk_status resize_array(array *a, dtype t, size_t old, size_t cap) {
    size_t bits = (cap + 7) / 8;
    TRY(resize_buffer(a, 0, bits));
    memset((char *)a->buffers[0] + (old + 7) / 8, 0, bits - (old + 7) / 8);
    size_t width = (t.id == AUK_DECIMAL || t.id == AUK_HUGEINT)                                           ? 16
                   : (t.id == AUK_DATE || t.id == AUK_INTEGER) || t.id == AUK_FLOAT || t.id == AUK_TEXT ? 4
                                                                                                            : 8;
    if (t.id == AUK_SMALLINT) width = 2;
    size_t n = t.id == AUK_BOOLEAN ? bits : (cap + (t.id == AUK_TEXT)) * width;
    TRY(resize_buffer(a, 1, n));
    size_t start = t.id == AUK_BOOLEAN ? (old + 7) / 8 : (old + (old && t.id == AUK_TEXT)) * width;
    memset((char *)a->buffers[1] + start, 0, n - start);
    return AUK_OK;
}
static auk_status export_rows(auk_output *o, array *a, size_t limit) {
    const auk_schema *s = auk_output_schema(o);
    *a = (array){.n_buffers = 1, .release = release_array};
    a->buffers = calloc(1, sizeof(void *));
    a->children = calloc(s->count, sizeof(array *));
    if (!a->buffers || !a->children) return AUK_NO_MEMORY;
    size_t bytes[AUK_FIELDS] = {0}, space[AUK_FIELDS] = {0}, cap = 16;
    for (unsigned j = 0; j < s->count; ++j) {
        array *f = calloc(1, sizeof(*f));
        if (!f) return AUK_NO_MEMORY;
        a->children[a->n_children++] = f;
        f->release = release_array;
        dtype t = s->fields[j].type;
        f->n_buffers = t.id == AUK_TEXT ? 3 : 2;
        f->buffers = calloc((size_t)f->n_buffers, sizeof(void *));
        if (!f->buffers) return AUK_NO_MEMORY;
        TRY(resize_array(f, t, 0, cap));
        if (t.id == AUK_TEXT) TRY(resize_buffer(f, 2, 1));
    }
    while ((size_t)a->length < limit) {
        const cell *v;
        TRY(auk_output_next(o, &v));
        if (!v) break;
        size_t i = (size_t)a->length;
        if (i == cap) {
            if (cap > SIZE_MAX / 32) return AUK_RESOURCE_LIMIT;
            for (unsigned j = 0; j < s->count; j++)
                TRY(resize_array(a->children[j], s->fields[j].type, cap, 2 * cap));
            cap *= 2;
        }
        for (unsigned j = 0; j < s->count; j++) {
            array *f = a->children[j];
            dtype t = s->fields[j].type;
            uint8_t *data = (uint8_t *)f->buffers[1];
            f->length++;
            if (v[j].is_null) f->null_count++;
            else {
                setbit((void *)f->buffers[0], i);
                if (t.id == AUK_TEXT) {
                    if (v[j].length > INT32_MAX - bytes[j]) return AUK_RESOURCE_LIMIT;
                    size_t end = bytes[j] + v[j].length;
                    if (end > space[j]) {
                        space[j] = 2 * end;
                        TRY(resize_buffer(f, 2, space[j]));
                    }
                    memcpy((char *)f->buffers[2] + bytes[j], v[j].as.text, v[j].length);
                    bytes[j] = end;
                } else if (t.id == AUK_BOOLEAN) {
                    if (v[j].as.i) setbit(data, i);
                } else if (t.id == AUK_FLOAT) {
                    float value = (float)v[j].as.real;
                    memcpy(data + 4 * i, &value, 4);
                } else if (t.id == AUK_SMALLINT) {
                    int16_t value = (int16_t)v[j].as.i;
                    memcpy(data + i * 2, &value, 2);
                } else if ((t.id == AUK_DATE || t.id == AUK_INTEGER)) {
                    int32_t days = (int32_t)v[j].as.i;
                    memcpy(data + i * 4, &days, 4);
                } else if (t.id == AUK_DECIMAL || t.id == AUK_HUGEINT) {
                    if (t.id == AUK_HUGEINT && v[j].length - (v[j].as.text[0] == '-') > 38) return AUK_OVERFLOW;
                    __int128 coeff = r_wide(v[j], t);
                    memcpy(data + i * 16, &coeff, 16);
                } else memcpy(data + i * 8, &v[j].as.i, 8);
            }
            if (t.id == AUK_TEXT) {
                int32_t end = (int32_t)bytes[j];
                memcpy(data + 4 * (i + 1), &end, 4);
            }
        }
        a->length++;
    }
    return AUK_OK;
}
auk_status auk_output_arrow(auk_output *o, description *d, array *a) {
    if (!o || !d || !a) return AUK_INVALID;
    *a = (array){0};
    auk_status rc = export_schema(auk_output_schema(o), d);
    if (!rc) rc = export_rows(o, a, SIZE_MAX);
    if (rc) {
        release_desc(d);
        release_array(a);
    }
    return rc;
}
typedef struct {
    auk_output *output;
    size_t batch;
    auk_status status;
} exporter;
static int stream_schema(stream *s, description *d) {
    exporter *x = s->private_data;
    x->status = export_schema(auk_output_schema(x->output), d);
    if (x->status) release_desc(d);
    return x->status ? ENOMEM : 0;
}
static int stream_next(stream *s, array *a) {
    exporter *x = s->private_data;
    x->status = export_rows(x->output, a, x->batch);
    if (x->status || !a->length) release_array(a);
    return x->status ? EIO : 0;
}
static const char *stream_error(stream *s) {
    exporter *x = s->private_data;
    return x->status ? auk_status_string(x->status) : NULL;
}
static void stream_close(stream *s) {
    exporter *x = s->private_data;
    auk_output_destroy(x->output);
    free(x);
    s->release = NULL;
}
auk_status auk_output_stream(auk_output *o, size_t batch, stream *s) {
    if (!o || !batch || !s) return AUK_INVALID;
    exporter *x = calloc(1, sizeof(*x));
    if (!x) return AUK_NO_MEMORY;
    x->output = o;
    x->batch = batch;
    *s = (stream){stream_schema, stream_next, stream_error, stream_close, x};
    return AUK_OK;
}
