#include "internal.h"

#include <stdlib.h>

static bool known_aggregate(teal_aggregate a) { return a >= TEAL_SUM_AMOUNT && a <= TEAL_MAX_AMOUNT; }

const char *teal_status_string(teal_status status) {
    switch (status) {
    case TEAL_OK: return "ok";
    case TEAL_INVALID: return "invalid argument";
    case TEAL_NO_MEMORY: return "out of memory";
    case TEAL_OVERFLOW: return "BIGINT result out of range";
    case TEAL_SYNTAX: return "SQL syntax error";
    case TEAL_BINDING: return "SQL binding error";
    case TEAL_ARGUMENT_COUNT: return "wrong number of SQL bindings";
    case TEAL_SQL_ARGUMENT: return "invalid SQL argument";
    case TEAL_CONVERSION: return "conversion error";
    case TEAL_CATALOG_ERROR: return "catalog error";
    case TEAL_INPUT: return "input error";
    case TEAL_RESOURCE_LIMIT: return "resource limit exceeded";
    case TEAL_IO: return "database I/O error";
    case TEAL_SPILL_IO: return "temporary spill file I/O error";
    case TEAL_DIVIDE_BY_ZERO: return "division by zero";
    case TEAL_NUMERIC_RANGE: return "numeric result out of range";
    case TEAL_BUSY: return "database locked";
    case TEAL_EXISTS: return "destination already exists";
    case TEAL_CORRUPT: return "database corruption";
    case TEAL_INCOMPATIBLE: return "incompatible database format or schema";
    case TEAL_READ_ONLY: return "database is read-only";
    case TEAL_COMMIT_UNKNOWN: return "commit outcome unknown, reopen before retrying";
    default: return "unknown status";
    }
}

teal_status teal_table_create(teal_column event_id, teal_column amount, size_t rows, size_t block_rows,
                              teal_table **out) {
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!block_rows || rows > SIZE_MAX / sizeof(int64_t) || (rows && (!event_id.values || !amount.values)))
        return TEAL_INVALID;
    size_t blocks = rows / block_rows + (rows % block_rows != 0);
    if (blocks > SIZE_MAX / sizeof(teal_block)) return TEAL_INVALID;
    teal_table *t = malloc(sizeof(*t));
    if (!t) return TEAL_NO_MEMORY;
    *t = (teal_table){event_id, amount, rows, block_rows, blocks, NULL, NULL, NULL, NULL, NULL, TEAL_BIGINT};
    if (blocks) {
        t->index = calloc(blocks, sizeof(teal_block));
        if (!t->index) {
            free(t);
            return TEAL_NO_MEMORY;
        }
    }
    for (size_t b = 0; b < blocks; ++b) {
        teal_block *block = &t->index[b];
        const size_t start = b * block_rows;
        const size_t end = block_end(t, start);
        block->ordered = true;
        for (size_t i = start; i < end; ++i) {
            if (!valid_at(event_id, i)) {
                block->has_null = true;
                continue;
            }
            if (block->has_key && event_id.values[i] < block->max) block->ordered = false;
            index_key(block, event_id.values[i]);
        }
    }
    *out = t;
    return TEAL_OK;
}

teal_status teal_table_create_typed(teal_column ids, const teal_value *amounts, teal_type type, size_t rows,
                                    size_t block_rows, teal_table **out) {
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (type < TEAL_BIGINT || type > TEAL_TIMESTAMP || (rows && (!amounts || !ids.values)) || !block_rows ||
        rows > SIZE_MAX / sizeof(teal_value))
        return TEAL_INVALID;
    size_t bits = (rows + 7) / 8;
    int64_t *slots = rows ? calloc(1, rows * sizeof(*slots) + bits) : NULL;
    if (rows && !slots) return TEAL_NO_MEMORY;
    void *texts = NULL;
    uint8_t *valid = rows ? (uint8_t *)(slots + rows) : NULL;
    for (size_t i = 0; i < rows; ++i) {
        if (amounts[i].is_null) continue;
        if (amounts[i].type != type || (type == TEAL_DOUBLE && !isfinite(amounts[i].as.real)) ||
            (type == TEAL_DATE && !teal_valid_time(type, amounts[i].as.days)) ||
            (type == TEAL_TIMESTAMP && !teal_valid_time(type, amounts[i].as.micros))) {
            teal_free_texts(texts);
            free(slots);
            return TEAL_INVALID;
        }
        valid[i / 8] |= (uint8_t)(1u << (i % 8));
        if (type == TEAL_DOUBLE) slots[i] = encode_double(amounts[i].as.real);
        else if (type == TEAL_BOOLEAN) slots[i] = amounts[i].as.boolean;
        else if (type == TEAL_DATE) slots[i] = amounts[i].as.days;
        else if (type == TEAL_TIMESTAMP) slots[i] = amounts[i].as.micros;
        else if (type == TEAL_TEXT) {
            const char *text = amounts[i].as.text;
            size_t n = text ? strlen(text) : 0;
            teal_status rc =
                teal_valid_text(text, n) ? teal_save_text(&texts, text, n, SIZE_MAX, &slots[i]) : TEAL_INVALID;
            if (rc != TEAL_OK) {
                teal_free_texts(texts);
                free(slots);
                return rc;
            }
        } else slots[i] = amounts[i].as.bigint;
    }
    teal_status rc = teal_table_create(ids, (teal_column){slots, valid}, rows, block_rows, out);
    if (rc != TEAL_OK) {
        free(slots);
        teal_free_texts(texts);
    } else {
        (*out)->owned_amounts = slots;
        (*out)->texts = texts;
        (*out)->amount_type = type;
    }
    return rc;
}

teal_type teal_table_amount_type(const teal_table *table) { return table ? table->amount_type : TEAL_BIGINT; }

void teal_table_destroy(teal_table *t) {
    if (!t) return;
    if (t->chunks) {
        for (size_t i = 0; i < t->blocks; ++i) {
            teal_chunk *chunk = t->chunks[i];
            if (chunk && atomic_fetch_sub(&chunk->refs, 1) == 1) {
                teal_free_texts(chunk->texts);
                free(chunk);
            }
        }
        free(t->chunks);
    }
    teal_free_texts(t->texts);
    free(t->owned_amounts);
    free(t->index);
    free(t);
}

teal_status teal_prepare_range(const teal_table *t, teal_aggregate aggregate, teal_range_plan *out) {
    if (!t || t->disk || !out || !known_aggregate(aggregate)) return TEAL_INVALID;
    if (t->amount_type != TEAL_BIGINT && aggregate != TEAL_COUNT_ALL && aggregate != TEAL_COUNT_AMOUNT)
        return TEAL_INVALID;
    *out = (teal_range_plan){t, aggregate};
    return TEAL_OK;
}

teal_status teal_final_value(const teal_total *total, teal_aggregate op, int64_t *val, bool *null) {
    *null = false;
    if (op == TEAL_COUNT_ALL || op == TEAL_COUNT_AMOUNT) {
        size_t n = op == TEAL_COUNT_ALL ? total->count : total->nonnull;
        if (n > (size_t)INT64_MAX) return TEAL_OVERFLOW;
        *val = (int64_t)n;
    } else {
        *null = total->nonnull == 0;
        if (op == TEAL_SUM_AMOUNT) {
            if (total->sum > INT64_MAX || total->sum < INT64_MIN) return TEAL_OVERFLOW;
            *val = (int64_t)total->sum;
        } else {
            *val = op == TEAL_MIN_AMOUNT ? total->min : total->max;
        }
    }
    return TEAL_OK;
}

void teal_scan_total(const teal_table *t, unsigned mask, bool filtered, const int64_t bounds[2], bool prune,
                     teal_total *total, teal_result *metrics) {
    metrics->blocks_total = t->blocks;
    uint64_t width = range_width(bounds[0], bounds[1]);
    bool count_only = mask == TEAL_AGG_BIT(TEAL_COUNT_ALL);
    teal_total batch = *total;
    for (size_t b = 0; b < t->blocks; ++b) {
        if (filtered && prune && outside_range(&t->index[b], bounds[0], bounds[1])) {
            ++metrics->blocks_skipped;
            continue;
        }
        teal_view v = scan_block(t, b);
        metrics->rows_scanned += v.end - v.start;
        bool all = !filtered || teal_block_range(&v, t->index + b, bounds, prune);
        if (all && count_only) {
            batch.count += v.end - v.start;
            continue;
        }
        if (all && !v.amounts.validity && mask == TEAL_AGG_BIT(TEAL_SUM_AMOUNT)) {
            batch.count += v.end - v.start;
            batch.nonnull += v.end - v.start;
            /* Independent exact accumulators shorten the dependency chain. */
            const int64_t *a = v.amounts.values;
            size_t i = v.start;
            __int128 even = 0, odd = 0;
            for (; v.end - i >= 2; i += 2) {
                even += a[i];
                odd += a[i + 1];
            }
            batch.sum += even + odd;
            if (i < v.end) batch.sum += a[i];
            continue;
        }
        /* Keep the common filtered sum free of per-row aggregate dispatch. */
        if (!all && mask == TEAL_AGG_BIT(TEAL_SUM_AMOUNT)) {
            for (size_t i = v.start; i < v.end; ++i) {
                i = next_match(v.keys, i, v.end, (uint64_t)bounds[0], width);
                if (i == v.end) break;
                ++batch.count;
                if (!valid_at(v.amounts, i)) continue;
                ++batch.nonnull;
                batch.sum += v.amounts.values[i];
            }
            continue;
        }
        for (size_t i = v.start; i < v.end; ++i) {
            if (!all) {
                i = next_match(v.keys, i, v.end, (uint64_t)bounds[0], width);
                if (i == v.end) break;
            }
            if (count_only) {
                ++batch.count;
            } else {
                bool valid = valid_at(v.amounts, i);
                total_add(&batch, valid ? v.amounts.values[i] : 0, !valid, mask);
            }
        }
    }
    metrics->rows_matched = batch.count - total->count;
    *total = batch;
}

teal_status teal_scalar(const teal_range_plan *plan, bool filtered, const int64_t bounds[2], bool prune,
                        teal_result *out) {
    if (!out || !plan || !plan->table || plan->table->disk || !known_aggregate(plan->aggregate))
        return TEAL_INVALID;
    if (plan->table->amount_type != TEAL_BIGINT && plan->aggregate != TEAL_COUNT_ALL &&
        plan->aggregate != TEAL_COUNT_AMOUNT)
        return TEAL_INVALID;
    teal_total total = {0};
    teal_result r = {0};
    teal_scan_total(plan->table, TEAL_AGG_BIT(plan->aggregate), filtered, bounds, prune, &total, &r);
    teal_status rc = teal_final_value(&total, plan->aggregate, &r.value, &r.is_null);
    if (rc == TEAL_OK) *out = r;
    return rc;
}

teal_status teal_execute_range(const teal_range_plan *plan, int64_t lo, int64_t hi, bool prune, teal_result *out) {
    const int64_t bounds[] = {lo, hi};
    return teal_scalar(plan, true, bounds, prune, out);
}
