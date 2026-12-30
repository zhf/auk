#include "auk_arrow.h"
#include <pthread.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        ++checks;                                                                                       \
        if (!(x)) {                                                                                     \
            fprintf(stderr, "catalog_test.c:%d %s\n", __LINE__, #x);                                    \
            exit(1);                                                                                    \
        }                                                                                               \
    } while (0)
static auk_program *compile(const auk_catalog *catalog, const char *sql) {
    auk_program *p = NULL;
    CHECK(auk_compile(catalog, sql, NULL, 0, &p, NULL) == AUK_OK);
    return p;
}
static void arrow(void) {
    auk_catalog *cat;
    CHECK(!auk_catalog_create(&cat));
    CHECK(!auk_catalog_file(cat, "s", "examples/sales.csv", "bigint,bigint,date,decimal(12,2),bigint",
                             NULL));
    CHECK(!auk_catalog_file(cat, "t", "examples/stores.csv", "bigint,text", NULL));
    auk_program *p = compile(cat, "SELECT s.order_id,t.city,s.placed,s.price,s.price>10.00 AS flag,"
                                   "CAST(s.units AS DOUBLE) AS value,TIMESTAMP '2020-01-01T00:00:00Z' "
                                   "AS stamp FROM s JOIN t ON s.store=t.id ORDER BY order_id");
    auk_run_options opts = {.max_bytes = 512, .spill = true};
    auk_output *o;
    CHECK(!auk_run(cat, p, NULL, 0, &opts, &o, NULL));
    CHECK(auk_output_stats(o).runs > 1);
    auk_program_destroy(p);
    auk_catalog_destroy(cat);
    struct ArrowSchema schema;
    struct ArrowArray batch;
    CHECK(!auk_output_arrow(o, &schema, &batch));
    auk_output_destroy(o);
    CHECK(batch.length == 6 && batch.n_children == 7 && batch.children[3]->null_count == 1);
    CHECK(!strcmp(schema.children[3]->format, "d:12,2"));
    CHECK(!strcmp(schema.children[6]->format, "tsu:UTC"));
    CHECK(!auk_catalog_create(&cat));
    CHECK(!auk_catalog_arrow(cat, "borrowed", &schema, &batch));
    CHECK(auk_catalog_arrow(cat, "borrowed", &schema, &batch) == AUK_BINDING);
    p = compile(cat, "SELECT * FROM borrowed ORDER BY order_id");
    CHECK(!auk_run(cat, p, NULL, 0, NULL, &o, NULL));
    auk_program_destroy(p);
    auk_catalog_destroy(cat);
    batch.release(&batch);
    schema.release(&schema);
    CHECK(!batch.release && !schema.release);
    struct ArrowArrayStream stream;
    CHECK(!auk_output_stream(o, 2, &stream));
    CHECK(!auk_catalog_create(&cat));
    CHECK(!auk_catalog_stream(cat, "streamed", &stream));
    stream.release(&stream);
    CHECK(!stream.release);
    p = compile(cat, "SELECT city,SUM(price),COUNT(flag),MAX(value),MIN(stamp) FROM streamed GROUP BY "
                     "city ORDER BY city");
    for (int i = 0; i < 2; ++i) {
        CHECK(!auk_run(cat, p, NULL, 0, &opts, &o, NULL));
        const auk_datum *v;
        CHECK(!auk_output_next(o, &v) && v && v[0].length == 13 &&
              !memcmp(v[0].as.text, "Paris, France", 13));
        CHECK(v[1].as.i == 925 && v[2].as.i == 1 && v[3].as.real == 2 &&
              v[4].as.i == INT64_C(1577836800000000));
        CHECK(!auk_output_next(o, &v) && v && v[1].as.i == 2749 && v[3].as.real == 4);
        CHECK(!auk_output_next(o, &v) && v && v[1].as.i == 1500 && v[2].as.i == 1);
        CHECK(!auk_output_next(o, &v) && !v);
        auk_output_destroy(o);
    }
    auk_program_destroy(p);
    auk_catalog_destroy(cat);
}
typedef struct {
    const auk_catalog *c;
    const auk_program *p;
    auk_budget *b;
    int64_t lo;
    bool ok;
} worker;
static void *reader(void *state) {
    worker *w = state;
    auk_run_options opts = {.max_bytes = 1024, .shared = w->b};
    for (int i = 0; i < 40; i++) {
        auk_output *out = NULL;
        auk_datum v[2] = {{.as.i = w->lo}, {.as.i = w->lo + 2}};
        opts.no_prune = (i % 2) != 0;
        if (auk_run(w->c, w->p, v, 2, &opts, &out, NULL))
            return NULL;
        const auk_datum *row;
        bool ok =
            !auk_output_next(out, &row) && row && row[0].as.i == 2 * w->lo + 1 &&
            (opts.no_prune ? auk_output_stats(out).skipped == 0 : auk_output_stats(out).skipped > 0);
        auk_output_destroy(out);
        if (!ok)
            return NULL;
    }
    w->ok = true;
    return NULL;
}
static void shared(void) {
    int64_t data[128];
    for (int i = 0; i < 128; i++)
        data[i] = i;
    auk_column col = {data, NULL};
    auk_table *t;
    CHECK(!auk_table_create(col, col, 128, 7, &t));
    auk_catalog *cat;
    CHECK(!auk_catalog_create(&cat));
    CHECK(!auk_catalog_table(cat, "readings", t));
    auk_dtype types[2] = {{0}, {0}};
    auk_program *p;
    char sql[] = "SELECT SUM(amount) FROM readings WHERE event_id>=? AND event_id<?";
    CHECK(!auk_compile(cat, sql, types, 2, &p, NULL));
    memset(sql, 0, sizeof(sql));
    auk_budget *b;
    CHECK(!auk_budget_create(8192, &b));
    auk_run_options opt = {.max_bytes = 8192, .shared = b};
    auk_output *held, *other;
    auk_datum args[2] = {{.as.i = 2}, {.as.i = 5}};
    CHECK(!auk_run(cat, p, args, 2, &opt, &held, NULL));
    CHECK(auk_run(cat, p, args, 2, &opt, &other, NULL) == AUK_RESOURCE_LIMIT && !other);
    auk_output_destroy(held);
    opt.max_bytes = 1;
    CHECK(auk_run(cat, p, args, 2, &opt, &other, NULL) == AUK_RESOURCE_LIMIT && !other);
    pthread_t threads[8];
    worker readers[8];
    for (int i = 0; i < 8; i++) {
        readers[i] = (worker){cat, p, b, 5 * i, false};
        CHECK(!pthread_create(threads + i, NULL, reader, readers + i));
    }
    for (int i = 0; i < 8; i++) {
        CHECK(!pthread_join(threads[i], NULL));
        CHECK(readers[i].ok);
    }
    auk_budget_destroy(b);
    auk_program_destroy(p);
    auk_catalog_destroy(cat);
    auk_table_destroy(t);
}
static void bounds(void) {
    auk_dtype d;
    auk_datum v;
    CHECK(!auk_dtype_parse("decimal(18,2)", &d));
    CHECK(!auk_datum_parse(d, "-9999999999999999.99", &v) && v.as.i == -INT64_C(999999999999999999));
    CHECK(auk_datum_parse(d, "10000000000000000", &v) == AUK_OVERFLOW);
    CHECK(auk_datum_parse(d, "1.234", &v) == AUK_INPUT);
    CHECK(auk_dtype_parse("decimal(19,2)", &d) == AUK_INPUT);
    CHECK(auk_dtype_parse("decimal(1,2)", &d) == AUK_INPUT);
    CHECK(auk_dtype_parse("decimal(0,0)", &d) == AUK_INPUT);
    int64_t key[] = {INT64_MIN, -2, -2, -2, 5, INT64_MAX, 0, -1, 1, 0, 1, 1};
    int64_t val[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    auk_table *t;
    CHECK(!auk_table_create((auk_column){key, NULL}, (auk_column){val, NULL}, 12, 6, &t));
    auk_range_plan plan;
    CHECK(!auk_prepare_range(t, AUK_SUM_AMOUNT, &plan));
    for (int i = 0; i < 12; i++)
        for (int j = 0; j < 12; j++)
            for (int mode = 0; mode < 2; mode++) {
                int64_t expected = 0;
                size_t n = 0;
                for (int k = 0; k < 12; k++)
                    if (key[k] >= key[i] && key[k] < key[j]) {
                        expected += val[k];
                        n++;
                    }
                auk_result r;
                CHECK(!auk_execute_range(&plan, key[i], key[j], mode != 0, &r));
                CHECK(r.is_null == !n && r.rows_matched == n && (!n || r.value == expected));
            }
    auk_table_destroy(t);
}
static void profile_values(void) {
    auk_catalog *c;
    auk_program *p;
    auk_output *o;
    auk_error e;
    const auk_compile_options duck = {.dialect = AUK_DUCKDB_2, .nulls_first = true};
    CHECK(!auk_catalog_create(&c));
    auk_dtype types[2];
    CHECK(!auk_dtype_parse("int", &types[0]) && types[0].id == AUK_INTEGER);
    CHECK(!auk_dtype_parse("hugeint", &types[1]) && types[1].id == AUK_HUGEINT);
    auk_datum args[2];
    CHECK(auk_datum_parse(types[0], "2147483648", args) == AUK_OVERFLOW);
    CHECK(!auk_datum_parse(types[0], "-2147483648", args));
    CHECK(auk_datum_parse(types[1], "170141183460469231731687303715884105728", args + 1) == AUK_INPUT);
    CHECK(auk_datum_parse(types[1], "-0", args + 1) == AUK_INPUT);
    CHECK(!auk_datum_parse(types[1], "9223372036854775808", args + 1));
    const char *sql = "SELECT ?, ?, 2147483647, 2147483648, SUM(10), COUNT(*)";
    CHECK(!auk_compile_ex(c, sql, types, 2, &duck, &p, &e));
    CHECK(!auk_run(c, p, args, 2, NULL, &o, &e));
    const auk_schema *s = auk_output_schema(o);
    CHECK(s->count == 6 && s->fields[0].type.id == AUK_INTEGER && s->fields[1].type.id == AUK_HUGEINT);
    CHECK(s->fields[2].type.id == AUK_INTEGER && s->fields[3].type.id == AUK_BIGINT);
    CHECK(s->fields[4].type.id == AUK_HUGEINT && s->fields[5].type.id == AUK_BIGINT);
    CHECK(auk_output_stats(o).scanned == 0);
    struct ArrowSchema schema;
    struct ArrowArray batch;
    CHECK(!auk_output_arrow(o, &schema, &batch));
    CHECK(!strcmp(schema.children[0]->format, "i") && !strcmp(schema.children[1]->format, "d:38,0"));
    CHECK(!strcmp(schema.children[2]->format, "i") && !strcmp(schema.children[3]->format, "l"));
    int32_t small;
    __int128 large;
    memcpy(&small, batch.children[0]->buffers[1], sizeof(small));
    memcpy(&large, batch.children[1]->buffers[1], sizeof(large));
    CHECK(small == INT32_MIN && large == (__int128)INT64_MAX + 1);
    batch.release(&batch);
    schema.release(&schema);
    auk_output_destroy(o);
    CHECK(!auk_datum_parse(types[1], "170141183460469231731687303715884105727", args + 1));
    CHECK(!auk_run(c, p, args, 2, NULL, &o, &e));
    CHECK(auk_output_arrow(o, &schema, &batch) == AUK_OVERFLOW && !schema.release && !batch.release);
    auk_output_destroy(o);
    args[1].length = 0;
    CHECK(auk_run(c, p, args, 2, NULL, &o, &e) == AUK_INPUT && !o);
    char number[] = "90000000000000000000";
    CHECK(!auk_datum_parse(types[1], number, args + 1));
    CHECK(!auk_run(c, p, args, 2, NULL, &o, &e));
    memset(number, '1', sizeof(number) - 1);
    auk_program_destroy(p);
    auk_catalog_destroy(c);
    const auk_datum *row;
    CHECK(!auk_output_next(o, &row) && row && row[1].length == 20);
    CHECK(!memcmp(row[1].as.text, "90000000000000000000", 20));
    CHECK(row[4].length == 2 && !memcmp(row[4].as.text, "10", 2));
    CHECK(!auk_output_next(o, &row) && !row);
    auk_output_destroy(o);
}

/* Execute the same analytical plan concurrently, with separate spills,
 * parameters and history for each reader. */
static void *analytic_reader(void *arg) {
    worker *w = arg;
    auk_run_options opts = {.max_bytes = 1024, .spill = true, .shared = w->b};
    for (int pass = 0; pass < 4; pass++) {
        opts.no_prune = pass % 2;
        auk_output *out = NULL;
        auk_datum v = {.as.i = w->lo};
        auk_status rc = auk_run(w->c, w->p, &v, 1, &opts, &out, NULL);
        if (rc) {
            fprintf(stderr, "reader %d pass %d failed: %s (errno %d)\n", (int)w->lo, pass,
                    auk_status_string(rc), errno);
            return NULL;
        }
        const auk_datum *row;
        bool ok = auk_output_stats(out).runs > 1;
        for (int i = 0; i < 4 && ok; i++) {
            int64_t count = 0, sum = 0;
            for (int64_t j = w->lo; j < 64; ++j)
                if (j % 4 == i) {
                    count++;
                    sum += j;
                }
            rc = auk_output_next(out, &row);
            ok = !rc && row && row[0].as.i == i && row[1].as.i == count && row[2].as.i == sum &&
                 row[3].as.i == i + 1;
            if (!ok)
                fprintf(stderr, "reader %d pass %d group %d read %d values %d %d %d %d\n", (int)w->lo,
                        pass, i, (int)rc, row ? (int)row[0].as.i : -1, row ? (int)row[1].as.i : -1,
                        row ? (int)row[2].as.i : -1, row ? (int)row[3].as.i : -1);
        }
        ok = ok && !auk_output_next(out, &row) && !row;
        auk_output_destroy(out);
        if (!ok)
            return NULL;
    }
    w->ok = true;
    return NULL;
}
static void analytics(void) {
    int64_t data[64];
    for (int i = 0; i < 64; i++)
        data[i] = i;
    auk_column col = {data, NULL};
    auk_table *t;
    CHECK(!auk_table_create(col, col, 64, 8, &t));
    auk_catalog *c;
    CHECK(!auk_catalog_create(&c));
    CHECK(!auk_catalog_table(c, "events", t));
    auk_program *p;
    auk_dtype type = {0};
    char sql[] =
        "SELECT id%4 AS k, COUNT(DISTINCT id), SUM(id), ROW_NUMBER() OVER (ORDER BY id%4) AS rn "
        "FROM (SELECT event_id AS id FROM events WHERE event_id>=(SELECT ?)) d GROUP BY k ORDER BY k";
    CHECK(!auk_compile(c, sql, &type, 1, &p, NULL));
    memset(sql, 0, sizeof(sql));
    auk_budget *b;
    CHECK(!auk_budget_create(8192, &b));
    worker readers[8];
    pthread_t threads[8];
    for (int i = 0; i < 8; i++) {
        readers[i] = (worker){c, p, b, i, false};
        CHECK(!pthread_create(threads + i, NULL, analytic_reader, readers + i));
    }
    for (int i = 0; i < 8; i++) {
        CHECK(!pthread_join(threads[i], NULL));
        CHECK(readers[i].ok);
    }
    auk_program_destroy(p);
    p = compile(c, "SELECT (SELECT event_id FROM events)");
    auk_output *out;
    auk_error e;
    auk_run_options options = {.max_bytes = 8192, .shared = b, .spill = true};
    CHECK(auk_run(c, p, NULL, 0, &options, &out, &e) == AUK_SQL_ARGUMENT && !out && e.message);
    auk_program_destroy(p);
    p = compile(c, "SELECT LAG(s) OVER(ORDER BY k) FROM (VALUES (1,'red'),(2,'blue')) t(k,s)");
    CHECK(!auk_run(c, p, NULL, 0, &options, &out, NULL));
    auk_program_destroy(p);
    auk_catalog_destroy(c);
    auk_table_destroy(t);
    const auk_datum *row;
    CHECK(!auk_output_next(out, &row) && row && row[0].is_null);
    CHECK(!auk_output_next(out, &row) && row && row[0].length == 3 &&
          !memcmp(row[0].as.text, "red", 3));
    auk_output_destroy(out);
    auk_budget_destroy(b);
}
int main(void) {
    analytics();
    profile_values();
    bounds();
    shared();
    arrow();
    printf("Auk catalog, range and Arrow tests passed (%u assertions)\n", checks);
    return 0;
}
