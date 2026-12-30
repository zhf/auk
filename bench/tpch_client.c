/* One unchanged client object per host, one provider per process. */
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "api_client.h"
#include <string.h>
#include <sys/resource.h>
#if defined(SHARED_CLIENT) && defined(__APPLE__)
#include <mach/mach.h>
#endif
#ifndef SHARED_CLIENT
#include "adapter.h"
static bool no_prune;
#endif

static uint64_t peak_rss(void) {
    struct rusage usage;
    check(!getrusage(RUSAGE_SELF, &usage), "peak RSS");
    uint64_t bytes = (uint64_t)usage.ru_maxrss;
    /* FTLC 0.5.5 exposes KiB even on Darwin. The host macOS C library
     * reports bytes. Compare with /usr/bin/time -l when changing FTLC. */
#if defined(__linux__) || defined(__FTLC__)
    bytes *= 1024;
#endif
    return bytes;
}

/* Live process RSS is a snapshot. The high-water mark alone cannot
 * distinguish retained table data from transient loader allocations. */
static void sample_rss(const char *name) {
#if defined(SHARED_CLIENT) && defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    check(task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS,
          "resident memory");
    printf("%s\t%" PRIu64 "\n", name, (uint64_t)info.resident_size);
#else
    (void)name;
#endif
}

typedef duckdb_state (*register_file)(duckdb_connection, const char *, const char *, const char *,
                                      char **);

static void load(duckdb_connection c, register_file reg) {
    FILE *f = fopen("schema.tsv", "r");
    check(f != NULL, "fixture manifest");
    char buf[4096], sql[4096];
    unsigned count = 0;
    uint64_t elapsed = 0;
    while (fgets(buf, sizeof(buf), f)) {
        char *table = strtok(buf, "\t"), *rows = strtok(NULL, "\t"), *types = strtok(NULL, "\t"),
             *ddl = strtok(NULL, "\n");
        check(table && rows && types && ddl, "schema");
        uint64_t start = now();
        if (reg) {
            char name[80], path[128], *error = NULL;
            snprintf(name, sizeof(name), "src_%s", table);
            snprintf(path, sizeof(path), "%s.csv", table);
            duckdb_state rc = reg(c, name, path, types, &error);
            check(!rc, error);
            snprintf(sql, sizeof(sql), "CREATE TABLE %s AS SELECT * FROM %s", table, name);
            setup(c, sql);
        } else {
            snprintf(sql, sizeof(sql), "CREATE TABLE %s (%s)", table, ddl);
            setup(c, sql);
            snprintf(sql, sizeof(sql), "COPY %s FROM '%s.csv' (FORMAT CSV,HEADER true)", table, table);
            setup(c, sql);
        }
        elapsed += now() - start;
        snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s", table);
        duckdb_prepared_statement p = prepare(c, sql);
        duckdb_result r;
        check(!duckdb_execute_prepared(p, &r), "verify load");
        check(duckdb_value_int64(&r, 0, 0) == strtoll(rows, NULL, 10), "fixture row count");
        duckdb_destroy_result(&r);
        duckdb_destroy_prepare(&p);
        count++;
    }
    check(!ferror(f) && count == 8, "fixture count");
    fclose(f);
    printf("load_ns\t%" PRIu64 "\n", elapsed);
}

static void print_hex(const char *s) {
    if (!s) {
        putchar('-');
        return;
    }
    static const char digits[] = "0123456789abcdef";
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        putchar(digits[c >> 4]);
        putchar(digits[c & 15]);
    }
}
static void report(duckdb_result *r) {
    idx_t cols = duckdb_column_count(r);
    printf("types");
    for (idx_t j = 0; j < cols; j++) {
        duckdb_type t = duckdb_column_type(r, j);
        printf("\t%d", t);
        if (t == DUCKDB_TYPE_DECIMAL) {
            duckdb_logical_type type = duckdb_column_logical_type(r, j);
            printf("(%u,%u)", (unsigned)duckdb_decimal_width(type),
                   (unsigned)duckdb_decimal_scale(type));
            duckdb_destroy_logical_type(&type);
        }
    }
    putchar('\n');
    for (idx_t i = 0; i < duckdb_row_count(r); i++) {
        printf("row");
        for (idx_t j = 0; j < cols; j++) {
            putchar('\t');
            if (duckdb_value_is_null(r, j, i))
                putchar('-');
            else {
                char *v = duckdb_value_varchar(r, j, i);
                check(v != NULL, "value conversion");
                print_hex(v);
                duckdb_free(v);
            }
        }
        putchar('\n');
    }
}
static duckdb_state execute(duckdb_prepared_statement p, duckdb_result *r) {
#ifndef SHARED_CLIENT
    if (no_prune) {
        dc_statement *s = dc_stmt(p);
        teal_run_options options = {.no_prune = true, .max_bytes = s->db->options.max_bytes};
        teal_output *rows = NULL;
        teal_error error = {0};
        teal_status rc = teal_run(s->db->catalog, s->program, NULL, 0, &options, &rows, &error);
        if (!rc)
            rc = dc_result(r, s, rows, 0);
        teal_output_destroy(rows);
        return rc ? dc_status(r, rc, &error) : DuckDBSuccess;
    }
#endif
    return duckdb_execute_prepared(p, r);
}

static void run(duckdb_connection c, int nr, int samples) {
    char path[64], sql[16384];
    snprintf(path, sizeof(path), "q%d.sql", nr);
    FILE *f = fopen(path, "r");
    check(f != NULL, "query file");
    size_t n = fread(sql, 1, sizeof(sql), f);
    check(n && n < sizeof(sql) && !ferror(f), "query size");
    fclose(f);
    sql[n] = 0;
    printf("query\t%d\n", nr);
    fflush(stdout);
    duckdb_prepared_statement p = NULL;
    uint64_t begin = now();
    duckdb_state prepared = duckdb_prepare(c, sql, &p);
    printf("prepare_ns\t%" PRIu64 "\n", now() - begin);
    if (prepared) {
        printf("prepare\t");
        print_hex(duckdb_prepare_error(p));
        putchar('\n');
    } else {
        for (int i = 0; i <= samples; i++) {
            duckdb_result r = {0};
            uint64_t start = now();
            duckdb_state state = execute(p, &r);
            uint64_t ns = now() - start;
            if (state) {
                printf("execute\t");
                print_hex(duckdb_result_error(&r));
                putchar('\n');
                duckdb_destroy_result(&r);
                break;
            }
            printf("%s\t%" PRIu64 "\n", i ? "ns" : "first_ns", ns);
            report(&r);
            duckdb_destroy_result(&r);
        }
    }
    duckdb_destroy_prepare(&p);
    fflush(stdout);
}
int run_tpch(register_file reg, int samples, int first, int last, const char *memory, int defaults,
             const char *workers) {
    duckdb_database db = NULL;
    duckdb_connection c = NULL;
    duckdb_config config = NULL;
    uint64_t begin = now();
    check(!duckdb_create_config(&config), "config");
    if (workers && strcmp(workers, "1"))
        check(!duckdb_set_config(config, reg ? "teal_workers" : "threads", workers), "workers");
    else if (!defaults)
        check(!duckdb_set_config(config, "threads", "1"), "threads");
    check(!duckdb_set_config(config, "memory_limit", memory), "memory_limit");
    const char *wide = getenv("TEAL_WIDE_DECIMALS");
    if (reg && wide && !strcmp(wide, "1"))
        check(!duckdb_set_config(config, "teal_wide_decimals", "true"), "wide decimals");
    check(!duckdb_open_ext(NULL, &db, config, NULL) && !duckdb_connect(db, &c), "open");
    duckdb_destroy_config(&config);
    printf("open_ns\t%" PRIu64 "\n", now() - begin);
    sample_rss("open_rss_bytes");
    load(c, reg);
    sample_rss("load_rss_bytes");
    printf("load_peak_bytes\t%" PRIu64 "\n", peak_rss());
    for (int nr = first; nr <= last; nr++)
        run(c, nr, samples);
    sample_rss("end_rss_bytes");
    printf("peak_bytes\t%" PRIu64 "\n", peak_rss());
    fflush(stdout);
    duckdb_disconnect(&c);
    duckdb_close(&db);
    return 0;
}
#ifndef SHARED_CLIENT
int main(int argc, char **argv) {
    no_prune = argc > 5 && atoi(argv[5]);
    return run_tpch(teal_duckdb_register_file, argc > 1 ? atoi(argv[1]) : 0,
                    argc > 2 ? atoi(argv[2]) : 1, argc > 3 ? atoi(argv[3]) : 22,
                    argc > 4 ? argv[4] : "512MiB", 0, argc > 6 ? argv[6] : NULL);
}
#endif
