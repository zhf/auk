#include "internal.h"

#include <stdlib.h>

static bool known_aggregate(auk_aggregate a) { return a >= AUK_SUM_AMOUNT && a <= AUK_MAX_AMOUNT; }

const char *auk_status_string(auk_status status) {
    switch (status) {
    case AUK_OK: return "ok";
    case AUK_INVALID: return "invalid argument";
    case AUK_NO_MEMORY: return "out of memory";
    case AUK_OVERFLOW: return "BIGINT result out of range";
    case AUK_SYNTAX: return "SQL syntax error";
    case AUK_BINDING: return "SQL binding error";
    case AUK_ARGUMENT_COUNT: return "wrong number of SQL bindings";
    case AUK_SQL_ARGUMENT: return "invalid SQL argument";
    case AUK_CONVERSION: return "conversion error";
    case AUK_CATALOG_ERROR: return "catalog error";
    case AUK_INPUT: return "input error";
    case AUK_RESOURCE_LIMIT: return "resource limit exceeded";
    case AUK_IO: return "database I/O error";
    case AUK_SPILL_IO: return "temporary spill file I/O error";
    case AUK_DIVIDE_BY_ZERO: return "division by zero";
    case AUK_NUMERIC_RANGE: return "numeric result out of range";
    case AUK_BUSY: return "database locked";
    case AUK_EXISTS: return "destination already exists";
    case AUK_CORRUPT: return "database corruption";
    case AUK_INCOMPATIBLE: return "incompatible database format or schema";
    case AUK_READ_ONLY: return "database is read-only";
    case AUK_COMMIT_UNKNOWN: return "commit outcome unknown, reopen before retrying";
    default: return "unknown status";
    }
}

auk_status auk_table_create(auk_column event_id, auk_column amount, size_t rows, size_t block_rows,
                              auk_table **out) {
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (!block_rows || rows > SIZE_MAX / sizeof(int64_t) || (rows && (!event_id.values || !amount.values)))
        return AUK_INVALID;
    size_t blocks = rows / block_rows + (rows % block_rows != 0);
    if (blocks > SIZE_MAX / sizeof(auk_block)) return AUK_INVALID;
    auk_table *t = malloc(sizeof(*t));
    if (!t) return AUK_NO_MEMORY;
    *t = (auk_table){event_id, amount, rows, block_rows, blocks, NULL, NULL, NULL, NULL, NULL, AUK_BIGINT};
    if (blocks) {
        t->index = calloc(blocks, sizeof(auk_block));
        if (!t->index) {
            free(t);
            return AUK_NO_MEMORY;
        }
    }
    for (size_t b = 0; b < blocks; ++b) {
        auk_block *block = &t->index[b];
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
    return AUK_OK;
}

auk_status auk_table_create_typed(auk_column ids, const auk_value *amounts, auk_type type, size_t rows,
                                    size_t block_rows, auk_table **out) {
    if (!out) return AUK_INVALID;
    *out = NULL;
    if (type < AUK_BIGINT || type > AUK_TIMESTAMP || (rows && (!amounts || !ids.values)) || !block_rows ||
        rows > SIZE_MAX / sizeof(auk_value))
        return AUK_INVALID;
    size_t bits = (rows + 7) / 8;
    int64_t *slots = rows ? calloc(1, rows * sizeof(*slots) + bits) : NULL;
    if (rows && !slots) return AUK_NO_MEMORY;
    void *texts = NULL;
    uint8_t *valid = rows ? (uint8_t *)(slots + rows) : NULL;
    for (size_t i = 0; i < rows; ++i) {
        if (amounts[i].is_null) continue;
        if (amounts[i].type != type || (type == AUK_DOUBLE && !isfinite(amounts[i].as.real)) ||
            (type == AUK_DATE && !auk_valid_time(type, amounts[i].as.days)) ||
            (type == AUK_TIMESTAMP && !auk_valid_time(type, amounts[i].as.micros))) {
            auk_free_texts(texts);
            free(slots);
            return AUK_INVALID;
        }
        valid[i / 8] |= (uint8_t)(1u << (i % 8));
        if (type == AUK_DOUBLE) slots[i] = encode_double(amounts[i].as.real);
        else if (type == AUK_BOOLEAN) slots[i] = amounts[i].as.boolean;
        else if (type == AUK_DATE) slots[i] = amounts[i].as.days;
        else if (type == AUK_TIMESTAMP) slots[i] = amounts[i].as.micros;
        else if (type == AUK_TEXT) {
            const char *text = amounts[i].as.text;
            size_t n = text ? strlen(text) : 0;
            auk_status rc =
                auk_valid_text(text, n) ? auk_save_text(&texts, text, n, SIZE_MAX, &slots[i]) : AUK_INVALID;
            if (rc != AUK_OK) {
                auk_free_texts(texts);
                free(slots);
                return rc;
            }
        } else slots[i] = amounts[i].as.bigint;
    }
    auk_status rc = auk_table_create(ids, (auk_column){slots, valid}, rows, block_rows, out);
    if (rc != AUK_OK) {
        free(slots);
        auk_free_texts(texts);
    } else {
        (*out)->owned_amounts = slots;
        (*out)->texts = texts;
        (*out)->amount_type = type;
    }
    return rc;
}

auk_type auk_table_amount_type(const auk_table *table) { return table ? table->amount_type : AUK_BIGINT; }

void auk_table_destroy(auk_table *t) {
    if (!t) return;
    if (t->chunks) {
        for (size_t i = 0; i < t->blocks; ++i) {
            auk_chunk *chunk = t->chunks[i];
            if (chunk && atomic_fetch_sub(&chunk->refs, 1) == 1) {
                auk_free_texts(chunk->texts);
                free(chunk);
            }
        }
        free(t->chunks);
    }
    auk_free_texts(t->texts);
    free(t->owned_amounts);
    free(t->index);
    free(t);
}

auk_status auk_prepare_range(const auk_table *t, auk_aggregate aggregate, auk_range_plan *out) {
    if (!t || t->disk || !out || !known_aggregate(aggregate)) return AUK_INVALID;
    if (t->amount_type != AUK_BIGINT && aggregate != AUK_COUNT_ALL && aggregate != AUK_COUNT_AMOUNT)
        return AUK_INVALID;
    *out = (auk_range_plan){t, aggregate};
    return AUK_OK;
}

auk_status auk_final_value(const auk_total *total, auk_aggregate op, int64_t *val, bool *null) {
    *null = false;
    if (op == AUK_COUNT_ALL || op == AUK_COUNT_AMOUNT) {
        size_t n = op == AUK_COUNT_ALL ? total->count : total->nonnull;
        if (n > (size_t)INT64_MAX) return AUK_OVERFLOW;
        *val = (int64_t)n;
    } else {
        *null = total->nonnull == 0;
        if (op == AUK_SUM_AMOUNT) {
            if (total->sum > INT64_MAX || total->sum < INT64_MIN) return AUK_OVERFLOW;
            *val = (int64_t)total->sum;
        } else {
            *val = op == AUK_MIN_AMOUNT ? total->min : total->max;
        }
    }
    return AUK_OK;
}

void auk_scan_total(const auk_table *t, unsigned mask, bool filtered, const int64_t bounds[2], bool prune,
                     auk_total *total, auk_result *metrics) {
    metrics->blocks_total = t->blocks;
    uint64_t width = range_width(bounds[0], bounds[1]);
    bool count_only = mask == AUK_AGG_BIT(AUK_COUNT_ALL);
    auk_total batch = *total;
    for (size_t b = 0; b < t->blocks; ++b) {
        if (filtered && prune && outside_range(&t->index[b], bounds[0], bounds[1])) {
            ++metrics->blocks_skipped;
            continue;
        }
        auk_view v = scan_block(t, b);
        metrics->rows_scanned += v.end - v.start;
        bool all = !filtered || auk_block_range(&v, t->index + b, bounds, prune);
        if (all && count_only) {
            batch.count += v.end - v.start;
            continue;
        }
        if (all && !v.amounts.validity && mask == AUK_AGG_BIT(AUK_SUM_AMOUNT)) {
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
        if (!all && mask == AUK_AGG_BIT(AUK_SUM_AMOUNT)) {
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

auk_status auk_scalar(const auk_range_plan *plan, bool filtered, const int64_t bounds[2], bool prune,
                        auk_result *out) {
    if (!out || !plan || !plan->table || plan->table->disk || !known_aggregate(plan->aggregate))
        return AUK_INVALID;
    if (plan->table->amount_type != AUK_BIGINT && plan->aggregate != AUK_COUNT_ALL &&
        plan->aggregate != AUK_COUNT_AMOUNT)
        return AUK_INVALID;
    auk_total total = {0};
    auk_result r = {0};
    auk_scan_total(plan->table, AUK_AGG_BIT(plan->aggregate), filtered, bounds, prune, &total, &r);
    auk_status rc = auk_final_value(&total, plan->aggregate, &r.value, &r.is_null);
    if (rc == AUK_OK) *out = r;
    return rc;
}

auk_status auk_execute_range(const auk_range_plan *plan, int64_t lo, int64_t hi, bool prune, auk_result *out) {
    const int64_t bounds[] = {lo, hi};
    return auk_scalar(plan, true, bounds, prune, out);
}
