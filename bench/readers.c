/* One closed-loop driver built twice. Only the optional reference build
 * includes DuckDB. Timing includes retrieval and release on both paths. */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef WITH_DUCKDB
#include "reference/baseline/duckdb.h"
#else
#include "teal.h"
#endif

enum { ROWS = 1048576, WIDTH = 4096, WARMUPS = 20, GROUPS = 32, K = 10, MAX_READERS = 16 };
enum { RANGE, GROUP, TOP };
static const char *const names[] = {"range", "group32", "top10"};
#define FILTER " FROM events WHERE event_id >= ? AND event_id < ?"
static const char *const sql[] = {
    "SELECT CAST(SUM(amount) AS BIGINT)" FILTER,
    "SELECT event_id % 32, CAST(SUM(amount) AS BIGINT)" FILTER
    " GROUP BY event_id % 32 ORDER BY event_id % 32",
    "SELECT event_id, amount" FILTER " ORDER BY amount DESC NULLS LAST, event_id ASC LIMIT 10"
};

static void require(int ok, const char *reason) {
    if (!ok) {
        fprintf(stderr, "reader benchmark failed: %s\n", reason ? reason : "unknown error");
        exit(EXIT_FAILURE);
    }
}

static uint64_t now(void) {
    struct timespec t;
    require(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "clock");
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

typedef struct {
    int64_t cells[GROUPS * 2];
} answer;

/* Precompute answers from the logical rows without using either database.
 * For top-K insert into a sorted list, visiting ties in increasing ID order. */
static answer expected(int query, int64_t lo) {
    answer a = {0};
    for (int64_t id = lo; id < lo + WIDTH; ++id) {
        int64_t amount = id % 1009 + 1;
        if (query == RANGE) a.cells[0] += amount;
        else if (query == GROUP) {
            size_t j = (size_t)(id % GROUPS) * 2;
            a.cells[j] = id % GROUPS;
            a.cells[j + 1] += amount;
        } else if (amount > a.cells[K * 2 - 1]) {
            size_t j = (K - 1) * 2;
            while (j && amount > a.cells[j - 1]) {
                a.cells[j] = a.cells[j - 2];
                a.cells[j + 1] = a.cells[j - 1];
                j -= 2;
            }
            a.cells[j] = id;
            a.cells[j + 1] = amount;
        }
    }
    return a;
}

#ifdef WITH_DUCKDB
typedef struct { duckdb_database db; duckdb_connection master; } database;
typedef struct { duckdb_connection c; duckdb_prepared_statement stmt; } prepared;

static void setup(database *d, const char *command) {
    duckdb_result r = {0};
    duckdb_state rc = duckdb_query(d->master, command, &r);
    require(rc == DuckDBSuccess, duckdb_result_error(&r));
    duckdb_destroy_result(&r);
}

static void open_table(database *d, int multiplier) {
    require(duckdb_open(NULL, &d->db) == DuckDBSuccess, "open");
    require(duckdb_connect(d->db, &d->master) == DuckDBSuccess, "connect");
    setup(d, "SET preserve_insertion_order=true");
    char command[512];
    snprintf(command, sizeof(command),
             "CREATE TABLE events AS SELECT x AS event_id, x %% 1009 + 1 AS amount "
             "FROM (SELECT (i * %d::BIGINT) %% %d AS x FROM range(%d) AS r(i) ORDER BY i) t",
             multiplier, ROWS, ROWS);
    setup(d, command);
}

static void close_table(database *d) {
    duckdb_disconnect(&d->master);
    duckdb_close(&d->db);
}

static void prepare(database *d, int query, prepared *p) {
    require(duckdb_connect(d->db, &p->c) == DuckDBSuccess, "reader connection");
    duckdb_state rc = duckdb_prepare(p->c, sql[query], &p->stmt);
    require(rc == DuckDBSuccess, duckdb_prepare_error(p->stmt));
}

static void release(prepared *p) {
    duckdb_destroy_prepare(&p->stmt);
    duckdb_disconnect(&p->c);
}

static void execute(prepared *p, int64_t lo, size_t rows, size_t cols, answer *a) {
    duckdb_result r = {0};
    require(duckdb_bind_int64(p->stmt, 1, lo) == DuckDBSuccess &&
            duckdb_bind_int64(p->stmt, 2, lo + WIDTH) == DuckDBSuccess, "bind");
    duckdb_state rc = duckdb_execute_prepared(p->stmt, &r);
    require(rc == DuckDBSuccess, duckdb_result_error(&r));
    require(duckdb_column_count(&r) == cols, "column count");
    size_t offset = 0;
    duckdb_data_chunk chunk;
    while ((chunk = duckdb_fetch_chunk(r)) != NULL) {
        size_t n = duckdb_data_chunk_get_size(chunk);
        require(n <= rows - offset, "extra rows");
        for (size_t c = 0; c < cols; ++c) {
            require(duckdb_column_type(&r, c) == DUCKDB_TYPE_BIGINT, "column type");
            duckdb_vector column = duckdb_data_chunk_get_vector(chunk, c);
            uint64_t *validity = duckdb_vector_get_validity(column);
            int64_t *data = duckdb_vector_get_data(column);
            for (size_t i = 0; i < n; ++i) {
                require(!validity || duckdb_validity_row_is_valid(validity, i), "NULL");
                a->cells[(offset + i) * cols + c] = data[i];
            }
        }
        offset += n;
        duckdb_destroy_data_chunk(&chunk);
    }
    require(!duckdb_result_error(&r) && offset == rows, "fetch");
    duckdb_destroy_result(&r);
}
#else
typedef struct { teal_table *table; int64_t *ids, *amounts; } database;
typedef struct { teal_statement *stmt; } prepared;

static void check(teal_status rc) {
    require(rc == TEAL_OK, teal_status_string(rc));
}

static void open_table(database *d, int multiplier) {
    d->ids = malloc(ROWS * sizeof(int64_t));
    d->amounts = malloc(ROWS * sizeof(int64_t));
    require(d->ids && d->amounts, "columns");
    for (int64_t i = 0; i < ROWS; ++i) {
        d->ids[i] = i * multiplier % ROWS;
        d->amounts[i] = d->ids[i] % 1009 + 1;
    }
    check(teal_table_create((teal_column){d->ids, NULL}, (teal_column){d->amounts, NULL},
                            ROWS, TEAL_DEFAULT_BLOCK_ROWS, &d->table));
}

static void close_table(database *d) {
    teal_table_destroy(d->table);
    free(d->ids);
    free(d->amounts);
}

static void prepare(database *d, int query, prepared *p) {
    check(teal_prepare(d->table, sql[query], strlen(sql[query]), &p->stmt, NULL));
}

static void release(prepared *p) {
    teal_release(p->stmt);
}

static void execute(prepared *p, int64_t lo, size_t rows, size_t cols, answer *a) {
    int64_t bounds[] = {lo, lo + WIDTH};
    teal_rows r;
    check(teal_execute_rows(p->stmt, bounds, 2, true, TEAL_DEFAULT_QUERY_BYTES, &r));
    require(r.row_count == rows && r.column_count == cols && r.rows_matched == WIDTH, "shape");
    for (size_t i = 0; i < rows; ++i) {
        require(!r.rows[i].nulls, "NULL");
        for (size_t c = 0; c < cols; ++c) a->cells[i * cols + c] = r.rows[i].values[c];
    }
    teal_rows_destroy(&r);
}
#endif

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    uint64_t time;
    int remaining;
} gate;

static void init_gate(gate *g, int readers) {
    g->remaining = readers;
    require(!pthread_mutex_init(&g->lock, NULL) && !pthread_cond_init(&g->ready, NULL), "gate");
}

static void arrive(gate *g) {
    pthread_mutex_lock(&g->lock);
    if (!--g->remaining) {
        g->time = now();
        pthread_cond_broadcast(&g->ready);
    } else {
        while (g->remaining) pthread_cond_wait(&g->ready, &g->lock);
    }
    pthread_mutex_unlock(&g->lock);
}

static void destroy_gate(gate *g) {
    pthread_mutex_destroy(&g->lock);
    pthread_cond_destroy(&g->ready);
}

typedef struct {
    database *db;
    gate *start, *finish;
    double *us;
    int samples, query, index, trial;
} reader;

static void *run_reader(void *arg) {
    reader *r = arg;
    prepared p = {0};
    prepare(r->db, r->query, &p);
    size_t rows = r->query == RANGE ? 1 : r->query == GROUP ? GROUPS : K;
    size_t cols = r->query == RANGE ? 1 : 2;
    int n = WARMUPS + r->samples;
    int64_t *bounds = malloc((size_t)n * sizeof(*bounds));
    answer *answers = malloc((size_t)n * sizeof(*answers));
    require(bounds && answers, "oracle");
    uint32_t seed = 379u + 457u * r->index + 8651u * r->trial;
    for (int i = 0; i < n; ++i) {
        seed = seed * 1664525u + 1013904223u;
        bounds[i] = seed % (ROWS - WIDTH + 1);
        answers[i] = expected(r->query, bounds[i]);
    }
    for (int i = 0; i < n; ++i) {
        if (i == WARMUPS) arrive(r->start);
        answer actual;
        uint64_t start = now();
        execute(&p, bounds[i], rows, cols, &actual);
        uint64_t end = now();
        require(!memcmp(actual.cells, answers[i].cells, rows * cols * sizeof(int64_t)),
                "answer differs from independent reference");
        if (i >= WARMUPS) r->us[i - WARMUPS] = (double)(end - start) / 1000;
    }
    arrive(r->finish);
    free(answers);
    free(bounds);
    release(&p);
    return NULL;
}

static int compare_us(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void measure(database *d, const char *layout, int query, int readers, int samples,
                    int trial, const char *engine) {
    int n = readers * samples;
    double *us = malloc((size_t)n * sizeof(*us));
    require(us != NULL, "latencies");
    pthread_t threads[MAX_READERS];
    reader tasks[MAX_READERS];
    gate start, finish;
    init_gate(&start, readers);
    init_gate(&finish, readers);
    for (int j = 0; j < readers; ++j) {
        tasks[j] = (reader){d, &start, &finish, us + j * samples, samples, query, j, trial};
        require(!pthread_create(&threads[j], NULL, run_reader, &tasks[j]), "pthread_create");
    }
    for (int j = 0; j < readers; ++j) require(!pthread_join(threads[j], NULL), "pthread_join");
    require(finish.time > start.time, "invalid wall time");
    double seconds = (double)(finish.time - start.time) / 1e9;
    destroy_gate(&start);
    destroy_gate(&finish);
    qsort(us, (size_t)n, sizeof(*us), compare_us);
    printf("%s,%d,%s,%s,%d,%d,%.2f,%.2f,%.2f,%.2f\n",
           engine, trial, layout, names[query], readers, n, us[(n*50+99)/100-1],
           us[(n*95+99)/100-1], us[(n*99+99)/100-1], n/seconds);
    fflush(stdout);
    free(us);
}

int run_readers(int samples, int trial, int defaults) {
    require(samples > 0 && samples <= 10000 && trial > 0 && trial <= 100, "sample/trial range");
#ifdef WITH_DUCKDB
    const char *engine = defaults ? "duckdb-default" : "duckdb";
#else
    (void)defaults;
    const char *engine = "teal";
#endif
    for (int layout = 0; layout < 2; ++layout) {
        int scattered = (layout + trial - 1) % 2;
        database d = {0};
        open_table(&d, scattered ? 15485863 : 1);
        for (int j = 0; j < 3; ++j) {
            int readers = 1 << (2 * ((j + trial - 1) % 3));
#ifdef WITH_DUCKDB
            if (!defaults) {
                char setting[64];
                snprintf(setting, sizeof(setting), "SET threads=%d", readers);
                setup(&d, setting);
            }
#endif
            for (int k = 0; k < 3; ++k)
                measure(&d, scattered ? "scattered" : "ordered", (k + trial - 1) % 3,
                        readers, samples, trial, engine);
        }
        close_table(&d);
    }
    return 0;
}

#ifndef WITH_DUCKDB
int main(int argc, char **argv) {
    if (argc == 1) puts("engine,trial,layout,query,readers,checks,p50_us,p95_us,p99_us,qps");
    return run_readers(argc > 1 ? atoi(argv[1]) : 200, argc > 2 ? atoi(argv[2]) : 1, 0);
}
#endif
