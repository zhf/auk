#include "teal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

static teal_statement *prepare(const teal_table *table, const teal_table *lookup, const char *sql) {
    teal_statement *s;
    CHECK(teal_prepare_ex(table, lookup, TEAL_NATIVE, sql, strlen(sql), &s, NULL) == TEAL_OK);
    return s;
}

static void time_values(void) {
    const char *dates[] = {"0001-01-01","1600-02-29","1900-03-01","1969-12-31","1970-01-01",
                           "2000-02-29","2024-12-31","9999-12-31"};
    char buf[40];
    int64_t v;
    for (size_t i = 0; i < sizeof(dates)/sizeof(*dates); ++i) {
        CHECK(teal_parse_temporal(TEAL_DATE, dates[i], 10, &v) == TEAL_OK);
        CHECK(teal_format_temporal(TEAL_DATE, v, buf, sizeof(buf)) == TEAL_OK && !strcmp(buf, dates[i]));
    }
    CHECK(teal_parse_temporal(TEAL_TIMESTAMP, "1969-12-31T23:59:59.999999Z", 27, &v) == TEAL_OK && v == -1);
    CHECK(teal_format_temporal(TEAL_TIMESTAMP, v, buf, sizeof(buf)) == TEAL_OK);
    CHECK(!strcmp(buf,"1969-12-31T23:59:59.999999Z"));
    CHECK(teal_parse_temporal(TEAL_TIMESTAMP,"1970-01-01T01:00:00+01:00",25,&v) == TEAL_OK && v == 0);
    CHECK(teal_parse_temporal(TEAL_DATE, "1900-02-29", 10, &v) == TEAL_INPUT);
    CHECK(teal_format_temporal(TEAL_DATE, 0, buf, 9) == TEAL_INVALID);
    CHECK(teal_format_temporal(TEAL_DATE, INT64_MAX, buf, sizeof(buf)) == TEAL_INVALID);
}

static void owned_text(const char *path) {
    int64_t keys[] = {1,2,3,4,5};
    char label[] = "猫";
    teal_value v[] = {{.type=TEAL_TEXT,.as.text=label}, {.type=TEAL_TEXT,.as.text="one"},
                      {.type=TEAL_TEXT,.as.text=""}, {.is_null=true}, {.type=TEAL_TEXT,.as.text="one"}};
    teal_table *t;
    CHECK(teal_table_create_typed((teal_column){keys,NULL}, v, TEAL_TEXT, 5, 2, &t) == TEAL_OK);
    label[0] = 0;
    teal_db *db;
    CHECK(teal_db_create_typed(path,t,TEAL_TEXT,3,&db,NULL) == TEAL_OK);
    teal_snapshot *pin, *latest;
    CHECK(teal_db_snapshot(db,&pin) == TEAL_OK);
    CHECK(teal_snapshot_info(pin).amount_type == TEAL_TEXT);
    CHECK(teal_db_append(db,t,NULL) == TEAL_OK);
    CHECK(teal_db_append(db,teal_snapshot_table(pin),NULL) == TEAL_OK);
    teal_table_destroy(t);
    teal_db_close(db);
    CHECK(teal_db_open(path,false,&db,NULL) == TEAL_OK);
    CHECK(teal_db_snapshot(db,&latest) == TEAL_OK);
    teal_db_close(db);
    CHECK(teal_snapshot_info(latest).rows == 15);
    teal_statement *a = prepare(teal_snapshot_table(pin),NULL,
        "SELECT event_id,COALESCE(amount,'isn''t here') FROM events");
    teal_statement *b = prepare(teal_snapshot_table(latest),NULL,
        "SELECT amount,COUNT(*) FROM events GROUP BY amount");
    teal_rows one, two;
    CHECK(teal_execute_rows(a,NULL,0,true,4096,&one) == TEAL_OK);
    CHECK(teal_execute_rows(b,NULL,0,true,4096,&two) == TEAL_OK);
    teal_release(a);
    teal_release(b);
    teal_snapshot_release(pin);
    teal_snapshot_release(latest);
    CHECK(one.row_count == 5 && two.row_count == 4 && two.types[0] == TEAL_TEXT);
    teal_value cell;
    CHECK(!teal_row_value(&one.rows[0],1,one.types[1],&cell) && !strcmp(cell.as.text,"猫"));
    CHECK(!teal_row_value(&one.rows[3],1,one.types[1],&cell) && !strcmp(cell.as.text,"isn't here"));
    CHECK(!teal_row_value(&two.rows[0],0,two.types[0],&cell) && !cell.is_null && !*cell.as.text);
    CHECK(two.rows[1].values[1] == 6 && two.rows[3].nulls == 1);
    teal_rows_destroy(&one);
    teal_rows_destroy(&two);
    CHECK(!remove(path));
}

static void external(const char *path) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    fputs("event_id,amount\n,ignored\n", f);
    for (int i = 0; i < 17000; ++i) fprintf(f,"%d,%s\n", i%1000, i%2 ? "猫" : "even");
    CHECK(!fclose(f));
    teal_disk_lookup *d;
    CHECK(teal_disk_lookup_open(path,TEAL_CSV,TEAL_TEXT,&d,NULL) == TEAL_OK);
    CHECK(teal_disk_lookup_bytes(d) > 500000);
    CHECK(!remove(path));
    int64_t ids[] = {2,3,5000};
    teal_table *t;
    teal_column col = {ids,NULL};
    CHECK(!teal_table_create(col,col,3,2,&t));
    teal_statement *s = prepare(t,teal_disk_lookup_table(d),
        "SELECT e.event_id,l.amount FROM events e LEFT JOIN lookup l ON e.event_id=l.event_id");
    teal_cursor *cursor;
    CHECK(teal_execute_cursor(s,NULL,0,true,1024,&cursor) == TEAL_OK);
    teal_cursor_info info = teal_cursor_metadata(cursor);
    CHECK(info.join_bytes == teal_disk_lookup_bytes(d) && info.row_count == 35 && info.spill_runs > 1);
    teal_release(s);
    teal_disk_lookup_destroy(d);
    for (size_t i = 0; i < 35; ++i) {
        teal_row row;
        teal_value v;
        size_t n;
        CHECK(!teal_cursor_read(cursor,&row,1,&n) && n == 1);
        CHECK(!teal_row_value(&row,1,info.types[1],&v));
        CHECK(i == 34 ? v.is_null : !strcmp(v.as.text,i < 17 ? "even" : "猫"));
    }
    teal_cursor_close(cursor);
    s = prepare(t,t,"SELECT COUNT(*) FROM events e JOIN lookup l ON e.event_id=l.event_id");
    CHECK(teal_execute_cursor(s,NULL,0,true,sizeof(teal_row),&cursor) == TEAL_OK);
    CHECK(teal_cursor_metadata(cursor).join_bytes > 0);
    teal_row row;
    size_t n;
    CHECK(!teal_cursor_read(cursor,&row,1,&n) && n == 1 && row.values[0] == 3);
    teal_cursor_close(cursor);
    teal_release(s);
    teal_table_destroy(t);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    time_values();
    owned_text(argv[1]);
    external(argv[1]);
    printf("Teal schema and external join tests passed (%zu assertions)\n", checks);
    return 0;
}
