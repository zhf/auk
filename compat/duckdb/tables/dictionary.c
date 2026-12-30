#include "adapter.h"

/* Hashes are only a lookup accelerator. Always check the length and bytes
 * before reusing a code, including when translating join keys. */
static uint32_t text_hash(cell v) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < v.length; i++) h = (h ^ (unsigned char)v.as.text[i]) * 16777619u;
    return h;
}

static size_t slot_for(const dc_dictionary *d, cell v, uint32_t hash) {
    size_t mask = 2 * d->capacity - 1;
    size_t slot = hash & mask;
    while (d->slots[slot]) {
        uint32_t code = d->slots[slot];
        cell stored = dc_text(d, code);
        if (stored.length == v.length && (!v.length || !memcmp(stored.as.text, v.as.text, v.length))) break;
        slot = (slot + 1) & mask;
    }
    return slot;
}

uint32_t dc_find_word(const dc_dictionary *d, cell v) {
    return d->count && !v.is_null ? d->slots[slot_for(d, v, text_hash(v))] : 0;
}

uint32_t dc_translate_word(const dc_dictionary *from, const dc_dictionary *to, uint32_t code) {
    if (from == to) return code;
    if (!to->count) return 0;
    cell v = dc_text(from, code);
    uint32_t hash = code <= DC_WORDS ? from->words[code - 1].hash : text_hash(v);
    return to->slots[slot_for(to, v, hash)];
}

static size_t index_bytes(size_t capacity) {
    size_t words = capacity < DC_WORDS ? capacity : DC_WORDS;
    return words * sizeof(dc_word) + (capacity - words) / DC_WORDS * sizeof(dc_page) +
           2 * capacity * sizeof(uint32_t);
}

static void rebuild(dc_dictionary *d) {
    if (!d->capacity) return;
    memset(d->slots, 0, 2 * d->capacity * sizeof(uint32_t));
    for (size_t i = 0; i < d->count; i++) {
        uint32_t code = (uint32_t)i + 1;
        cell v = dc_text(d, code);
        size_t slot = slot_for(d, v, i < DC_WORDS ? d->words[i].hash : text_hash(v));
        d->slots[slot] = code;
    }
}

static void release_index(const dc_dictionary *d, workspace *w) {
    w->used -= index_bytes(d->capacity);
    free(d->words);
}

static teal_status grow(dc_dictionary *d, const dc_dictionary *saved, workspace *w) {
    /* Preserve the original index until commit. Intermediate copies can
     * be freed immediately. Payloads keep their addresses across a resize. */
    if (d->capacity > UINT32_MAX / 2) return TEAL_RESOURCE_LIMIT;
    size_t cap = d->capacity ? d->capacity * 2 : 16;
    size_t bytes = index_bytes(cap);
    if (bytes > r_available(w)) return TEAL_RESOURCE_LIMIT;
    dc_word *words = malloc(bytes);
    if (!words) return TEAL_NO_MEMORY;
    r_charge(w, bytes);
    size_t prefix = cap < DC_WORDS ? cap : DC_WORDS;
    dc_page *pages = (dc_page *)(words + prefix);
    if (d->count) {
        size_t n = d->count < DC_WORDS ? d->count : DC_WORDS;
        memcpy(words, d->words, n * sizeof(dc_word));
        if (d->count > DC_WORDS) memcpy(pages, d->pages, (d->count / DC_WORDS - 1) * sizeof(dc_page));
    }
    if (!saved || d->words != saved->words) release_index(d, w);
    d->capacity = cap;
    d->words = words;
    d->pages = pages;
    d->slots = (uint32_t *)(pages + (cap - prefix) / DC_WORDS);
    rebuild(d);
    return TEAL_OK;
}

/* Sealing is optional. The original page stays intact if the temporary
 * second copy would exceed the resident budget. No pointer escapes the
 * write lock. Codes and hash slots remain unchanged. */
static void seal(dc_page *p, workspace *w) {
    dc_word *words = p->data;
    size_t bytes = 0;
    uint32_t stride = words[0].length;
    for (unsigned i = 0; i < DC_WORDS; i++) {
        bytes += words[i].length;
        if (words[i].length != stride) stride = 0;
    }
    size_t start = stride ? 0 : DC_WORDS * sizeof(uint32_t);
    size_t size = start + bytes;
    if (size > UINT32_MAX || size > r_available(w)) return;
    unsigned char *data = malloc(size);
    if (!data) return;
    r_peak(w, size);
    for (unsigned i = 0; i < DC_WORDS; i++) {
        memcpy(data + start, words[i].data, words[i].length);
        start += words[i].length;
        if (!stride) ((uint32_t *)data)[i] = (uint32_t)start;
        free(words[i].data);
    }
    free(words);
    w->used -= DC_WORDS * (sizeof(dc_word) + 1) + bytes;
    w->used += size;
    *p = (dc_page){data, (uint32_t)size, stride};
}

teal_status dc_intern(dc_dictionary *d, const dc_dictionary *saved, workspace *w, cell v, uint32_t *code) {
    uint32_t hash = text_hash(v);
    size_t slot = 0;
    if (d->count) {
        slot = slot_for(d, v, hash);
        if (d->slots[slot]) {
            *code = d->slots[slot];
            return TEAL_OK;
        }
    }
    if (d->count == d->capacity) {
        TRY(grow(d, saved, w));
        slot = slot_for(d, v, hash);
    }
    size_t bytes = (size_t)v.length + 1;
    size_t offset = d->count % DC_WORDS;
    dc_page *page = d->count < DC_WORDS ? NULL : d->pages + d->count / DC_WORDS - 1;
    size_t extra = page && !offset ? DC_WORDS * sizeof(dc_word) : 0;
    if (extra + bytes > r_available(w)) return TEAL_RESOURCE_LIMIT;
    char *copy = dc_copy(v.as.text, v.length);
    if (!copy) return TEAL_NO_MEMORY;
    if (extra) {
        void *data = malloc(extra);
        if (!data) {
            free(copy);
            return TEAL_NO_MEMORY;
        }
        *page = (dc_page){.data = data};
    }
    r_charge(w, extra + bytes);
    dc_word *words = page ? page->data : d->words;
    words[offset] = (dc_word){copy, v.length, hash};
    *code = d->slots[slot] = (uint32_t)++d->count;
    /* A page containing committed values must remain reversible. */
    if (page && offset + 1 == DC_WORDS && (!saved || saved->count <= d->count - DC_WORDS)) seal(page, w);
    return TEAL_OK;
}

void dc_end_words(dc_dictionary *d, const dc_dictionary *saved, workspace *w, bool commit) {
    if (commit) {
        if (saved->words != d->words) release_index(saved, w);
        size_t partial = saved->count / DC_WORDS;
        if (partial && saved->count % DC_WORDS && d->count / DC_WORDS > partial) seal(d->pages + partial - 1, w);
        return;
    }
    bool changed = d->count != saved->count;
    /* A sealed page in the discarded suffix is always wholly new. */
    for (size_t i = saved->count; i < d->count;) {
        size_t start = i % DC_WORDS;
        size_t n = d->count - i < DC_WORDS - start ? d->count - i : DC_WORDS - start;
        dc_page *page = i < DC_WORDS ? NULL : d->pages + i / DC_WORDS - 1;
        if (page && page->packed_bytes) {
            w->used -= page->packed_bytes;
            free(page->data);
        } else {
            dc_word *words = page ? page->data : d->words;
            for (size_t j = start; j < start + n; j++) {
                w->used -= (size_t)words[j].length + 1;
                free(words[j].data);
            }
            if (page && !start) {
                w->used -= DC_WORDS * sizeof(dc_word);
                free(words);
            }
        }
        i += n;
    }
    if (d->words != saved->words) release_index(d, w);
    *d = *saved;
    if (changed) rebuild(d);
}
