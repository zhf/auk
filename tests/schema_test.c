#include "auk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

static auk_statement *prepare(const auk_table *table, const auk_table *lookup, const char *sql) {
    auk_statement *s;
    CHECK(auk_prepare_ex(table, lookup, AUK_NATIVE, sql, strlen(sql), &s, NULL) == AUK_OK);
    return s;
}

static void time_values(void) {
    const char *dates[] = {"0001-01-01","1600-02-29","1900-03-01","1969-12-31","1970-01-01",
                           "2000-02-29","2024-12-31","9999-12-31"};
    char buf[40];
    int64_t v;
    for (size_t i = 0; i < sizeof(dates)/sizeof(*dates); ++i) {
        CHECK(auk_parse_temporal(AUK_DATE, dates[i], 10, &v) == AUK_OK);
        CHECK(auk_format_temporal(AUK_DATE, v, buf, sizeof(buf)) == AUK_OK && !strcmp(buf, dates[i]));
    }
    CHECK(auk_parse_temporal(AUK_TIMESTAMP, "1969-12-31T23:59:59.999999Z", 27, &v) == AUK_OK && v == -1);
    CHECK(auk_format_temporal(AUK_TIMESTAMP, v, buf, sizeof(buf)) == AUK_OK);
    CHECK(!strcmp(buf,"1969-12-31T23:59:59.999999Z"));
    CHECK(auk_parse_temporal(AUK_TIMESTAMP,"1970-01-01T01:00:00+01:00",25,&v) == AUK_OK && v == 0);
    CHECK(auk_parse_temporal(AUK_DATE, "1900-02-29", 10, &v) == AUK_INPUT);
    CHECK(auk_format_temporal(AUK_DATE, 0, buf, 9) == AUK_INVALID);
    CHECK(auk_format_temporal(AUK_DATE, INT64_MAX, buf, sizeof(buf)) == AUK_INVALID);
}

static void owned_text(const char *path) {
    int64_t keys[] = {1,2,3,4,5};
    char label[] = "猫";
    auk_value v[] = {{.type=AUK_TEXT,.as.text=label}, {.type=AUK_TEXT,.as.text="one"},
                      {.type=AUK_TEXT,.as.text=""}, {.is_null=true}, {.type=AUK_TEXT,.as.text="one"}};
    auk_table *t;
    CHECK(auk_table_create_typed((auk_column){keys,NULL}, v, AUK_TEXT, 5, 2, &t) == AUK_OK);
    label[0] = 0;
    auk_db *db;
    CHECK(auk_db_create_typed(path,t,AUK_TEXT,3,&db,NULL) == AUK_OK);
    auk_snapshot *pin, *latest;
    CHECK(auk_db_snapshot(db,&pin) == AUK_OK);
    CHECK(auk_snapshot_info(pin).amount_type == AUK_TEXT);
    CHECK(auk_db_append(db,t,NULL) == AUK_OK);
    CHECK(auk_db_append(db,auk_snapshot_table(pin),NULL) == AUK_OK);
    auk_table_destroy(t);
    auk_db_close(db);
    CHECK(auk_db_open(path,false,&db,NULL) == AUK_OK);
    CHECK(auk_db_snapshot(db,&latest) == AUK_OK);
    auk_db_close(db);
    CHECK(auk_snapshot_info(latest).rows == 15);
    auk_statement *a = prepare(auk_snapshot_table(pin),NULL,
        "SELECT event_id,COALESCE(amount,'isn''t here') FROM events");
    auk_statement *b = prepare(auk_snapshot_table(latest),NULL,
        "SELECT amount,COUNT(*) FROM events GROUP BY amount");
    auk_rows one, two;
    CHECK(auk_execute_rows(a,NULL,0,true,4096,&one) == AUK_OK);
    CHECK(auk_execute_rows(b,NULL,0,true,4096,&two) == AUK_OK);
    auk_release(a);
    auk_release(b);
    auk_snapshot_release(pin);
    auk_snapshot_release(latest);
    CHECK(one.row_count == 5 && two.row_count == 4 && two.types[0] == AUK_TEXT);
    auk_value cell;
    CHECK(!auk_row_value(&one.rows[0],1,one.types[1],&cell) && !strcmp(cell.as.text,"猫"));
    CHECK(!auk_row_value(&one.rows[3],1,one.types[1],&cell) && !strcmp(cell.as.text,"isn't here"));
    CHECK(!auk_row_value(&two.rows[0],0,two.types[0],&cell) && !cell.is_null && !*cell.as.text);
    CHECK(two.rows[1].values[1] == 6 && two.rows[3].nulls == 1);
    auk_rows_destroy(&one);
    auk_rows_destroy(&two);
    CHECK(!remove(path));
}

static void external(const char *path) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    fputs("event_id,amount\n,ignored\n", f);
    for (int i = 0; i < 17000; ++i) fprintf(f,"%d,%s\n", i%1000, i%2 ? "猫" : "even");
    CHECK(!fclose(f));
    auk_disk_lookup *d;
    CHECK(auk_disk_lookup_open(path,AUK_CSV,AUK_TEXT,&d,NULL) == AUK_OK);
    CHECK(auk_disk_lookup_bytes(d) > 500000);
    CHECK(!remove(path));
    int64_t ids[] = {2,3,5000};
    auk_table *t;
    auk_column col = {ids,NULL};
    CHECK(!auk_table_create(col,col,3,2,&t));
    auk_statement *s = prepare(t,auk_disk_lookup_table(d),
        "SELECT e.event_id,l.amount FROM events e LEFT JOIN lookup l ON e.event_id=l.event_id");
    auk_cursor *cursor;
    CHECK(auk_execute_cursor(s,NULL,0,true,1024,&cursor) == AUK_OK);
    auk_cursor_info info = auk_cursor_metadata(cursor);
    CHECK(info.join_bytes == auk_disk_lookup_bytes(d) && info.row_count == 35 && info.spill_runs > 1);
    auk_release(s);
    auk_disk_lookup_destroy(d);
    for (size_t i = 0; i < 35; ++i) {
        auk_row row;
        auk_value v;
        size_t n;
        CHECK(!auk_cursor_read(cursor,&row,1,&n) && n == 1);
        CHECK(!auk_row_value(&row,1,info.types[1],&v));
        CHECK(i == 34 ? v.is_null : !strcmp(v.as.text,i < 17 ? "even" : "猫"));
    }
    auk_cursor_close(cursor);
    s = prepare(t,t,"SELECT COUNT(*) FROM events e JOIN lookup l ON e.event_id=l.event_id");
    CHECK(auk_execute_cursor(s,NULL,0,true,sizeof(auk_row),&cursor) == AUK_OK);
    CHECK(auk_cursor_metadata(cursor).join_bytes > 0);
    auk_row row;
    size_t n;
    CHECK(!auk_cursor_read(cursor,&row,1,&n) && n == 1 && row.values[0] == 3);
    auk_cursor_close(cursor);
    auk_release(s);
    auk_table_destroy(t);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    time_values();
    owned_text(argv[1]);
    external(argv[1]);
    printf("Auk schema and external join tests passed (%zu assertions)\n", checks);
    return 0;
}
