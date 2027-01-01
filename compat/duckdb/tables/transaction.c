#include "adapter.h"

/* The catalog lock protects this list and version ownership. Snapshots share
 * unchanged tables. Registered files are borrowed from the always-live database
 * catalog, where they cannot be dropped or modified. */
struct dc_snapshot {
    dc_snapshot *next;
    auk_catalog view;
    struct {
        char name[AUK_NAME];
        uint64_t revision;
    } original[R_TABLES];
    int count, original_macros;
};

void dc_session_retain(dc_connection *c) { atomic_fetch_add(&c->refs, 1); }
void dc_session_release(dc_connection *c) {
    if (c && atomic_fetch_sub(&c->refs, 1) == 1) {
        dc_release(c->db);
        free(c);
    }
}
auk_catalog *dc_view(dc_connection *c) { return c->snapshot ? &c->snapshot->view : c->db->catalog; }

auk_status dc_pin(dc_connection *c) {
    if (c->state != DC_ACTIVE || c->snapshot) return AUK_OK;
    dc_snapshot *snap = calloc(1, sizeof(*snap));
    if (!snap) return AUK_NO_MEMORY;
    snap->view = *c->db->catalog;
    snap->original_macros = snap->view.macro_count;
    for (int i = 0; i < snap->view.n; ++i) {
        const source *src = snap->view.entries + i;
        if (!src->store) continue;
        ++src->store->shares;
        strcpy(snap->original[snap->count].name, src->spec.name);
        snap->original[snap->count++].revision = src->store->revision;
    }
    snap->next = c->db->snapshots;
    c->db->snapshots = c->snapshot = snap;
    return AUK_OK;
}

void dc_rollback(dc_connection *c) {
    dc_snapshot *snap = c->snapshot;
    if (snap) {
        dc_snapshot **link = &c->db->snapshots;
        while (*link != snap) link = &(*link)->next;
        *link = snap->next;
        for (int i = 0; i < snap->view.n; ++i) dc_free_columns(snap->view.entries[i].store);
        free(snap);
        c->snapshot = NULL;
        ++c->db->generation;
    }
    ++c->epoch;
    c->state = DC_IDLE;
}

static uint64_t original(const dc_snapshot *s, const char *name) {
    for (int i = 0; i < s->count; ++i)
        if (!strcasecmp(s->original[i].name, name)) return s->original[i].revision;
    return 0;
}

static uint64_t current(const auk_catalog *catalog, const char *name) {
    const source *src = r_find(catalog, name);
    return !src ? 0 : src->store ? src->store->revision : UINT64_MAX;
}

/* Recheck on publication as well. DDL can invalidate an uncommitted row edit.
 * For now two simultaneous edits of different rows can also conflict. */
bool dc_conflict(dc_connection *c, const char *name, bool drop) {
    if (c->snapshot && original(c->snapshot, name) != current(c->db->catalog, name)) return true;
    for (dc_snapshot *s = c->db->snapshots; s; s = s->next) {
        if (s == c->snapshot) continue;
        uint64_t before = original(s, name), after = current(&s->view, name);
        if (after != before && !(drop && before && after)) return true;
    }
    return false;
}

auk_status dc_writable(source *src) {
    if (!src->store->shares) return AUK_OK;
    column_store *copy = dc_empty_like(src->store);
    if (!copy) return AUK_NO_MEMORY;
    auk_status rc = dc_copy_rows(copy, src->store);
    if (rc) dc_free_columns(copy);
    else {
        dc_free_columns(src->store);
        src->store = copy;
    }
    return rc;
}

static duckdb_error_type commit(dc_connection *c) {
    dc_snapshot *s = c->snapshot;
    if (!s || c->state == DC_ABORTED) return DUCKDB_ERROR_INVALID;
    auk_catalog *live = c->db->catalog;
    int count = live->n;
    /* Validate the complete write set and capacity before changing any slot. */
    for (int i = 0; i < s->count; ++i) {
        const char *name = s->original[i].name;
        uint64_t after = current(&s->view, name);
        if (after == s->original[i].revision) continue;
        if (current(live, name) != s->original[i].revision) return DUCKDB_ERROR_TRANSACTION;
        if (!after) --count;
    }
    for (int i = 0; i < s->view.n; ++i) {
        const source *src = s->view.entries + i;
        if (src->store && !original(s, src->spec.name)) {
            if (r_find(live, src->spec.name)) return DUCKDB_ERROR_TRANSACTION;
            ++count;
        }
    }
    if (count > R_TABLES) return DUCKDB_ERROR_OUT_OF_MEMORY;
    bool macros = s->view.macro_count != s->original_macros;
    if (macros && s->original_macros != live->macro_count) return DUCKDB_ERROR_TRANSACTION;
    /* Prepare a borrowed catalog. Until sync succeeds the current catalog
     * and the transaction each retain their original references. */
    auk_catalog *next = malloc(sizeof(*next));
    if (!next) return DUCKDB_ERROR_OUT_OF_MEMORY;
    *next = *live;
    if (macros) {
        memcpy(next->macros, s->view.macros, sizeof(next->macros));
        next->macro_count = s->view.macro_count;
    }
    bool changed = macros;
    for (int i = 0; i < s->count; ++i) {
        const char *name = s->original[i].name;
        if (!r_find(&s->view, name)) {
            source *slot = r_find(next, name);
            *slot = next->entries[--next->n];
            next->entries[next->n] = (source){0};
            changed = true;
        }
    }
    for (int i = 0; i < s->view.n; ++i) {
        source *src = s->view.entries + i;
        if (!src->store || src->store->revision == original(s, src->spec.name)) continue;
        source *slot = r_find(next, src->spec.name);
        if (!slot) slot = next->entries + next->n++;
        *slot = *src;
        changed = true;
    }
    auk_status rc = changed && c->db->disk ? dc_disk_write(c->db, next) : AUK_OK;
    if (!rc && changed) {
        for (int i = 0; i < live->n; ++i) {
            source *old = live->entries + i;
            const source *slot = r_find(next, old->spec.name);
            if (old->store && (!slot || slot->store != old->store)) dc_free_columns(old->store);
        }
        for (int i = 0; i < s->view.n; ++i) {
            source *src = s->view.entries + i;
            if (src->store && src->store->revision != original(s, src->spec.name)) src->store = NULL;
        }
        *live = *next;
    }
    free(next);
    return dc_error_type(rc);
}

/* Durable autocommit uses the same publication path as explicit transactions.
 * A successful flush does not end the application's Appender lifetime. */
auk_status dc_auto_begin(dc_connection *c, bool *automatic) {
    *automatic = c->state == DC_IDLE && c->db->disk;
    if (*automatic) c->state = DC_ACTIVE;
    return dc_pin(c);
}

duckdb_error_type dc_auto_end(dc_connection *c, bool automatic, bool failed) {
    if (!automatic) return DUCKDB_ERROR_INVALID;
    duckdb_error_type error = failed ? DUCKDB_ERROR_INVALID : commit(c);
    dc_rollback(c);
    --c->epoch;
    return error;
}

duckdb_state dc_control(dc_statement *s, duckdb_result *out) {
    dc_connection *c = s->session;
    bool begin = s->command == DC_BEGIN;
    bool finish = s->command == DC_COMMIT || s->command == DC_ROLLBACK;
    if ((begin && c->state != DC_IDLE) || (finish && c->state == DC_IDLE) || (begin && c->disconnected))
        return dc_fail(out, DUCKDB_ERROR_TRANSACTION,
                       begin ? "cannot start a transaction" : "no transaction is active");
    auk_status rc = dc_result(out, s, NULL, 0);
    if (rc) return dc_status(out, rc, NULL);
    if (s->command == DC_MACRO || s->command == DC_CHECKPOINT || s->command == DC_ATTACH) {
        auk_error e = {0};
        bool automatic = false;
        if (c->db->options.read_only) rc = AUK_READ_ONLY;
        else if (s->command == DC_ATTACH) {
            if (c->state != DC_IDLE || c->db->disk) rc = AUK_INCOMPATIBLE;
            else rc = auk_catalog_attach_duckdb(c->db->catalog, s->sql, s->target, &e);
        } else if (s->command == DC_CHECKPOINT) {
            if (c->state != DC_IDLE) rc = AUK_INVALID;
            else if (c->db->disk) rc = dc_disk_write(c->db, c->db->catalog);
        } else {
            rc = dc_auto_begin(c, &automatic);
            if (!rc) rc = auk_catalog_macro(dc_view(c), s->sql, &e);
            if (dc_auto_end(c, automatic, rc != AUK_OK)) rc = AUK_IO;
        }
        if (rc) {
            if (out) duckdb_destroy_result(out);
            return dc_status(out, rc, &e);
        }
        ++c->db->generation;
    } else if (begin) {
        c->state = DC_ACTIVE;
        ++c->epoch;
        if (c->db->immediate && (rc = dc_pin(c))) {
            dc_rollback(c);
            if (out) duckdb_destroy_result(out);
            return dc_status(out, rc, NULL);
        }
    } else if (finish) {
        duckdb_error_type error = s->command == DC_COMMIT ? commit(c) : DUCKDB_ERROR_INVALID;
        dc_rollback(c);
        if (error) {
            if (out) duckdb_destroy_result(out);
            return dc_fail(out, error, "transaction could not publish its catalog changes");
        }
    } else if (s->command == DC_NULLS) {
        c->db->options.sql.nulls_first = s->conditional;
        ++c->db->generation;
    } else c->db->immediate = s->conditional;
    return DuckDBSuccess;
}
