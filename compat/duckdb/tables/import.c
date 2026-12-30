#include "adapter.h"

typedef struct {
    column_store *store;
    uint8_t columns[TEAL_FIELDS];
    bool identity, bulk;
} import_target;

static teal_status import_row(void *ctx, const cell *v) {
    import_target *load = ctx;
    cell row[TEAL_FIELDS];
    if (!load->identity) {
        for (int j = 0; j < load->store->width; j++) row[j] = v[load->columns[j]];
        v = row;
    }
    return load->bulk ? dc_bulk_row(load->store, v, NULL) : dc_append(load->store, NULL, v);
}

/* Sampling affects representation only. All input fields, including those
 * dropped by a projection, still pass through the same typed CSV reader. */
typedef struct {
    const teal_schema *schema;
    uint64_t seen[TEAL_FIELDS][16];
    unsigned occupied[TEAL_FIELDS];
} sample;

static teal_status observe(void *ctx, const cell *row) {
    sample *s = ctx;
    for (unsigned j = 0; j < s->schema->count; j++) {
        if (s->schema->fields[j].type.id != TEAL_TEXT || row[j].is_null) continue;
        uint32_t h = 2166136261u;
        for (size_t k = 0; k < row[j].length; k++) h = (h ^ (unsigned char)row[j].as.text[k]) * 16777619u;
        uint64_t *slot = &s->seen[j][(h >> 6) & 15];
        uint64_t bit = UINT64_C(1) << (h & 63);
        s->occupied[j] += !(*slot & bit);
        *slot |= bit;
    }
    return TEAL_OK;
}

typedef struct {
    const source *file;
    uint64_t begin, end;
    uint32_t *map;
    import_target load;
    workspace work;
    teal_status rc;
} partition;
static void *read_part(void *arg) {
    partition *p = arg;
    p->rc = r_csv_range(p->file, p->begin, p->end, import_row, &p->load);
    if (!p->rc) dc_seal_block(p->load.store);
    return NULL;
}

/* Intern in input order before workers touch any translated codes. The
 * table dictionary and budget are never modified by the translation loop. */
static bool map_words(partition *p, column_store *to, const dc_dictionary *saved) {
    const dc_dictionary *d = &p->load.store->dict;
    if (!d->count) return true;
    p->map = r_reserve(to->work, (d->count + 1) * sizeof(uint32_t));
    if (!p->map) return false;
    for (size_t i = 1; i <= d->count; i++) {
        cell text = dc_text(d, (uint32_t)i);
        if (dc_intern(&to->dict, saved, to->work, text, p->map + i)) return false;
    }
    return true;
}

static void release_map(partition *p, workspace *w) {
    if (p->map) r_release(w, p->map, (p->load.store->dict.count + 1) * sizeof(uint32_t));
}

static void *recode(void *arg) {
    partition *p = arg;
    const uint32_t *codes = p->map;
    if (!codes) return NULL;
    column_store *from = p->load.store;
    for (dc_block *b = from->first; b; b = b->next) {
        for (int j = 0; j < from->width; j++) {
            if (!dc_coded(from, j)) continue;
            dc_column *col = b->columns + j;
            uint32_t low = UINT32_MAX, high = 0;
            for (size_t i = 0; i < b->count; i++) {
                /* A reused Appender slot may still hold a rolled-back code. */
                uint32_t word = col->index.has_null && !present(col, i) ? 0 : codes[dc_code(col, i)];
                if (col->tiny) ((uint8_t *)col->data)[i] = (uint8_t)word;
                else ((uint32_t *)col->data)[i] = word;
                if (word && word < low) low = word;
                if (word > high) high = word;
            }
            col->index.has_key = false;
            if (high) {
                index_key(&col->index, low);
                index_key(&col->index, high);
            }
        }
    }
    return NULL;
}

/* Appender staging uses full-width codes. Leave the original staging
 * vectors untouched until every intern has succeeded. */
bool dc_recode_blocks(column_store *to, column_store *from, const dc_dictionary *saved) {
    partition p = {.load.store = from};
    bool ok = map_words(&p, to, saved);
    if (ok) recode(&p);
    release_map(&p, to->work);
    return ok;
}

/* A local dictionary can fit in one byte even when its final table codes
 * do not. Charge any widening to the worker and its parent reservation. */
static bool merge_codes(column_store *to, partition *jobs, unsigned n, size_t *charge) {
    workspace *w = to->work;
    bool ok = true;
    for (unsigned i = 0; i < n && ok; i++) {
        partition *p = jobs + i;
        column_store *t = p->load.store;
        ok = map_words(p, to, NULL);
        if (!ok || !p->map || to->dict.count <= UINT8_MAX) continue;
        for (dc_block *b = t->first; b && ok; b = b->next) {
            for (int j = 0; j < t->width; j++) {
                if (!b->columns[j].tiny) continue;
                size_t bytes = b->capacity * sizeof(uint32_t);
                if (bytes > r_available(w) || dc_promote(t, b, j, b->count)) {
                    ok = false;
                    break;
                }
                r_charge(w, bytes);
                *charge += bytes;
            }
        }
    }
    if (ok) dc_parallel(n, recode, jobs, sizeof(*jobs));
    for (unsigned i = 0; i < n; ++i) release_map(jobs + i, w);
    return ok;
}

static bool bulk_import(const source *file, const import_target *target) {
    column_store *out = target->store;
    workspace *w = out->work;
    unsigned workers = out->catalog->workers;
    if (!out->coded || file->kind != R_CSV || r_available(w) < 524288) return false;
    sample sample_data = {.schema = &file->spec.schema};
    uint64_t cuts[R_WORKERS + 1];
    unsigned n = r_csv_split(file, workers ? workers : 1, cuts, observe, &sample_data, 512);
    if (!n) return false;
    uint32_t plain = 0;
    for (int j = 0; j < out->width; j++)
        if (sample_data.occupied[target->columns[j]] > 192) plain |= UINT32_C(1) << j;

    /* Workers never mutate shared budget counters or evict catalog indexes.
     * Reserve their combined charge through dictionary reconciliation. */
    partition jobs[R_WORKERS] = {0};
    size_t budget = r_available(w) / n;
    bool ok = false;
    for (unsigned i = 0; i < n; i++) {
        partition *p = jobs + i;
        p->file = file;
        p->begin = cuts[i];
        p->end = cuts[i + 1];
        p->work.max = budget;
        p->load = *target;
        p->load.bulk = true;
        column_store *t = p->load.store = malloc(sizeof(*t));
        if (!t) goto done;
        *t = *out;
        t->catalog = NULL;
        t->work = &p->work;
        t->plain = plain;
    }
    dc_parallel(n, read_part, jobs, sizeof(partition));
    size_t charge = 0, peak = 0;
    for (unsigned i = 0; i < n; i++) {
        if (jobs[i].rc) goto done;
        charge += jobs[i].work.used;
        peak += jobs[i].work.peak;
    }
    w->used += charge;
    if (w->peak < w->used - charge + peak) w->peak = w->used - charge + peak;
    if (!merge_codes(out, jobs, n, &charge)) {
        dc_end_words(&out->dict, &(dc_dictionary){0}, w, false);
        w->used -= charge;
        goto done;
    }
    out->plain = plain;
    for (unsigned i = 0; i < n; i++) {
        column_store *t = jobs[i].load.store;
        if (!t->n) continue;
        dc_move_blocks(out, t);
        dc_end_words(&t->dict, &(dc_dictionary){0}, w, false);
    }
    ok = true;
done:
    for (unsigned i = 0; i < n; i++) dc_free_columns(jobs[i].load.store);
    return ok;
}

teal_status dc_import(column_store *store, const source *file, const teal_program *p, teal_error *e) {
    import_target target = {.store = store, .identity = true};
    for (int i = 0; i < store->width; i++) {
        target.columns[i] = (uint8_t)p->code[p->steps[0].values[i]].val;
        target.identity &= target.columns[i] == i;
    }
    if (bulk_import(file, &target)) return TEAL_OK;
    return r_scan(file, import_row, &target, e, NULL);
}
