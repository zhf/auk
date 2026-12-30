#include "spill.h"
#include "expr.h"
#include "heap.h"
#include "disk_join.h"

#include <stdlib.h>
#include <string.h>

typedef auk_group group;

typedef struct {
    group *slots;
    size_t used;
    size_t capacity;
} groups;

auk_status auk_row_value(const auk_row *row, size_t column, auk_type type, auk_value *out) {
    if (!row || !out || column >= AUK_MAX_COLUMNS || type < AUK_BIGINT || type > AUK_TIMESTAMP)
        return AUK_INVALID;
    *out = (row->nulls & (1u << column)) ? (auk_value){.type = type, .is_null = true}
                                         : auk_decode_slot(type, row->values[column]);
    return AUK_OK;
}

void auk_rows_destroy(auk_rows *result) {
    if (!result) return;
    auk_free_texts(result->text_owner);
    free(result->rows);
    *result = (auk_rows){0};
}

/* Linear probing with a power-of-two capacity. Mix high bits into the low
 * bits so keys spaced by multiples of the capacity still distribute. */
static group *lookup(groups *g, int64_t key, bool null) {
    size_t i = auk_bucket(key, g->capacity - 1);
    while (g->slots[i].total.count) {
        group *slot = &g->slots[i];
        if (slot->key == key && slot->key_null == null) return slot;
        i = (i + 1) & (g->capacity - 1);
    }
    return &g->slots[i];
}

static auk_status grow_groups(groups *g, size_t budget) {
    size_t capacity = g->capacity ? 2 * g->capacity : 16;
    /* Both tables are live during rehash. */
    if (capacity > budget / sizeof(group) - g->capacity) return AUK_RESOURCE_LIMIT;
    groups next = {calloc(capacity, sizeof(group)), g->used, capacity};
    if (!next.slots) return AUK_NO_MEMORY;
    for (size_t i = 0; i < g->capacity; ++i) {
        group *slot = &g->slots[i];
        if (slot->total.count) *lookup(&next, slot->key, slot->key_null) = *slot;
    }
    free(g->slots);
    *g = next;
    return AUK_OK;
}

static auk_status flush_groups(groups *g, const auk_statement *s, auk_cursor *cursor) {
    size_t n = 0;
    for (size_t i = 0; i < g->capacity; ++i)
        if (g->slots[i].total.count) g->slots[n++] = g->slots[i];
    auk_status rc = auk_spill_groups(cursor, s, g->slots, n);
    if (g->capacity) memset(g->slots, 0, g->capacity * sizeof(group));
    g->used = 0;
    return rc;
}

static auk_status accumulate(groups *g, size_t budget, const auk_statement *s, auk_cursor *cursor, int64_t key,
                              bool null, int64_t amount, bool amount_null) {
    if (s->divisor) key %= s->divisor;
    group *slot = g->capacity ? lookup(g, key, null) : NULL;
    if (!slot || !slot->total.count) {
        if (g->used >= g->capacity - g->capacity / 4) {
            auk_status rc = grow_groups(g, budget);
            if (rc == AUK_RESOURCE_LIMIT && cursor && g->used) rc = flush_groups(g, s, cursor);
            if (rc != AUK_OK) return rc;
            slot = lookup(g, key, null);
        }
        slot->key = key;
        slot->key_null = null;
        ++g->used;
    }
    total_add(&slot->total, amount, amount_null, s->aggregate_mask);
    return AUK_OK;
}

static auk_status write_aggregate(const auk_statement *s, const auk_total *total, auk_aggregate a,
                                   auk_row *row, size_t col) {
    if (a == AUK_AVG_AMOUNT || a == AUK_SUM_DOUBLE) {
        if (!total->nonnull) row->nulls |= (uint8_t)(1u << col);
        else {
            double value = s->aggregate_mask & AUK_FLOATING_SUM ? total->real_sum : (double)total->sum;
            if (a == AUK_AVG_AMOUNT) value /= (double)total->nonnull;
            if (!isfinite(value)) return AUK_NUMERIC_RANGE;
            row->values[col] = encode_double(value);
        }
        return AUK_OK;
    }
    bool missing;
    auk_status rc = auk_final_value(total, a, &row->values[col], &missing);
    if (missing) row->nulls |= (uint8_t)(1u << col);
    return rc;
}

static auk_status keep_group(const auk_statement *s, const group *slot, int64_t threshold, bool *keep) {
    *keep = true;
    if (s->comparison == CMP_NONE) return AUK_OK;
    bool missing;
    int64_t value;
    TRY(auk_final_value(&slot->total, s->having, &value, &missing));
    *keep = !missing && auk_compare(s->comparison, value, threshold);
    return AUK_OK;
}

static auk_status project_group(const auk_statement *s, const group *slot, auk_row *row) {
    row->values[0] = slot->key;
    row->nulls = slot->key_null;
    for (size_t j = 0; j < s->aggregate_count; ++j) {
        TRY(write_aggregate(s, &slot->total, s->aggregates[j], row, j + 1));
    }
    return AUK_OK;
}

auk_status auk_group_output(const auk_statement *s, const auk_group *slot, int64_t threshold, auk_row *row,
                              bool *keep) {
    auk_status rc = keep_group(s, slot, threshold, keep);
    if (rc != AUK_OK || !*keep) return rc;
    return project_group(s, slot, row);
}

static auk_status finish_groups(groups *g, size_t budget, const auk_statement *s, int64_t threshold,
                                 auk_rows *result) {
    if (s->comparison != CMP_NONE) {
        for (size_t i = 0; i < g->capacity; ++i) {
            group *slot = &g->slots[i];
            if (!slot->total.count) continue;
            bool keep;
            TRY(keep_group(s, slot, threshold, &keep));
            if (!keep) {
                slot->total.count = 0;
                --g->used;
            }
        }
    }
    if (!g->used) return AUK_OK;
    size_t remaining = budget - g->capacity * sizeof(group);
    if (g->used > remaining / sizeof(auk_row)) return AUK_RESOURCE_LIMIT;
    result->rows = calloc(g->used, sizeof(auk_row));
    if (!result->rows) return AUK_NO_MEMORY;
    for (size_t i = 0; i < g->capacity; ++i) {
        const group *slot = &g->slots[i];
        if (!slot->total.count) continue;
        TRY(project_group(s, slot, &result->rows[result->row_count++]));
    }
    return AUK_OK;
}

/* A positive comparison puts a later (worse) candidate at the heap root.
 * NULL placement is independent of direction. Never subtract signed keys. */
static int compare_column(const auk_row *a, const auk_row *b, size_t column, bool desc, bool nulls_first,
                          bool text) {
    unsigned bit = 1u << column;
    bool an = (a->nulls & bit) != 0, bn = (b->nulls & bit) != 0;
    if (an != bn) return an == nulls_first ? -1 : 1;
    if (an || a->values[column] == b->values[column]) return 0;
    int cmp = slot_order(a->values[column], b->values[column], text);
    return desc ? -cmp : cmp;
}

int auk_compare_rows(const auk_statement *s, const auk_row *a, const auk_row *b) {
    if (s->kind == GROUPED)
        return compare_column(a, b, 0, s->descending, s->nulls_first, s->types[0] == AUK_TEXT);
    int order = compare_column(a, b, 1, s->descending, s->nulls_first, s->types[1] == AUK_TEXT);
    return order ? order : compare_column(a, b, 0, s->tie_descending, s->tie_nulls_first, false);
}

#define ROW_BEFORE(s, a, b) (auk_compare_rows(s, &(a), &(b)) < 0)
AUK_HEAP(const auk_statement *, auk_row, ROW_BEFORE)
#undef ROW_BEFORE

static void sort_rows(const auk_statement *s, auk_rows *result, size_t limit) {
    heap_finish(s, result->rows, result->row_count, s->kind != GROUPED && result->row_count >= limit);
}

/* State belongs to one execution. Batches share a single join index, group
 * table, heap and widened totals. No borrowed input rows survive a callback. */
typedef struct {
    auk_total total;
    groups grouped;
    auk_join_index index;
    const auk_disk_lookup *disk;
    auk_disk_probe probe;
    const auk_statement *stmt;
    const int64_t *bounds;
    auk_rows *out;
    auk_cursor *cursor;
    int64_t threshold;
    size_t remaining;
    size_t limit;
    size_t capacity;
    size_t input_rows;
    bool prune;
} execution;

/* Only strings that survive an input callback need a result-owned copy.
 * Interning gives equal group keys one identity across all input batches. */
static auk_status retain(execution *x, int64_t *slot) {
    size_t before = auk_text_bytes(x->out->text_owner);
    size_t used = x->grouped.capacity * sizeof(group) + x->capacity * sizeof(auk_row);
    if (used > x->remaining) return AUK_RESOURCE_LIMIT;
    const char *text = slot_text(*slot);
    auk_status rc = auk_save_text(&x->out->text_owner, text, strlen(text), before + (x->remaining - used), slot);
    /* Even a failed insertion may have allocated the initial hash table.
     * Charge it before a projection flush refunds the current arena. */
    x->remaining -= auk_text_bytes(x->out->text_owner) - before;
    return rc;
}

static auk_status retain_row(execution *x, auk_row *row) {
    for (size_t j = 0; j < x->out->column_count; ++j) {
        if (x->stmt->types[j] != AUK_TEXT || (row->nulls & (1u << j))) continue;
        TRY(retain(x, &row->values[j]));
    }
    return AUK_OK;
}

static auk_status group_value(execution *x, int64_t key, bool key_null, int64_t value, bool missing) {
    const auk_statement *s = x->stmt;
    if (!key_null && s->types[0] == AUK_TEXT) { TRY(retain(x, &key)); }
    if (!missing && (s->aggregate_mask & AUK_TEXT_EXTREMA)) { TRY(retain(x, &value)); }
    return accumulate(&x->grouped, x->remaining, s, x->cursor, key, key_null, value, missing);
}

static auk_status flush_rows(execution *x) {
    bool sorted = x->stmt->kind == TOP_K;
    if (sorted) sort_rows(x->stmt, x->out, x->limit);
    auk_status rc = auk_spill_rows(x->cursor, x->out->rows, x->out->row_count, sorted);
    x->out->row_count = 0;
    if (!sorted) {
        x->remaining += auk_text_bytes(x->out->text_owner);
        auk_free_texts(x->out->text_owner);
        x->out->text_owner = NULL;
    }
    return rc;
}

static auk_status reserve_row(execution *x, size_t limit) {
    if (x->out->row_count < x->capacity) return AUK_OK;
    size_t max_rows = x->remaining / sizeof(auk_row);
    /* Leave space for retained variable-width results in a small cursor. */
    if (x->cursor && max_rows > 1) {
        for (size_t j = 0; j < x->out->column_count; ++j) {
            if (x->stmt->types[j] == AUK_TEXT) {
                max_rows /= 2;
                break;
            }
        }
    }
    if (limit < max_rows) max_rows = limit;
    if (x->capacity >= max_rows) {
        if (x->cursor && x->capacity) return flush_rows(x);
        return AUK_RESOURCE_LIMIT;
    }
    size_t next = x->capacity ? 2 * x->capacity : 16;
    if (next > max_rows) next = max_rows;
    auk_row *rows = realloc(x->out->rows, next * sizeof(*rows));
    if (!rows) return AUK_NO_MEMORY;
    x->out->rows = rows;
    x->capacity = next;
    return AUK_OK;
}

static auk_status offer(execution *x, auk_row *candidate) {
    size_t limit = x->limit;
    const auk_statement *s = x->stmt;
    auk_rows *result = x->out;
    if (!limit) return AUK_OK;
    bool full = result->row_count == limit;
    if (full && auk_compare_rows(s, candidate, result->rows) >= 0) return AUK_OK;
    if (!full) TRY(reserve_row(x, limit));
    if (s->types[1] == AUK_TEXT && !(candidate->nulls & 2)) TRY(retain(x, candidate->values + 1));
    if (full) {
        result->rows[0] = *candidate;
        heap_sift(s, result->rows, limit, 0);
    } else {
        result->rows[result->row_count++] = *candidate;
        if (result->row_count == limit) heap_build(s, result->rows, limit);
    }
    return AUK_OK;
}

static auk_status append_projection(execution *x, const auk_row *source) {
    auk_status rc = reserve_row(x, SIZE_MAX);
    if (rc != AUK_OK) return rc;
    auk_row row = *source;
    rc = retain_row(x, &row);
    if (rc == AUK_RESOURCE_LIMIT && x->cursor && x->out->row_count) {
        rc = flush_rows(x);
        if (rc != AUK_OK) return rc;
        row = *source;
        rc = retain_row(x, &row);
    }
    if (rc == AUK_OK) x->out->rows[x->out->row_count++] = row;
    return rc;
}

/* The same predicate and projection rules apply to a scan and to every
 * surviving join pair, including an unmatched, NULL-extended left row. */
static auk_status accept(execution *x, const auk_fields *fields) {
    const auk_statement *s = x->stmt;
    if (s->expr) {
        bool keep;
        TRY(auk_predicate(s, fields, &keep));
        if (!keep) return AUK_OK;
    }
    if (x->out->rows_matched == SIZE_MAX) return AUK_OVERFLOW;
    ++x->out->rows_matched;
    const int64_t *values = fields->values;
    const bool *nulls = fields->nulls;
    if (s->kind == TOP_K) {
        auk_row row = {{values[0], values[1]}, (uint8_t)(nulls[0] | (nulls[1] << 1))};
        return offer(x, &row);
    }
    if (s->kind == PROJECT || s->kind == JOIN_ROWS) {
        auk_row row = {0};
        if (s->kind == PROJECT) {
            TRY(auk_project(s, fields, &row));
        } else {
            for (size_t j = 0; j < s->projection_count; ++j) {
                field_id id = s->projection[j];
                row.values[j] = values[id];
                if (nulls[id]) row.nulls |= (uint8_t)(1u << j);
            }
        }
        return append_projection(x, &row);
    }
    field_id a = s->aggregate_field, k = s->group_field;
    int64_t value = values[a];
    if (s->kind == GROUPED) return group_value(x, values[k], nulls[k], value, nulls[a]);
    if (!nulls[a] && (s->aggregate_mask & AUK_TEXT_EXTREMA)) TRY(retain(x, &value));
    total_add(&x->total, value, nulls[a], s->aggregate_mask);
    return AUK_OK;
}

/* A zero link ends the matching chain. Retain the cursor across matching
 * rows of a single probe, never across independent executions. */
static auk_status probe(execution *x, auk_fields *fields) {
    const auk_statement *s = x->stmt;
    int64_t key = fields->values[EVENT_ID];
    bool first = true;
    size_t match = 0;
    do {
        bool found = false, missing = true;
        int64_t value = 0;
        if (!fields->nulls[EVENT_ID]) {
            if (x->disk) {
                TRY(auk_disk_match(x->disk, &x->probe, key, first, &found, &value, &missing));
            } else {
                match = auk_find_join(&x->index, s->lookup, key, match);
                found = match != 0;
                if (found) {
                    size_t rid = match - 1;
                    auk_column rhs = column_at(s->lookup, true, &rid);
                    missing = !valid_at(rhs, rid);
                    if (!missing) value = rhs.values[rid];
                }
            }
        }
        if (!found && (!first || !s->left_join)) break;
        fields->values[LOOKUP_ID] = found ? key : 0;
        fields->values[LOOKUP_AMOUNT] = value;
        fields->nulls[LOOKUP_ID] = !found;
        fields->nulls[LOOKUP_AMOUNT] = missing;
        TRY(accept(x, fields));
        if (!found || x->index.direct || (x->disk && !x->probe.next)) break;
        first = false;
    } while (true);
    return AUK_OK;
}

static auk_status scan(execution *x, const auk_table *t) {
    const auk_statement *s = x->stmt;
    const int64_t *bounds = x->bounds;
    uint64_t width = range_width(bounds[0], bounds[1]);
    x->out->blocks_total += t->blocks;
    for (size_t b = 0; b < t->blocks; ++b) {
        if (s->filtered && x->prune && outside_range(t->index + b, bounds[0], bounds[1])) {
            ++x->out->blocks_skipped;
            continue;
        }
        auk_view v = scan_block(t, b);
        x->out->rows_scanned += v.end - v.start;
        bool test = s->filtered && !auk_block_range(&v, t->index + b, bounds, x->prune);
        for (size_t i = v.start; i < v.end; ++i) {
            if (test) {
                i = next_match(v.keys, i, v.end, (uint64_t)bounds[0], width);
                if (i == v.end) break;
            }
            bool kn = !s->filtered && !valid_at(v.keys, i), vn = !valid_at(v.amounts, i);
            auk_fields row = {{kn ? 0 : v.keys.values[i], vn ? 0 : v.amounts.values[i]}, {kn, vn}};
            TRY(s->lookup ? probe(x, &row) : accept(x, &row));
        }
    }
    return AUK_OK;
}

static auk_status consume(execution *x, const auk_table *t) {
    if (t->rows > SIZE_MAX - x->input_rows) return AUK_OVERFLOW;
    x->input_rows += t->rows;
    if (x->stmt->kind != SCALAR) return scan(x, t);
    auk_result r = {0};
    if (x->stmt->expr) {
        TRY(auk_expression_total(x->stmt, t, x->bounds, x->prune, &x->total, &r));
    } else {
        auk_scan_total(t, x->stmt->aggregate_mask, x->stmt->filtered, x->bounds, x->prune, &x->total, &r);
    }
    if ((x->stmt->aggregate_mask & AUK_TEXT_EXTREMA) && x->total.nonnull) {
        auk_status rc = retain(x, &x->total.min);
        if (rc == AUK_OK) rc = retain(x, &x->total.max);
        if (rc != AUK_OK) return rc;
    }
    x->out->rows_matched += r.rows_matched;
    x->out->rows_scanned += r.rows_scanned;
    x->out->blocks_total += r.blocks_total;
    x->out->blocks_skipped += r.blocks_skipped;
    return AUK_OK;
}

static auk_status emit_batch(void *state, auk_column ids, auk_column amounts, size_t rows) {
    auk_table *batch;
    auk_status rc = auk_table_create(ids, amounts, rows, AUK_DEFAULT_BLOCK_ROWS, &batch);
    if (rc != AUK_OK) return rc;
    rc = consume(state, batch);
    auk_table_destroy(batch);
    return rc;
}

static auk_status finish(execution *x, size_t budget) {
    const auk_statement *s = x->stmt;
    auk_rows *out = x->out;
    if (x->cursor && (x->cursor->initial_runs ||
                      (s->kind == GROUPED &&
                       x->grouped.used > (budget - x->grouped.capacity * sizeof(group)) / sizeof(auk_row)))) {
        auk_status rc = s->kind == GROUPED ? flush_groups(&x->grouped, s, x->cursor) : flush_rows(x);
        if (rc != AUK_OK) return rc;
        free(out->rows);
        out->rows = NULL;
        free(x->grouped.slots);
        x->grouped.slots = NULL;
        return auk_merge_runs(x->cursor, s, x->threshold, x->limit);
    }
    if (s->kind == SCALAR || s->kind == JOIN_AGG) {
        if (x->remaining < sizeof(auk_row)) return AUK_RESOURCE_LIMIT;
        out->rows = calloc(1, sizeof(auk_row));
        if (!out->rows) return AUK_NO_MEMORY;
        out->row_count = 1;
        for (size_t i = 0; i < s->aggregate_count; ++i) {
            TRY(write_aggregate(s, &x->total, s->aggregates[i], out->rows, i));
        }
    } else if (s->kind == GROUPED) {
        TRY(finish_groups(&x->grouped, budget, s, x->threshold, out));
    }
    if (s->kind == GROUPED || s->kind == TOP_K) sort_rows(s, out, x->limit);
    return AUK_OK;
}

auk_status auk_execute_source(const auk_statement *s, const int64_t *values, size_t count, bool prune,
                                size_t budget, auk_source read, void *source, auk_rows *out,
                                auk_cursor *cursor) {
    if (!out) return AUK_INVALID;
    *out = (auk_rows){0};
    if (!s) return AUK_INVALID;
    if (count != s->parameters) return AUK_ARGUMENT_COUNT;
    if (count && !values) return AUK_INVALID;
    int64_t requested = s->limit_parameter ? values[count - 1] : s->limit;
    if (requested < 0) return AUK_INVALID;
    execution x = {.stmt = s,
                   .cursor = cursor,
                   .bounds = count >= 2 ? values : s->bounds,
                   .out = out,
                   .prune = prune,
                   .remaining = budget,
                   .threshold = s->threshold_parameter ? values[count - 1] : s->threshold,
                   .limit = (uint64_t)requested > SIZE_MAX ? SIZE_MAX : (size_t)requested};
    out->column_count = s->kind == JOIN_ROWS || s->kind == PROJECT ? s->projection_count
                        : s->kind == TOP_K                         ? 2
                                                                   : s->aggregate_count + (s->kind == GROUPED);
    memcpy(out->types, s->types, sizeof(s->types));
    auk_status rc = AUK_OK;
    auk_disk_lookup *owned = NULL;
    if (s->lookup) {
        x.disk = s->lookup->disk;
        if (!x.disk) {
            rc = auk_build_join(s->lookup, &x.remaining, &x.index);
            size_t minimum = s->kind == GROUPED ? 16 * sizeof(auk_group) : sizeof(auk_row);
            if (cursor && (rc == AUK_RESOURCE_LIMIT || (rc == AUK_OK && x.remaining < minimum))) {
                free(x.index.heads);
                x.index = (auk_join_index){0};
                x.remaining = budget;
                rc = auk_disk_from_table(s->lookup, &owned);
                x.disk = owned;
            }
        }
        if (cursor) cursor->join_bytes = auk_disk_lookup_bytes(x.disk);
    }
    if (rc == AUK_OK) rc = read ? read(source, emit_batch, &x) : consume(&x, s->plan.table);
    free(x.index.heads);
    free(x.probe.text);
    auk_disk_lookup_destroy(owned);
    if (rc == AUK_OK) rc = finish(&x, budget - auk_text_bytes(out->text_owner));
    free(x.grouped.slots);
    if (rc != AUK_OK) auk_rows_destroy(out);
    return rc;
}

auk_status auk_execute_rows(const auk_statement *s, const int64_t *values, size_t count, bool prune,
                              size_t max_bytes, auk_rows *out) {
    return auk_execute_source(s, values, count, prune, max_bytes, NULL, NULL, out, NULL);
}

auk_status auk_execute_cursor(const auk_statement *s, const int64_t *values, size_t count, bool prune,
                                size_t budget, auk_cursor **out) {
    if (!out) return AUK_INVALID;
    *out = NULL;
    auk_cursor *c = auk_cursor_create();
    if (!c) return AUK_NO_MEMORY;
    auk_status rc = auk_execute_source(s, values, count, prune, budget, NULL, NULL, &c->result, c);
    if (rc == AUK_OK) *out = c;
    else auk_cursor_close(c);
    return rc;
}
