/* Bytewise text semantics on both batch and ordinary catalog paths. */
#include "adapter.h"

static unsigned checks;
static const char *current = "open";
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        ++checks;                                                                                       \
        if (!(x)) {                                                                                     \
            fprintf(stderr, "text.c:%d: %s\n%s\n", __LINE__, #x, current);                              \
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

static void compare(duckdb_connection c, const char *sql, bool direct, size_t budget) {
    current = sql;
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, sql, &p));
    dc_statement *s = dc_stmt(p);
    duckdb_result a[2] = {0};
    for (int j = 0; j < 2; j++) {
        teal_run_options opt = {.no_prune = j != 0, .max_bytes = j ? 0 : budget};
        column_sink sink = {.stmt = s};
        teal_output *out = NULL;
        teal_status rc = r_run_into(s->db->catalog, s->program, NULL, 0, &opt, &out, NULL, &sink);
        if (rc)
            fprintf(stderr, "mode %d: %s\n", j, teal_status_string(rc));
        CHECK(!rc);
        CHECK((sink.result.internal_data != NULL) == (direct && !j));
        if (sink.result.internal_data)
            a[j] = sink.result;
        else
            CHECK(!dc_result(a + j, s, out, 0));
        teal_output_destroy(out);
    }
    duckdb_destroy_prepare(&p);
    CHECK(duckdb_column_count(a) == duckdb_column_count(a + 1));
    CHECK(duckdb_row_count(a) == duckdb_row_count(a + 1));
    for (idx_t j = 0; j < duckdb_column_count(a); j++) {
        CHECK(duckdb_column_type(a, j) == duckdb_column_type(a + 1, j));
        for (idx_t i = 0; i < duckdb_row_count(a); i++) {
            bool missing = duckdb_value_is_null(a, j, i);
            CHECK(missing == duckdb_value_is_null(a + 1, j, i));
            if (missing)
                continue;
            if (duckdb_column_type(a, j) == DUCKDB_TYPE_VARCHAR) {
                duckdb_string x = duckdb_value_string_internal(a, j, i);
                duckdb_string y = duckdb_value_string_internal(a + 1, j, i);
                CHECK(x.size == y.size && !memcmp(x.data, y.data, x.size + 1));
            } else {
                CHECK(duckdb_value_int64(a, j, i) == duckdb_value_int64(a + 1, j, i));
            }
        }
    }
    duckdb_destroy_result(a);
    duckdb_destroy_result(a + 1);
}

static const char *const labels[] = {"東京",
                                     NULL,
                                     "",
                                     "aaa",
                                     "aa",
                                     "A",
                                     "é",
                                     "é",
                                     "NULL",
                                     "a'a",
                                     "twelve bytes",
                                     "thirteen byte",
                                     "long common prefix 2",
                                     "long common prefix 1"};
enum { COUNT = sizeof(labels) / sizeof(labels[0]), ROWS = 16384 };

static void populate(duckdb_connection c) {
    setup(c, "CREATE TABLE t(i BIGINT, tag VARCHAR)");
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, "INSERT INTO t VALUES (?,?)", &p));
    for (int i = 0; i < ROWS; i++) {
        const char *tag = labels[i % COUNT];
        CHECK(!duckdb_bind_int64(p, 1, i));
        CHECK(!(tag ? duckdb_bind_varchar(p, 2, tag) : duckdb_bind_null(p, 2)));
        CHECK(!duckdb_execute_prepared(p, NULL));
    }
    duckdb_destroy_prepare(&p);
    column_store *table = r_find(dc_conn(c)->db->catalog, "t")->store;
    CHECK(table->coded && table->dict.count == COUNT - 1);
    CHECK(dc_conn(c)->db->memory.used < ROWS * 16u);
}

static void filters(duckdb_connection c) {
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, "SELECT COUNT(*) FROM t WHERE tag=?", &p));
    for (unsigned i = 0; i <= COUNT; i++) {
        const char *s = i == COUNT ? "absent" : labels[i];
        CHECK(!(s ? duckdb_bind_varchar(p, 1, s) : duckdb_bind_null(p, 1)));
        duckdb_result r;
        CHECK(!duckdb_execute_prepared(p, &r));
        int expected = !s || i == COUNT ? 0 : (ROWS + COUNT - 1 - (int)i) / COUNT;
        CHECK(duckdb_value_int64(&r, 0, 0) == expected);
        duckdb_destroy_result(&r);
    }
    duckdb_destroy_prepare(&p);
    compare(c, "SELECT i,tag FROM t WHERE tag='a''a'", true, 0);
    compare(c, "SELECT tag FROM t WHERE tag='not present'", true, 0);
    compare(c, "SELECT tag FROM t WHERE tag<>'' LIMIT 4189 OFFSET 127", true, 0);
    compare(c, "SELECT tag,i FROM t WHERE tag IS NULL", true, 0);
    compare(c, "SELECT tag FROM t WHERE tag IS NOT NULL", true, 0);
    compare(c, "SELECT i FROM t WHERE tag<'é'", true, 0);
    compare(c, "SELECT i FROM t WHERE tag>='long common prefix 1'", true, 0);
    compare(c, "SELECT tag,tag AS second FROM t WHERE i>=11 AND i<7800", true, 0);
    compare(c, "SELECT tag,i FROM t LIMIT 257", false, 24000);
    compare(c, "SELECT tag,COUNT(*),SUM(i)::BIGINT FROM t GROUP BY tag", false, 65536);
    compare(c, "SELECT tag,i%3,COUNT(*) FROM t GROUP BY tag,i%3 ORDER BY tag DESC NULLS FIRST,i%3",
            false, 65536);
    compare(c, "SELECT i%5,COUNT(tag),MIN(tag),MAX(tag) FROM t GROUP BY i%5", false, 65536);
    compare(c, "SELECT COUNT(DISTINCT tag),MIN(tag),MAX(tag) FROM t", false, 0);
    compare(c, "SELECT tag FROM t ORDER BY tag LIMIT 30", false, 0);
}

static void joins(duckdb_connection c) {
    setup(c, "CREATE TABLE d(label VARCHAR, rate BIGINT)");
    setup(c,
          "INSERT INTO d VALUES ('absent',1),('aaa',2),('東京',3),('',4),(NULL,5),('東京',6),('é',7)");
    /* A non-aligned slice with duplicate build keys crosses several batches. */
    const char *slice =
        "SELECT f.i,d.rate FROM t f JOIN d ON f.tag=d.label WHERE f.i>=13 AND f.i<4132";
    compare(c, slice, true, 0);
    compare(c,
            "SELECT f.tag,d.label,d.rate FROM t f LEFT JOIN d ON f.tag=d.label "
            "WHERE f.i>=12 AND f.i<2000",
            true, 0);
    compare(c,
            "SELECT f.tag,d.label,COUNT(*),COUNT(d.label),SUM(d.rate)::BIGINT FROM t f LEFT JOIN d "
            "ON f.tag=d.label GROUP BY f.tag,d.label",
            false, 65536);
    compare(c,
            "SELECT f.tag,MIN(d.label),MAX(d.rate) FROM t f JOIN d ON f.tag=d.label "
            "WHERE d.label<>'東京' GROUP BY f.tag",
            false, 65536);
    compare(c, "SELECT f.tag,d.label FROM t f LEFT JOIN d ON f.tag=d.label WHERE d.label IS NULL", true,
            0);
    setup(c, "INSERT INTO d SELECT tag,i FROM t WHERE i>=0 AND i<4000");
    compare(c, "SELECT f.tag,d.rate FROM t f JOIN d ON f.tag=d.label WHERE f.i>=0 AND f.i<20", true, 0);
    compare(c,
            "SELECT COUNT(*),SUM(d.rate)::BIGINT FROM t f JOIN d ON f.tag=d.label "
            "WHERE f.i>=0 AND f.i<20",
            false, 0);
    setup(c, "CREATE TABLE e(k VARCHAR)");
    compare(c, "SELECT t.tag,e.k FROM t LEFT JOIN e ON t.tag=e.k LIMIT 100", true, 0);
    compare(c, "SELECT COUNT(*) FROM e JOIN t ON e.k=t.tag", false, 0);
    /* A NULL payload and a second block must use the general gather path. */
    setup(c, "INSERT INTO d VALUES ('aaa',NULL)");
    compare(c, "SELECT f.i,d.rate FROM t f JOIN d ON f.tag=d.label WHERE f.i>=3 AND f.i<8", true, 0);
    setup(c, "INSERT INTO d SELECT 'unused',i FROM t");
    setup(c, "INSERT INTO d VALUES ('aaa',-123)");
    compare(c, "SELECT f.i,d.rate FROM t f JOIN d ON f.tag=d.label WHERE f.i>=3 AND f.i<8", true, 0);
    setup(c, "DROP TABLE e");
    setup(c, "DROP TABLE d");
}

static void growth(duckdb_connection c) {
    setup(c, "CREATE TABLE unique_labels(s VARCHAR,n INTEGER)");
    setup(c, "INSERT INTO unique_labels VALUES ('preserved',-1)");
    dc_database *db = dc_conn(c)->db;
    column_store *store = r_find(db->catalog, "unique_labels")->store;
    size_t bytes = db->memory.used;
    size_t capacity = store->dict.capacity;
    duckdb_result r;
    CHECK(duckdb_query(c,
                       "INSERT INTO unique_labels SELECT i::VARCHAR,"
                       "CASE WHEN i=1000 THEN 2147483648 ELSE i END FROM t ORDER BY i",
                       &r));
    CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_CONVERSION);
    duckdb_destroy_result(&r);
    CHECK(db->memory.used == bytes && store->dict.capacity == capacity);
    CHECK(store->dict.count == 1 && store->n == 1);
    r = query(c, "SELECT s FROM unique_labels WHERE s='preserved'");
    CHECK(duckdb_row_count(&r) == 1);
    duckdb_destroy_result(&r);
    setup(c, "INSERT INTO unique_labels SELECT i::VARCHAR,i FROM t ORDER BY i");
    CHECK(store->dict.count == ROWS + 1);
    compare(c, "SELECT s,n FROM unique_labels", true, 0);
    compare(c, "SELECT s,COUNT(*) FROM unique_labels GROUP BY s ORDER BY s LIMIT 63", false, 0);
    compare(c, "SELECT s::INTEGER AS numeric_key FROM unique_labels WHERE n>=0 AND n<500", false, 0);
    compare(c, "SELECT a.tag,b.s FROM t a LEFT JOIN unique_labels b ON a.tag=b.s LIMIT 50", true, 0);
    setup(c, "DROP TABLE unique_labels");
}

static void budgets(void) {
    duckdb_config cfg = NULL;
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    CHECK(!duckdb_create_config(&cfg));
    CHECK(!duckdb_set_config(cfg, "memory_limit", "4KiB"));
    CHECK(!duckdb_open_ext(NULL, &db, cfg, NULL));
    CHECK(!duckdb_connect(db, &c));
    setup(c, "CREATE TABLE tiny(s VARCHAR)");
    setup(c, "INSERT INTO tiny VALUES ('x'),(''),(NULL),('x')");
    CHECK(!r_find(dc_conn(c)->db->catalog, "tiny")->store->coded);
    compare(c, "SELECT s FROM tiny WHERE s='x'", false, 0);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    CHECK(!duckdb_set_config(cfg, "memory_limit", "16KiB"));
    CHECK(!duckdb_open_ext(NULL, &db, cfg, NULL));
    CHECK(!duckdb_connect(db, &c));
    setup(c, "CREATE TABLE budget(s VARCHAR,u VARCHAR)");
    duckdb_prepared_statement p;
    CHECK(!duckdb_prepare(c, "INSERT INTO budget VALUES(?,?)", &p));
    dc_database *internal = dc_conn(c)->db;
    column_store *t = r_find(internal->catalog, "budget")->store;
    CHECK(t->coded);
    char text[250];
    memset(text, 'x', sizeof(text));
    for (int i = 0; i < 200; i++) {
        text[0] = (char)('A' + i % 26);
        text[1] = (char)('a' + i / 26);
        CHECK(!duckdb_bind_varchar_length(p, 1, text, sizeof(text)));
        text[2] = 'Y';
        CHECK(!duckdb_bind_varchar_length(p, 2, text, sizeof(text)));
        text[2] = 'x';
        size_t before = internal->memory.used;
        size_t words = t->dict.count;
        duckdb_result r;
        if (duckdb_execute_prepared(p, &r)) {
            CHECK(duckdb_result_error_type(&r) == DUCKDB_ERROR_OUT_OF_MEMORY);
            duckdb_destroy_result(&r);
            CHECK(t->dict.count == words && t->n == (size_t)i && before == internal->memory.used);
            break;
        }
        duckdb_destroy_result(&r);
    }
    CHECK(t->n > 0 && t->n < 200);
    duckdb_destroy_prepare(&p);
    setup(c, "DROP TABLE budget");
    CHECK(!internal->memory.used);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    duckdb_destroy_config(&cfg);
}

int main(void) {
    budgets();
    duckdb_database db;
    duckdb_connection c;
    CHECK(!duckdb_open(NULL, &db));
    CHECK(!duckdb_connect(db, &c));
    populate(c);
    filters(c);
    joins(c);
    growth(c);
    duckdb_result r = query(c, "SELECT tag FROM t");
    duckdb_data_chunk chunk = duckdb_fetch_chunk(r);
    CHECK(chunk);
    duckdb_destroy_result(&r);
    r = query(c, "SELECT tag FROM t WHERE i<20");
    setup(c, "DROP TABLE t");
    CHECK(!dc_conn(c)->db->memory.used);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    for (int i = 0; i < COUNT; i++) {
        duckdb_string text = duckdb_value_string_internal(&r, 0, i);
        if (labels[i])
            CHECK(text.data && text.size == strlen(labels[i]) && !strcmp(text.data, labels[i]));
        else
            CHECK(!text.data);
    }
    duckdb_destroy_result(&r);
    duckdb_vector vector = duckdb_data_chunk_get_vector(chunk, 0);
    uint64_t *valid = duckdb_vector_get_validity(vector);
    duckdb_string_t *strings = duckdb_vector_get_data(vector);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(chunk); i++) {
        const char *word = labels[i % COUNT];
        CHECK(duckdb_validity_row_is_valid(valid, i) == (word != NULL));
        if (!word)
            continue;
        CHECK(duckdb_string_t_length(strings[i]) == strlen(word));
        CHECK(duckdb_string_is_inlined(strings[i]) == (strlen(word) <= 12));
        CHECK(!memcmp(duckdb_string_t_data(strings + i), word, strlen(word)));
    }
    duckdb_destroy_data_chunk(&chunk);
    printf("Teal dictionary and text batch tests passed (%u assertions)\n", checks);
    return 0;
}
