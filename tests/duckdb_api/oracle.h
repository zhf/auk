#ifndef TEAL_TEST_ORACLE_H
#define TEAL_TEST_ORACLE_H
#include "order.h"

static unsigned checks;
static const char *current = "open";
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        ++checks;                                                                                       \
        if (!(x)) {                                                                                     \
            fprintf(stderr, "%s:%d: %s\n%s\n", __FILE__, __LINE__, #x, current);                        \
            exit(1);                                                                                    \
        }                                                                                               \
    } while (0)

static duckdb_result query(duckdb_connection c, const char *sql) {
    current = sql;
    duckdb_result r;
    if (duckdb_query(c, sql, &r)) {
        fprintf(stderr, "%s\n%s\n", sql, duckdb_result_error(&r));
        exit(1);
    }
    return r;
}
static void setup(duckdb_connection c, const char *sql) {
    duckdb_result r = query(c, sql);
    duckdb_destroy_result(&r);
}

static void compare(duckdb_connection c, const char *sql, bool fast, size_t budget) {
    current = sql;
    duckdb_prepared_statement p = NULL;
    if (duckdb_prepare(c, sql, &p)) {
        fprintf(stderr, "%s\n%s\n", sql, duckdb_prepare_error(p));
        exit(1);
    }
    dc_statement *s = dc_stmt(p);
    teal_output *ref = NULL, *out = NULL;
    teal_run_options opt = {.no_prune = true};
    CHECK(!teal_run(s->db->catalog, s->program, NULL, 0, &opt, &ref, NULL));
    opt = (teal_run_options){.max_bytes = budget};
    dc_order order;
    column_sink sink = {.stmt = s, .order = &order};
    CHECK(!r_run_into(s->db->catalog, s->program, NULL, 0, &opt, &out, NULL, &sink));
    CHECK((sink.result.internal_data != NULL) == fast);
    if (budget)
        CHECK(teal_output_stats(out).peak_bytes <= budget);
    if (!fast)
        CHECK(!dc_result(&sink.result, s, out, 0));
    const teal_schema *schema = teal_output_schema(ref);
    duckdb_result *r = &sink.result;
    CHECK(duckdb_column_count(r) == schema->count);
    teal_output_destroy(out);
    duckdb_destroy_prepare(&p);
    idx_t i = 0;
    for (;;) {
        const cell *row = NULL;
        CHECK(!teal_output_next(ref, &row));
        if (!row)
            break;
        CHECK(i < duckdb_row_count(r));
        for (unsigned j = 0; j < schema->count; j++) {
            dtype t = schema->fields[j].type;
            CHECK(dc_type(t) == duckdb_column_type(r, j));
            CHECK(row[j].is_null == duckdb_value_is_null(r, j, i));
            if (row[j].is_null)
                continue;
            if (integral(t))
                CHECK(duckdb_value_int64(r, j, i) == row[j].as.i);
            else if (t.id == TEAL_DOUBLE)
                CHECK(dc_bits(duckdb_value_double(r, j, i)) == row[j].as.i);
            else {
                char buf[R_SCRATCH];
                cell expected;
                CHECK(!r_cast(row[j], t, KIND(TEAL_TEXT), &expected, buf, true));
                duckdb_string actual = duckdb_value_string(r, j, i);
                CHECK(actual.data && actual.size == expected.length &&
                      !memcmp(actual.data, expected.as.text, actual.size));
                duckdb_free(actual.data);
            }
        }
        ++i;
    }
    CHECK(i == duckdb_row_count(r));
    duckdb_destroy_result(r);
    teal_output_destroy(ref);
}

#endif
