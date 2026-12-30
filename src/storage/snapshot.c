#include "storage.h"
#include "internal.h"

#include <stdlib.h>
#include <string.h>

/* All offsets, integers and checksum fields are little-endian. Structures
 * in memory are never persisted. See docs/STORAGE.md for the byte layout. */
enum { MAX_SEGMENT_TEXT = 64 * 1024 * 1024, HEADER = 48, ENTRY = 40, ROOT_CRC = TEAL_ROOT_BYTES - 4 };

static void put32(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (i * 8));
}

static void put64(uint8_t *p, uint64_t value) {
    put32(p, (uint32_t)value);
    put32(p + 4, (uint32_t)(value >> 32));
}

static bool zero_bytes(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return false;
    return true;
}

static void prefix(uint8_t *p, const char *magic, uint64_t generation, teal_type type) {
    memcpy(p, magic, 8);
    put32(p + 8, type == TEAL_BIGINT ? 1 : 2);
    put32(p + 12, (uint32_t)type + 1);
    put64(p + 16, generation);
}

static bool compatible(const uint8_t *p) {
    uint32_t version = teal_le32(p + 8), schema = teal_le32(p + 12);
    return (version == 1 && schema == 1) || (version == 2 && schema >= 2 && schema <= TEAL_TIMESTAMP + 1);
}

static size_t manifest_size(size_t segments) { return HEADER + segments * ENTRY; }

static size_t segment_size(size_t rows) { return 2 * ((rows + 7) / 8 + rows * 8); }

static void make_root(const teal_snapshot *s, uint8_t *root) {
    size_t len = manifest_size(s->info.segments);
    memset(root, 0, TEAL_ROOT_BYTES);
    prefix(root, "TEALROOT", s->info.generation, s->info.amount_type);
    put64(root + 24, s->manifest_offset);
    put64(root + 32, len);
    put32(root + 40, teal_crc32(s->manifest, len));
    put32(root + ROOT_CRC, teal_crc32(root, ROOT_CRC));
}

static teal_snapshot *allocate_snapshot(size_t segments) {
    teal_snapshot *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    atomic_init(&s->refs, 1);
    s->info.segments = segments;
    s->manifest = malloc(manifest_size(segments));
    s->table = calloc(1, sizeof(teal_table));
    if (!s->manifest || !s->table) {
        teal_snapshot_release(s);
        return NULL;
    }
    return s;
}

static uint8_t *bitmap(teal_chunk *chunk, size_t column) {
    return (uint8_t *)(chunk->values + 2 * chunk->rows) + column * ((chunk->rows + 7) / 8);
}

/* The directory is private to this generation. Only the final partial block
 * can grow. Readers retain every chunk through their snapshot reference. */
static teal_status allocate_blocks(teal_snapshot *s, size_t rows, const teal_table *old) {
    teal_table *t = s->table;
    t->rows = s->info.rows = rows;
    t->amount_type = s->info.amount_type;
    t->block_rows = s->info.block_rows;
    t->blocks = rows / t->block_rows + (rows % t->block_rows != 0);
    if (!rows) return TEAL_OK;
    t->index = calloc(t->blocks, sizeof(*t->index));
    t->chunks = calloc(t->blocks, sizeof(*t->chunks));
    if (!t->index || !t->chunks) return TEAL_NO_MEMORY;
    if (old && old->blocks) memcpy(t->index, old->index, old->blocks * sizeof(*t->index));
    for (size_t b = 0; b < t->blocks; ++b) {
        size_t start = b * t->block_rows;
        size_t n = block_end(t, start) - start;
        if (old && b < old->blocks && old->chunks[b]->rows == n) {
            teal_chunk *shared = old->chunks[b];
            if (atomic_load(&shared->refs) == SIZE_MAX) return TEAL_RESOURCE_LIMIT;
            atomic_fetch_add(&shared->refs, 1);
            t->chunks[b] = shared;
            continue;
        }
        teal_chunk *chunk = malloc(sizeof(*chunk) + segment_size(n));
        if (!chunk) return TEAL_NO_MEMORY;
        atomic_init(&chunk->refs, 1);
        chunk->texts = NULL;
        chunk->rows = n;
        t->chunks[b] = chunk;
        memset(bitmap(chunk, 0), 0, 2 * ((n + 7) / 8));
        if (old && start < old->rows) {
            const teal_chunk *tail = old->chunks[b];
            teal_view v = view_block(old, b);
            memcpy(chunk->values, v.keys.values, tail->rows * sizeof(int64_t));
            if (t->amount_type == TEAL_TEXT) {
                for (size_t j = 0; j < tail->rows; ++j) {
                    chunk->values[n + j] = 0;
                    if (!valid_at(v.amounts, j)) continue;
                    const char *text = slot_text(v.amounts.values[j]);
                    TRY(teal_save_text(&chunk->texts, text, strlen(text), SIZE_MAX, &chunk->values[n + j]));
                }
            } else memcpy(chunk->values + n, v.amounts.values, tail->rows * sizeof(int64_t));
            memcpy(bitmap(chunk, 0), v.keys.validity, (tail->rows + 7) / 8);
            memcpy(bitmap(chunk, 1), v.amounts.validity, (tail->rows + 7) / 8);
        }
    }
    return TEAL_OK;
}

static teal_status copy_batch(teal_table *t, size_t at, const teal_table *batch) {
    if (!batch) return TEAL_OK;
    for (size_t b = 0; b < batch->blocks; ++b) {
        teal_view src = view_block(batch, b);
        size_t i = src.start;
        while (i < src.end) {
            teal_chunk *dest = t->chunks[at / t->block_rows];
            size_t offset = at % t->block_rows;
            size_t count = dest->rows - offset;
            if (count > src.end - i) count = src.end - i;
            for (size_t c = 0; c < 2; ++c) {
                teal_column col = c ? src.amounts : src.keys;
                uint8_t *bits = bitmap(dest, c);
                int64_t *values = dest->values + c * dest->rows + offset;
                if (!(c && t->amount_type == TEAL_TEXT) && !col.validity && !(offset % 8) && !(count % 8)) {
                    memcpy(values, col.values + i, count * sizeof(*values));
                    memset(bits + offset / 8, 255, count / 8);
                    continue;
                }
                for (size_t j = 0; j < count; ++j) {
                    bool valid = valid_at(col, i + j);
                    values[j] = valid ? col.values[i + j] : 0;
                    if (valid && c && t->amount_type == TEAL_TEXT) {
                        const char *text = slot_text(values[j]);
                        TRY(teal_save_text(&dest->texts, text, strlen(text), SIZE_MAX, &values[j]));
                    }
                    if (valid) bits[(offset + j) / 8] |= (uint8_t)(1u << ((offset + j) % 8));
                }
            }
            i += count;
            at += count;
        }
    }
    return TEAL_OK;
}

/* A disk segment can cross a logical block boundary when an earlier batch
 * ended in a partial block. Collect both indexes in one traversal. */
static void key_stats(teal_table *t, size_t start, size_t n, uint8_t *stats) {
    teal_block segment = {0};
    while (n) {
        size_t b = start / t->block_rows;
        size_t i = start % t->block_rows;
        teal_view v = view_block(t, b);
        size_t take = n < v.end - i ? n : v.end - i;
        teal_block part = {0};
        for (size_t j = i; j < i + take; ++j) {
            if (valid_at(v.keys, j)) index_key(&part, v.keys.values[j]);
            else t->index[b].has_null = true;
        }
        if (part.has_key) {
            index_key(&segment, part.min);
            index_key(&segment, part.max);
            index_key(&t->index[b], part.min);
            index_key(&t->index[b], part.max);
        }
        n -= take;
        start += take;
    }
    put64(stats, (uint64_t)segment.min);
    put64(stats + 8, (uint64_t)segment.max);
    put32(stats + 16, segment.has_key);
}

/* Move one column between its on-disk and native representations. Both
 * layouts store a canonical zero in every NULL lane. Never dereference an
 * unaligned on-disk integer. */
static teal_status transfer(teal_table *t, size_t start, size_t n, uint8_t *bytes, size_t extra, bool writing) {
    uint8_t *text = bytes + segment_size(n);
    const uint16_t one = 1;
    size_t bits = (n + 7) / 8;
    for (size_t c = 0; c < 2; ++c) {
        if (writing) memset(bytes, 0, bits);
        else if (n % 8 && (bytes[bits - 1] >> (n % 8))) return TEAL_CORRUPT;
        size_t i = 0;
        while (i < n) {
            teal_chunk *chunk = t->chunks[(start + i) / t->block_rows];
            size_t offset = (start + i) % t->block_rows;
            size_t take = chunk->rows - offset;
            if (take > n - i) take = n - i;
            int64_t *values = chunk->values + c * chunk->rows + offset;
            uint8_t *valid = bitmap(chunk, c);
            uint8_t *wire = bytes + bits + i * 8;
            if (c && t->amount_type == TEAL_TEXT) {
                for (size_t j = 0; j < take; ++j) {
                    bool present = writing ? (valid[(offset + j) / 8] & (1u << ((offset + j) % 8))) != 0
                                           : (bytes[(i + j) / 8] & (1u << ((i + j) % 8))) != 0;
                    uint64_t len =
                        writing ? (present ? strlen(slot_text(values[j])) : 0) : teal_le64(wire + j * 8);
                    if (len > extra || (!present && len)) return TEAL_CORRUPT;
                    if (writing) {
                        put64(wire + j * 8, len);
                        if (len) memcpy(text, slot_text(values[j]), (size_t)len);
                    } else {
                        values[j] = 0;
                        if (present) {
                            if (!teal_valid_text((const char *)text, (size_t)len)) return TEAL_CORRUPT;
                            TRY(teal_save_text(&chunk->texts, (const char *)text, (size_t)len, SIZE_MAX,
                                               &values[j]));
                        }
                    }
                    extra -= (size_t)len;
                    text += len;
                }
            } else if (*(const uint8_t *)&one) {
                if (writing) memcpy(wire, values, take * 8);
                else memcpy(values, wire, take * 8);
            } else {
                for (size_t j = 0; j < take; ++j) {
                    if (writing) put64(wire + j * 8, (uint64_t)values[j]);
                    else {
                        uint64_t v = teal_le64(wire + j * 8);
                        values[j] = v <= INT64_MAX ? (int64_t)v : -1 - (int64_t)~v;
                    }
                }
            }
            if (!(offset % 8) && !(i % 8) && !(take % 8)) {
                if (writing) memcpy(bytes + i / 8, valid + offset / 8, take / 8);
                else memcpy(valid + offset / 8, bytes + i / 8, take / 8);
            } else {
                for (size_t j = 0; j < take; ++j) {
                    size_t a = offset + j, b = i + j;
                    if (writing) {
                        if (valid[a / 8] & (1u << (a % 8))) bytes[b / 8] |= (uint8_t)(1u << (b % 8));
                    } else if (bytes[b / 8] & (1u << (b % 8))) {
                        valid[a / 8] |= (uint8_t)(1u << (a % 8));
                    }
                }
            }
            if (!writing) {
                for (size_t j = 0; j < take; ++j) {
                    size_t bit = i + j;
                    if (!(bytes[bit / 8] & (1u << (bit % 8))) && values[j]) return TEAL_CORRUPT;
                    if (!c) continue;
                    int64_t v = values[j];
                    if (t->amount_type == TEAL_BOOLEAN && v != 0 && v != 1) return TEAL_CORRUPT;
                    if (t->amount_type == TEAL_DOUBLE &&
                        (!isfinite(decode_double(v)) || encode_double(decode_double(v)) != v))
                        return TEAL_CORRUPT;
                    if ((t->amount_type == TEAL_DATE || t->amount_type == TEAL_TIMESTAMP) &&
                        !teal_valid_time(t->amount_type, v))
                        return TEAL_CORRUPT;
                }
            }
            i += take;
        }
        bytes += bits + 8 * n;
    }
    return extra ? TEAL_CORRUPT : TEAL_OK;
}

/* Verify all descriptor arithmetic before allocating column buffers. Gaps
 * between segments may contain old manifests and abandoned append attempts. */
static teal_status validate_manifest(teal_snapshot *s) {
    const uint8_t *m = s->manifest;
    uint64_t offset = s->manifest_offset;
    if (memcmp(m, "TEALMAN1", 8) || teal_le64(m + 16) != s->info.generation ||
        teal_le64(m + 40) != s->info.segments)
        return TEAL_CORRUPT;
    if (!compatible(m) || teal_le32(m + 12) != (uint32_t)s->info.amount_type + 1) return TEAL_INCOMPATIBLE;
    uint64_t rows = teal_le64(m + 24), block = teal_le64(m + 32);
    if (rows > TEAL_MAX_ROWS || !block || block > TEAL_MAX_BLOCK_ROWS) return TEAL_CORRUPT;
    uint64_t end = TEAL_DATA_START;
    size_t counted = 0;
    for (size_t i = 0; i < s->info.segments; ++i) {
        const uint8_t *e = m + HEADER + i * ENTRY;
        uint64_t pos = teal_le64(e), n = teal_le32(e + 8);
        size_t extra = teal_le32(e + 12);
        if (extra > MAX_SEGMENT_TEXT || (extra && s->info.amount_type != TEAL_TEXT)) return TEAL_CORRUPT;
        if (pos < end || pos > offset || !n || n > block || n > rows - counted) return TEAL_CORRUPT;
        size_t size = segment_size((size_t)n) + extra;
        if (size > offset - pos) return TEAL_CORRUPT;
        end = pos + size;
        counted += (size_t)n;
    }
    if (counted != rows) return TEAL_CORRUPT;
    s->info.block_rows = (size_t)block;
    s->info.rows = counted;
    return TEAL_OK;
}

teal_status teal_read_segments(int fd, const teal_snapshot *s, bool streaming, teal_visit_segment visit,
                               void *state) {
    size_t start = 0;
    uint8_t *buffer = NULL;
    size_t capacity = 0;
    teal_status rc = TEAL_OK;
    for (size_t i = 0; i < s->info.segments; ++i) {
        const uint8_t *e = s->manifest + HEADER + i * ENTRY;
        size_t n = teal_le32(e + 8), extra = teal_le32(e + 12), bytes = segment_size(n) + extra;
        rc = teal_reserve_bytes(&buffer, &capacity, bytes);
        if (rc) break;
        rc = teal_storage_fault("segment_read") ? TEAL_IO : teal_read_at(fd, teal_le64(e), buffer, bytes);
        if (rc != TEAL_OK) break;
        if (teal_crc32(buffer, bytes) != teal_le32(e + 36)) {
            rc = TEAL_CORRUPT;
            break;
        }
        teal_snapshot batch = {.info = s->info};
        teal_table *target = s->table;
        if (streaming) {
            batch.table = calloc(1, sizeof(*batch.table));
            if (!batch.table) {
                rc = TEAL_NO_MEMORY;
                break;
            }
            rc = allocate_blocks(&batch, n, NULL);
            target = batch.table;
        }
        size_t first = streaming ? 0 : start;
        if (rc == TEAL_OK) rc = transfer(target, first, n, buffer, extra, false);
        if (rc == TEAL_OK) {
            uint8_t stats[20];
            key_stats(target, first, n, stats);
            if (memcmp(stats, e + 16, sizeof(stats))) rc = TEAL_CORRUPT;
        }
        if (rc == TEAL_OK && visit) rc = visit(state, target);
        teal_table_destroy(batch.table);
        if (rc != TEAL_OK) break;
        start += n;
    }
    free(buffer);
    return rc;
}

static teal_status read_manifest(int fd, uint64_t file_size, const uint8_t *root, teal_snapshot **out) {
    uint64_t offset = teal_le64(root + 24), bytes = teal_le64(root + 32);
    if (offset < TEAL_DATA_START || offset > file_size || bytes > file_size - offset || bytes < HEADER ||
        bytes > manifest_size(TEAL_MAX_SEGMENTS) || (bytes - HEADER) % ENTRY)
        return TEAL_CORRUPT;
    teal_snapshot *s = allocate_snapshot((size_t)(bytes - HEADER) / ENTRY);
    if (!s) return TEAL_NO_MEMORY;
    s->info.generation = teal_le64(root + 16);
    s->info.amount_type = (teal_type)(teal_le32(root + 12) - 1);
    s->manifest_offset = offset;
    s->info.tail_bytes = file_size - offset - bytes;
    teal_status rc = teal_read_at(fd, offset, s->manifest, (size_t)bytes);
    if (rc == TEAL_OK && teal_le32(root + 40) != teal_crc32(s->manifest, (size_t)bytes)) rc = TEAL_CORRUPT;
    if (rc == TEAL_OK) rc = validate_manifest(s);
    if (rc != TEAL_OK) teal_snapshot_release(s);
    else *out = s;
    return rc;
}

/* Two valid commits must describe one append history. A damaged inactive
 * manifest is recoverable, but incompatible complete histories are not. */
static bool extends_previous(const teal_snapshot *s, const teal_snapshot *old) {
    size_t previous = old->info.segments;
    if (s->info.amount_type != old->info.amount_type || s->info.generation - 1 != old->info.generation ||
        s->info.block_rows != old->info.block_rows || s->info.segments < previous ||
        memcmp(s->manifest + HEADER, old->manifest + HEADER, previous * ENTRY))
        return false;
    uint64_t start =
        previous == s->info.segments ? s->manifest_offset : teal_le64(s->manifest + HEADER + previous * ENTRY);
    return start >= old->manifest_offset + manifest_size(previous);
}

teal_status teal_restore(int fd, bool streaming, teal_snapshot **out, teal_error *error) {
    uint64_t length;
    if (teal_file_length(fd, &length) != TEAL_OK) return db_error(error, TEAL_IO, "expected a regular file");
    if (length < TEAL_DATA_START + HEADER)
        return db_error(error, TEAL_CORRUPT, "file shorter than the first commit");
    uint8_t roots[2][TEAL_ROOT_BYTES];
    uint64_t generation[2] = {0};
    bool damaged = false;
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t *p = roots[i];
        teal_status rc = teal_read_at(fd, i * TEAL_ROOT_BYTES, p, TEAL_ROOT_BYTES);
        if (rc != TEAL_OK) return db_error(error, rc, "cannot read root slots");
        if (zero_bytes(p, TEAL_ROOT_BYTES)) continue;
        if (memcmp(p, "TEALROOT", 8) || teal_crc32(p, ROOT_CRC) != teal_le32(p + ROOT_CRC)) {
            damaged = true;
            continue;
        }
        if (!compatible(p)) return db_error(error, TEAL_INCOMPATIBLE, "unsupported root version or schema");
        uint64_t g = teal_le64(p + 16);
        if (!g || (g - 1) % 2 != i || !zero_bytes(p + 44, ROOT_CRC - 44)) {
            damaged = true;
            continue;
        }
        generation[i] = g;
    }
    unsigned first = generation[1] > generation[0] ? 1 : 0;
    for (unsigned j = 0; j < 2; ++j) {
        unsigned slot = first ^ j;
        if (!generation[slot]) continue;
        teal_snapshot *s = NULL;
        teal_status rc = read_manifest(fd, length, roots[slot], &s);
        if (rc == TEAL_OK && !streaming) rc = allocate_blocks(s, s->info.rows, NULL);
        if (rc == TEAL_OK) rc = teal_read_segments(fd, s, streaming, NULL, NULL);
        if (rc == TEAL_OK && j == 0 && generation[slot ^ 1]) {
            teal_snapshot *old = NULL;
            teal_status prior = read_manifest(fd, length, roots[slot ^ 1], &old);
            bool conflict = prior == TEAL_OK && !extends_previous(s, old);
            teal_snapshot_release(old);
            if (conflict) {
                teal_snapshot_release(s);
                return db_error(error, TEAL_CORRUPT, "conflicting committed histories");
            }
            if (prior == TEAL_CORRUPT) damaged = true;
            else rc = prior;
        }
        if (rc == TEAL_OK) {
            s->info.recovered = damaged || (generation[slot] > 1 && !generation[slot ^ 1]);
            *out = s;
            return TEAL_OK;
        }
        teal_snapshot_release(s);
        /* A read failure or an unknown format is not evidence of a torn commit. */
        if (rc != TEAL_CORRUPT) return db_error(error, rc, "cannot restore committed snapshot");
        damaged = true;
    }
    return db_error(error, TEAL_CORRUPT, "neither root references a complete valid snapshot");
}

static teal_status write_record(int fd, uint64_t offset, const uint8_t *bytes, size_t n, const char *stage) {
#ifdef TEAL_STORAGE_TEST
    /* Only the test binary splits writes so a process can be killed mid-record. */
    size_t first = n / 2;
    TRY(teal_write_at(fd, offset, bytes, first));
    if (teal_storage_fault(stage)) return TEAL_IO;
    offset += first;
    bytes += first;
    n -= first;
#else
    (void)stage;
#endif
    return teal_write_at(fd, offset, bytes, n);
}

static teal_status write_segments(int fd, teal_snapshot *s, size_t first, size_t start, uint64_t *offset) {
    if (first == s->info.segments) return TEAL_OK;
    uint8_t *buffer = NULL;
    size_t capacity = 0;
    teal_status rc = TEAL_OK;
    for (size_t i = first; i < s->info.segments; ++i) {
        size_t n = s->info.rows - start;
        if (n > s->info.block_rows) n = s->info.block_rows;
        size_t extra = 0;
        if (s->info.amount_type == TEAL_TEXT) {
            for (size_t j = start; j < start + n; ++j) {
                size_t local = j;
                teal_column col = column_at(s->table, true, &local);
                if (valid_at(col, local)) extra += strlen(slot_text(col.values[local]));
                if (extra > MAX_SEGMENT_TEXT) {
                    rc = TEAL_RESOURCE_LIMIT;
                    break;
                }
            }
            if (rc != TEAL_OK) break;
        }
        size_t bytes = segment_size(n) + extra;
        rc = teal_reserve_bytes(&buffer, &capacity, bytes);
        if (rc) break;
        rc = transfer(s->table, start, n, buffer, extra, true);
        if (rc != TEAL_OK) break;
        uint8_t *e = s->manifest + HEADER + i * ENTRY;
        put64(e, *offset);
        put32(e + 8, (uint32_t)n);
        put32(e + 12, (uint32_t)extra);
        key_stats(s->table, start, n, e + 16);
        put32(e + 36, teal_crc32(buffer, bytes));
        rc = write_record(fd, *offset, buffer, bytes, "partial_segment");
        if (rc != TEAL_OK) break;
        *offset += bytes;
        start += n;
    }
    free(buffer);
    return rc;
}

/* Refuse to extend a truncated or externally replaced base commit. This
 * check supplements the lock, which remains required for all writers. */
static teal_status check_base(int fd, const teal_snapshot *s, uint64_t length) {
    size_t len = manifest_size(s->info.segments);
    if (s->manifest_offset > length || len > length - s->manifest_offset) return TEAL_CORRUPT;
    uint8_t expected[TEAL_ROOT_BYTES], actual[TEAL_ROOT_BYTES];
    uint64_t slot = (s->info.generation - 1) % 2;
    make_root(s, expected);
    teal_status rc = teal_read_at(fd, slot * TEAL_ROOT_BYTES, actual, sizeof(actual));
    if (rc != TEAL_OK) return rc;
    if (memcmp(actual, expected, sizeof(actual))) return TEAL_CORRUPT;
    for (size_t i = 0; i < len; i += sizeof(actual)) {
        size_t n = len - i < sizeof(actual) ? len - i : sizeof(actual);
        rc = teal_read_at(fd, s->manifest_offset + i, actual, n);
        if (rc != TEAL_OK) return rc;
        if (memcmp(actual, s->manifest + i, n)) return TEAL_CORRUPT;
    }
    return TEAL_OK;
}

static teal_status persist(int fd, teal_snapshot *s, const teal_snapshot *previous, teal_error *error) {
    uint64_t offset;
    if (teal_file_length(fd, &offset) != TEAL_OK) return db_error(error, TEAL_IO, "cannot locate end of database");
    size_t first = 0, start = 0;
    if (previous) {
        teal_status base = check_base(fd, previous, offset);
        if (base != TEAL_OK) return db_error(error, base, "base commit changed before append");
        first = previous->info.segments;
        start = previous->info.rows;
    } else if (offset != TEAL_DATA_START) return TEAL_IO;
    if (teal_storage_fault("before_segment")) return db_error(error, TEAL_IO, "cannot write segment");
    teal_status rc = write_segments(fd, s, first, start, &offset);
    if (rc != TEAL_OK) return db_error(error, rc, "segment write failed");
    size_t len = manifest_size(s->info.segments);
    if (teal_storage_fault("before_manifest")) return db_error(error, TEAL_IO, "cannot write manifest");
    rc = write_record(fd, offset, s->manifest, len, "partial_manifest");
    if (rc != TEAL_OK) return db_error(error, rc, "manifest write failed");
    if (teal_storage_fault("data_sync") || teal_sync_file(fd) != TEAL_OK)
        return db_error(error, TEAL_IO, "cannot flush segments and manifest");

    uint8_t root[TEAL_ROOT_BYTES];
    s->manifest_offset = offset;
    make_root(s, root);
    uint64_t slot = (s->info.generation - 1) % 2;
    if (teal_storage_fault("before_root")) return db_error(error, TEAL_IO, "cannot write commit root");
    /* Once root I/O begins, even a reported failure may leave a complete
     * commit on disk. Do not retry or reuse this generation in this handle. */
    rc = write_record(fd, slot * TEAL_ROOT_BYTES, root, sizeof(root), "partial_root");
    if (rc != TEAL_OK) return db_error(error, TEAL_COMMIT_UNKNOWN, "root write failed");
    if (teal_storage_fault("root_sync") || teal_sync_file(fd) != TEAL_OK || teal_storage_fault("before_publish"))
        return db_error(error, TEAL_COMMIT_UNKNOWN, "cannot confirm durable root");
    return TEAL_OK;
}

teal_status teal_commit(int fd, const teal_snapshot *previous, const teal_table *batch, size_t block_rows,
                        teal_type type, teal_snapshot **out, teal_error *error) {
    if (batch && (batch->disk || batch->amount_type != type))
        return db_error(error, TEAL_INCOMPATIBLE, "batch does not match database schema");
    teal_storage_info old = previous ? previous->info : (teal_storage_info){0};
    size_t n = batch ? batch->rows : 0;
    if (old.generation == UINT64_MAX || n > TEAL_MAX_ROWS - old.rows)
        return db_error(error, TEAL_RESOURCE_LIMIT, "database generation or row limit");
    size_t added = n / block_rows + (n % block_rows != 0);
    if (added > TEAL_MAX_SEGMENTS - old.segments)
        return db_error(error, TEAL_RESOURCE_LIMIT, "segment limit, compact into a new file");
    teal_snapshot *s = allocate_snapshot(old.segments + added);
    if (!s) return TEAL_NO_MEMORY;
    s->info.generation = old.generation + 1;
    s->info.amount_type = type;
    s->info.block_rows = block_rows;
    teal_status rc = allocate_blocks(s, old.rows + n, previous ? previous->table : NULL);
    if (rc == TEAL_OK) {
        if (previous) memcpy(s->manifest + HEADER, previous->manifest + HEADER, old.segments * ENTRY);
        rc = copy_batch(s->table, old.rows, batch);
        prefix(s->manifest, "TEALMAN1", s->info.generation, type);
        put64(s->manifest + 24, s->info.rows);
        put64(s->manifest + 32, block_rows);
        put64(s->manifest + 40, s->info.segments);
        if (rc == TEAL_OK) rc = persist(fd, s, previous, error);
    }
    if (rc != TEAL_OK) teal_snapshot_release(s);
    else *out = s;
    return rc;
}
