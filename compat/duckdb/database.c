#include "adapter.h"
#include "integer.h"

char *dc_copy(const char *s, size_t n) {
    if (!s || n == SIZE_MAX) return NULL;
    char *p = malloc(n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = 0;
    }
    return p;
}

void *duckdb_malloc(size_t n) { return malloc(n); }
void duckdb_free(void *p) { free(p); }
const char *duckdb_library_version(void) { return "Auk " AUK_VERSION " (DuckDB C subset)"; }

static const char *const flags[][2] = {
    {"memory_limit", "Bytes available to one query or to the in-memory tables"},
    {"default_null_order", "NULLS_FIRST or NULLS_LAST"},
    {"access_mode", "READ_ONLY, READ_WRITE or AUTOMATIC"},
    {"auk_workers", "Maximum workers for eligible queries and CSV imports (1-16)"},
    {"auk_wide_decimals", "Use DuckDB decimal result widths up to 38 digits"},
    {"threads", "Single-thread compatibility setting"}};
static dc_options defaults(void) {
    return (dc_options){.max_bytes = AUK_DEFAULT_QUERY_BYTES,
                        .sql = {.dialect = AUK_DUCKDB_2, .compact_decimals = true}};
}
size_t duckdb_config_count(void) { return sizeof(flags) / sizeof(flags[0]); }
duckdb_state duckdb_get_config_flag(size_t i, const char **key, const char **description) {
    if (i >= duckdb_config_count()) return DuckDBError;
    if (key) *key = flags[i][0];
    if (description) *description = flags[i][1];
    return DuckDBSuccess;
}
duckdb_state duckdb_create_config(duckdb_config *out) {
    if (!out) return DuckDBError;
    *out = calloc(1, sizeof(**out));
    if (!*out) return DuckDBError;
    dc_options *opt = malloc(sizeof(*opt));
    if (!opt) {
        free(*out);
        *out = NULL;
        return DuckDBError;
    }
    *opt = defaults();
    (*out)->internal_ptr = opt;
    return DuckDBSuccess;
}
void duckdb_destroy_config(duckdb_config *cfg) {
    if (!cfg || !*cfg) return;
    free((*cfg)->internal_ptr);
    free(*cfg);
    *cfg = NULL;
}

static size_t memory_size(const char *s) {
    size_t n = strspn(s, "0123456789");
    int64_t v;
    if (!auk_parse_i64(s, n, &v) || v < 1) return 0;
    s += n;
    while (*s == ' ') s++;
    size_t scale = 1;
    if (!strcasecmp(s, "KB")) scale = 1000;
    else if (!strcasecmp(s, "MB")) scale = 1000000;
    else if (!strcasecmp(s, "GB")) scale = 1000000000;
    else if (!strcasecmp(s, "KiB")) scale = 1024;
    else if (!strcasecmp(s, "MiB")) scale = 1048576;
    else if (!strcasecmp(s, "GiB")) scale = 1073741824;
    else if (*s && strcasecmp(s, "B")) return 0;
    return (uint64_t)v > SIZE_MAX / scale ? 0 : (size_t)v * scale;
}
duckdb_state duckdb_set_config(duckdb_config cfg, const char *key, const char *value) {
    if (!cfg || !key || !value) return DuckDBError;
    dc_options *opt = cfg->internal_ptr;
    if (!strcasecmp(key, "memory_limit") || !strcasecmp(key, "max_memory")) {
        size_t n = memory_size(value);
        if (!n) return DuckDBError;
        opt->max_bytes = n;
    } else if (!strcasecmp(key, "default_null_order")) {
        if (!strcasecmp(value, "nulls_first")) opt->sql.nulls_first = true;
        else if (!strcasecmp(value, "nulls_last")) opt->sql.nulls_first = false;
        else return DuckDBError;
    } else if (!strcasecmp(key, "access_mode")) {
        if (!strcasecmp(value, "read_only")) opt->read_only = true;
        else if (!strcasecmp(value, "read_write") || !strcasecmp(value, "automatic")) opt->read_only = false;
        else return DuckDBError;
        opt->explicit_write = !strcasecmp(value, "read_write");
    } else if (!strcasecmp(key, "auk_wide_decimals")) {
        if (!strcasecmp(value, "true")) opt->sql.compact_decimals = false;
        else if (!strcasecmp(value, "false")) opt->sql.compact_decimals = true;
        else return DuckDBError;
    } else if (!strcasecmp(key, "auk_workers")) {
        int64_t threads;
        if (!auk_parse_i64(value, strlen(value), &threads) || threads < 1 || threads > R_WORKERS)
            return DuckDBError;
        opt->workers = (unsigned)threads;
    } else if (strcasecmp(key, "threads") || strcmp(value, "1")) return DuckDBError;
    return DuckDBSuccess;
}

void dc_retain(dc_database *db) { atomic_fetch_add(&db->refs, 1); }
void dc_release(dc_database *db) {
    if (!db || atomic_fetch_sub(&db->refs, 1) != 1) return;
    if (db->catalog) {
        for (int i = 0; i < db->catalog->n; i++) dc_free_columns(db->catalog->entries[i].store);
        auk_catalog_destroy(db->catalog);
    }
    dc_disk_close(db);
    pthread_rwlock_destroy(&db->lock);
    free(db);
}

static duckdb_state failure(char **error, const char *message) {
    if (error) *error = dc_copy(message, strlen(message));
    return DuckDBError;
}
duckdb_state duckdb_open_ext(const char *path, duckdb_database *out, duckdb_config cfg, char **error) {
    if (error) *error = NULL;
    if (!out) return failure(error, "missing database output");
    *out = NULL;
    bool file = path && *path && strcmp(path, ":memory:");
    const char *ext = file ? strrchr(path, '.') : NULL;
    bool durable = ext && !strcmp(ext, ".aukdb");
    bool duck = ext && !strcasecmp(ext, ".duckdb");
    if (file && !durable && !duck) {
        if (!ext || (strcmp(ext, ".auk") && strcmp(ext, ".aukpack")))
            return failure(error, "Auk opens :memory:, .aukdb catalogs or existing .auk, .aukpack or .duckdb files");
    }
    dc_database *db = calloc(1, sizeof(*db));
    if (!db) return failure(error, "out of memory");
    if (pthread_rwlock_init(&db->lock, NULL)) {
        free(db);
        return failure(error, "lock initialization failed");
    }
    atomic_init(&db->refs, 1);
    db->handle.internal_ptr = db;
    db->options = cfg ? *(dc_options *)cfg->internal_ptr : defaults();
    db->memory.max = db->options.max_bytes;
    auk_error e = {0};
    auk_status rc = auk_catalog_create(&db->catalog);
    if (!rc) db->catalog->workers = db->options.workers;
    if (!rc && durable) rc = dc_disk_open(db, path, &e);
    else if (!rc && duck) {
        db->options.read_only = true;
        rc = db->options.explicit_write ? AUK_READ_ONLY : auk_catalog_attach_duckdb(db->catalog, path, NULL, &e);
    }
    else if (!rc && file) {
        db->options.read_only = true;
        rc = auk_catalog_file(db->catalog, "events", path, NULL, &e);
        auk_storage_info info;
        if (!rc && !auk_catalog_info(db->catalog, "events", &info) && (info.recovered || info.tail_bytes)) {
            rc = AUK_CORRUPT;
            e.message = "native file requires recovery inspection with auk info";
        }
    }
    if (rc) {
        dc_release(db);
        return failure(error, e.message ? e.message : auk_status_string(rc));
    }
    *out = &db->handle;
    return DuckDBSuccess;
}
duckdb_state duckdb_open(const char *path, duckdb_database *out) { return duckdb_open_ext(path, out, NULL, NULL); }
void duckdb_close(duckdb_database *db) {
    if (!db || !*db) return;
    dc_release((*db)->internal_ptr);
    *db = NULL;
}
duckdb_state duckdb_connect(duckdb_database db, duckdb_connection *out) {
    if (!out) return DuckDBError;
    *out = NULL;
    if (!db) return DuckDBError;
    dc_connection *c = calloc(1, sizeof(*c));
    if (!c) return DuckDBError;
    atomic_init(&c->refs, 1);
    c->handle.internal_ptr = c;
    c->db = db->internal_ptr;
    dc_retain(c->db);
    *out = &c->handle;
    return DuckDBSuccess;
}
void duckdb_disconnect(duckdb_connection *conn) {
    if (!conn || !*conn) return;
    dc_connection *c = dc_conn(*conn);
    pthread_rwlock_wrlock(&c->db->lock);
    if (c->state != DC_IDLE) dc_rollback(c);
    c->disconnected = true;
    pthread_rwlock_unlock(&c->db->lock);
    dc_session_release(c);
    *conn = NULL;
}
duckdb_state auk_duckdb_register_file(duckdb_connection h, const char *name, const char *path,
                                       const char *csv_types, char **error) {
    if (error) *error = NULL;
    if (!h || !name || !path) return failure(error, "missing connection, name or path");
    dc_database *db = dc_conn(h)->db;
    auk_error e = {0};
    if (pthread_rwlock_wrlock(&db->lock)) return failure(error, "catalog lock unavailable");
    auk_status rc = dc_conn(h)->state == DC_IDLE ? auk_catalog_file(db->catalog, name, path, csv_types, &e)
                                                  : AUK_INCOMPATIBLE;
    auk_storage_info info;
    if (!rc && !auk_catalog_info(db->catalog, name, &info) && (info.recovered || info.tail_bytes)) {
        r_remove_source(db->catalog, (size_t)db->catalog->n - 1);
        rc = AUK_CORRUPT;
        e.message = "native file requires recovery inspection with auk info";
    }
    if (!rc) db->generation++;
    pthread_rwlock_unlock(&db->lock);
    return rc ? failure(error, e.message ? e.message : auk_status_string(rc)) : DuckDBSuccess;
}
