/* Compare mixed-key spill runs with a separately sorted list of ordinals. */
#define _POSIX_C_SOURCE 200809L
#include "catalog.h"
#include "storage.h"
#include <limits.h>

static unsigned checks;
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        checks++;                                                                                       \
        if (!(x)) {                                                                                     \
            fprintf(stderr, "external_test.c:%d: %s\n", __LINE__, #x);                                  \
            exit(1);                                                                                    \
        }                                                                                               \
    } while (0)
enum { N = 8193 };
static int ids[N];
static int64_t key(int i) {
    return i % 29 == 0 ? INT64_MIN : i % 43 == 0 ? INT64_MAX : i * 941 % 37 - 18;
}
static double secondary(int i) {
    if (i % 3 == 0)
        return i % 2 ? 0.0 : -0.0;
    return (double)(i * 919 % 23 - 11) / 8;
}
static int cmp(const void *x, const void *y) {
    int i = *(const int *)x, j = *(const int *)y;
    if ((i % 19 == 0) != (j % 19 == 0))
        return i % 19 == 0 ? -1 : 1;
    if (i % 19 && key(i) != key(j))
        return key(i) > key(j) ? -1 : 1;
    if ((i % 11 == 0) != (j % 11 == 0))
        return i % 11 == 0 ? 1 : -1;
    if (i % 11 && secondary(i) != secondary(j))
        return secondary(i) < secondary(j) ? -1 : 1;
    return (i > j) - (i < j);
}
static void sorted(size_t budget) {
    workspace w = {.max = budget, .spill = true};
    row_store s = {.work = &w, .width = 3, .keys = 2, .limit = UINT64_MAX};
    s.types[0] = KIND(TEAL_BIGINT);
    s.types[1] = KIND(TEAL_DOUBLE);
    s.types[2] = KIND(TEAL_BIGINT);
    s.key[0] = (sort_key){.index = 0, .desc = 1, .first = 1};
    s.key[1] = (sort_key){.index = 1};
    for (int i = 0; i < N; i++) {
        ids[i] = i;
        cell row[] = {{.as.i = key(i), .is_null = i % 19 == 0},
                      {.as.real = secondary(i), .is_null = i % 11 == 0},
                      {.as.i = i}};
        CHECK(!r_store_add(&s, row));
    }
    CHECK(s.radix == (budget >= 16384));
    CHECK(!r_finish(&s));
    CHECK(w.stats.runs > 8 && s.runs == 1 && w.peak <= budget);
    qsort(ids, N, sizeof(*ids), cmp);
    row_iter it = {.store = &s};
    const cell *row = NULL;
    for (int i = 0; i < N; i++) {
        CHECK(!r_next(&it, &row) && row);
        CHECK(row[2].as.i == ids[i]);
        CHECK(row[0].is_null == (ids[i] % 19 == 0));
        CHECK(row[1].is_null == (ids[i] % 11 == 0));
        if (i % 271 == 0) {
            row_iter second = {.store = &s, .position = it.position, .offset = it.offset};
            const cell *next = NULL;
            CHECK(!r_next(&second, &next) && next && next[2].as.i == ids[i + 1]);
            r_end_iter(&second);
        }
    }
    CHECK(!r_next(&it, &row) && !row);
    r_end_iter(&it);
    r_clean(&s);
    CHECK(!w.used);
}
static void wide(void) {
    workspace w = {.max = 16384, .spill = true};
    row_store s = {.work = &w, .width = 1, .keys = 1, .limit = UINT64_MAX};
    s.types[0] = KIND(TEAL_TEXT);
    char text[12001];
    memset(text, 'a', sizeof(text));
    for (int i = 0; i < 71; i++) {
        text[0] = (char)('A' + (i * 7) % 9);
        cell x = {.as.text = text, .length = sizeof(text)};
        CHECK(!r_store_add(&s, &x));
    }
    CHECK(!s.radix && s.runs > 64);
    CHECK(!r_finish(&s));
    row_iter it = {.store = &s};
    char last = 0;
    for (int i = 0; i < 71; i++) {
        const cell *v;
        CHECK(!r_next(&it, &v) && v && v->length == sizeof(text));
        CHECK(v->as.text[0] >= last && !memcmp(v->as.text + 1, text + 1, sizeof(text) - 1));
        last = v->as.text[0];
    }
    r_end_iter(&it);
    r_clean(&s);
    CHECK(!w.used);
}
static void damaged(int mode) {
    workspace w = {.max = 512, .spill = true};
    row_store s = {.work = &w, .width = 1, .keys = 1, .limit = UINT64_MAX};
    s.types[0] = KIND(TEAL_BIGINT);
    for (int i = 0; i < 25; i++) {
        cell v = {.as.i = i};
        CHECK(!r_store_add(&s, &v));
        CHECK(!r_flush(&s));
    }
    CHECK(!r_seal(s.file));
    /* Flip the last byte of a checked record, or invalidate the first
     * run's byte count. Also test corruption after a successful merge. */
    if (mode == 2)
        CHECK(!r_finish(&s));
    if (mode == 1) {
        uint64_t n = UINT64_MAX;
        CHECK(!teal_write_at(s.file->fd, sizeof(n), (const uint8_t *)&n, sizeof(n)));
    } else {
        uint8_t bad = 1;
        CHECK(!teal_write_at(s.file->fd, s.file->length - 1, &bad, 1));
    }
    if (mode == 2) {
        row_iter it = {.store = &s};
        const cell *row;
        for (int i = 0; i < 24; i++)
            CHECK(!r_next(&it, &row) && row);
        CHECK(r_next(&it, &row) == TEAL_CORRUPT);
        r_end_iter(&it);
    } else
        CHECK(r_finish(&s) == TEAL_CORRUPT);
    r_clean(&s);
    CHECK(!w.used);
}
int main(void) {
    sorted(1024);
    sorted(32768);
    wide();
    for (int i = 0; i < 3; i++)
        damaged(i);
    printf("Teal external sort passed (%u assertions)\n", checks);
    return 0;
}
