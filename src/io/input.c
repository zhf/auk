#include "stream.h"
#include "integer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

teal_status teal_index_input(teal_input *input, size_t block_rows) {
    column_storage *cols = input->columns;
    return teal_table_create((teal_column){cols[0].values, cols[0].validity},
                             (teal_column){cols[1].values, cols[1].validity}, input->rows, block_rows,
                             &input->table);
}

const teal_table *teal_input_table(const teal_input *input) { return input ? input->table : NULL; }

void teal_input_destroy(teal_input *input) {
    if (!input) return;
    teal_table_destroy(input->table);
    teal_free_texts(input->texts);
    for (size_t i = 0; i < 2; ++i) {
        free(input->columns[i].values);
        free(input->columns[i].validity);
    }
    free(input);
}

/* CSV grows geometrically. Parquet can reserve a row group or a whole file.
 * Keep partially resized columns in the owner for cleanup on failure. */
teal_status teal_input_reserve(teal_input *input, size_t capacity) {
    if (capacity <= input->capacity) return TEAL_OK;
    if (capacity > SIZE_MAX / sizeof(int64_t)) return TEAL_NO_MEMORY;
    for (size_t i = 0; i < 2; ++i) {
        column_storage *col = &input->columns[i];
        int64_t *values = realloc(col->values, capacity * sizeof(*values));
        if (!values) return TEAL_NO_MEMORY;
        col->values = values;
        uint8_t *bits = realloc(col->validity, (capacity + 7) / 8);
        if (!bits) return TEAL_NO_MEMORY;
        col->validity = bits;
    }
    input->capacity = capacity;
    return TEAL_OK;
}

static bool append(teal_input *input, int64_t values[2], bool valid[2]) {
    size_t row = input->rows;
    if (row == input->capacity && teal_input_reserve(input, row ? 2 * row : 256)) return false;
    for (size_t i = 0; i < 2; ++i) {
        column_storage *col = &input->columns[i];
        col->values[row] = values[i];
        if (row % 8 == 0) col->validity[row / 8] = 0;
        if (valid[i]) col->validity[row / 8] |= (uint8_t)(1u << (row % 8));
    }
    ++input->rows;
    return true;
}

typedef struct {
    FILE *file;
    char *text;
    size_t text_size;
    size_t pos;
    size_t length;
    unsigned char bytes[8192];
} reader;

static int next_byte(reader *r) {
    if (r->pos == r->length) {
        r->pos = 0;
        r->length = fread(r->bytes, 1, sizeof(r->bytes), r->file);
        if (!r->length) return EOF;
    }
    return r->bytes[r->pos++];
}

static teal_status input_error(teal_error *error, size_t row, size_t field, const char *message) {
    if (error) *error = (teal_error){message, 0, row, field};
    return TEAL_INPUT;
}

/* Quoting applies only to the second field of an explicit TEXT input.
 * An unquoted empty field is NULL, while "" is the empty string. */
static teal_status read_text(reader *r, int *next, void **pool, int64_t *value, bool *valid) {
    int c = *next;
    bool quoted = c == '"';
    if (quoted) c = next_byte(r);
    size_t n = 0;
    teal_status rc = TEAL_OK;
    while (quoted || (c != EOF && c != ',' && c != '\n' && c != '\r')) {
        if (c == EOF || c == 0) return TEAL_INPUT;
        if (c == '"') {
            if (!quoted) return TEAL_INPUT;
            c = next_byte(r);
            if (c != '"') {
                if (c != ',' && c != EOF && c != '\r' && c != '\n') return TEAL_INPUT;
                break;
            }
        }
        if (n == TEAL_MAX_TEXT) return TEAL_RESOURCE_LIMIT;
        if (n == r->text_size) {
            size_t size = n ? 2 * n : 128;
            char *buf = realloc(r->text, size);
            if (!buf) return TEAL_NO_MEMORY;
            r->text = buf;
            r->text_size = size;
        }
        r->text[n++] = (char)c;
        c = next_byte(r);
    }
    *valid = n || quoted;
    *next = c;
    if (*valid) {
        const char *text = n ? r->text : "";
        if (!teal_valid_text(text, n)) return TEAL_INPUT;
        rc = teal_save_text(pool, text, n, SIZE_MAX, value);
    }
    return rc;
}

/* Consume fields across buffer boundaries without storing a whole line.
 * Empty fields are NULL. A sign by itself is never an empty field. */
static teal_status read_csv(reader *r, teal_input *input, teal_type amount_type, teal_emit emit, void *state,
                            teal_error *error) {
    const char *header = "event_id,amount";
    for (size_t i = 0; header[i]; ++i) {
        if (next_byte(r) != header[i]) return input_error(error, 1, 0, "expected header event_id,amount");
    }
    int c = next_byte(r);
    if (c == '\r') {
        if (next_byte(r) != '\n') return input_error(error, 1, 0, "expected LF after CR");
    } else if (c != '\n') {
        if (c == EOF) return TEAL_OK;
        return input_error(error, 1, 0, "expected header event_id,amount");
    }

    size_t row = 1;
    while ((c = next_byte(r)) != EOF) {
        if (row == SIZE_MAX) return TEAL_OVERFLOW;
        ++row;
        int64_t values[2] = {0};
        bool valid[2] = {false, false};
        for (size_t i = 0; i < 2; ++i) {
            if (i == 0 || amount_type == TEAL_BIGINT) {
                teal_integer number = {.negative = c == '-'};
                if (number.negative) c = next_byte(r);
                while ((unsigned)(c - '0') < 10) {
                    if (!teal_integer_digit(&number, (unsigned)(c - '0')))
                        return input_error(error, row, i + 1, "integer outside BIGINT range");
                    c = next_byte(r);
                }
                if (c != ',' && c != '\n' && c != '\r' && c != EOF)
                    return input_error(error, row, i + 1, "expected a signed 64-bit integer or empty field");
                if (number.negative && !number.digits)
                    return input_error(error, row, i + 1, "missing digits after minus sign");
                valid[i] = number.digits;
                values[i] = teal_integer_value(number);
            } else if (amount_type == TEAL_TEXT) {
                teal_status rc = read_text(r, &c, &input->texts, &values[i], &valid[i]);
                if (rc == TEAL_INPUT) return input_error(error, row, 2, "invalid quoted field or UTF-8");
                if (rc != TEAL_OK) return rc;
            } else {
                char text[96];
                size_t n = 0;
                while (c != ',' && c != '\n' && c != '\r' && c != EOF) {
                    if (n == sizeof(text)) return input_error(error, row, 2, "value too long");
                    text[n++] = (char)(amount_type == TEAL_BOOLEAN && c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
                    c = next_byte(r);
                }
                valid[i] = n != 0;
                if (n && amount_type == TEAL_DOUBLE) {
                    double value;
                    if (!parse_real(text, n, &value))
                        return input_error(error, row, 2, "expected a finite DOUBLE");
                    values[i] = encode_double(value);
                } else if (n && (amount_type == TEAL_DATE || amount_type == TEAL_TIMESTAMP)) {
                    if (teal_parse_temporal(amount_type, text, n, &values[i]) != TEAL_OK)
                        return input_error(error, row, 2, "invalid calendar date or timestamp");
                } else if (n) {
                    if (n == 4 && !memcmp(text, "true", 4)) values[i] = 1;
                    else if (n != 5 || memcmp(text, "false", 5))
                        return input_error(error, row, 2, "expected true or false");
                }
            }
            if (i == 0) {
                if (c != ',') return input_error(error, row, 2, "missing second field");
                c = next_byte(r);
            } else if (c == ',') {
                return input_error(error, row, 3, "unexpected extra field");
            }
        }
        if (c == '\r' && next_byte(r) != '\n') return input_error(error, row, 2, "expected LF after CR");
        if (!append(input, values, valid)) return TEAL_NO_MEMORY;
        if (emit && (input->rows == TEAL_DEFAULT_BLOCK_ROWS ||
                     (amount_type == TEAL_TEXT && teal_text_bytes(input->texts) >= 8u * 1024u * 1024u))) {
            TRY(emit_input(input, emit, state));
            input->rows = 0;
            teal_free_texts(input->texts);
            input->texts = NULL;
        }
        if (c == EOF) break;
    }
    return emit ? emit_input(input, emit, state) : TEAL_OK;
}

static teal_status parse_csv(const char *path, teal_input *input, teal_type type, teal_emit emit, void *state,
                             teal_error *error) {
    bool pipe = emit && !strcmp(path, "-");
    FILE *file = pipe ? stdin : fopen(path, "rb");
    if (!file) return input_error(error, 0, 0, "cannot open CSV file");
    reader r = {.file = file};
    teal_status rc = read_csv(&r, input, type, emit, state, error);
    free(r.text);
    if (ferror(file)) rc = input_error(error, 0, 0, "CSV read failed");
    if (!pipe && fclose(file) != 0 && rc == TEAL_OK) rc = input_error(error, 0, 0, "cannot close CSV file");
    return rc;
}

teal_status teal_scan_csv(const char *path, teal_type type, teal_emit emit, void *state, teal_error *error) {
    teal_input *input = calloc(1, sizeof(*input));
    if (!input) return TEAL_NO_MEMORY;
    teal_status rc = parse_csv(path, input, type, emit, state, error);
    teal_input_destroy(input);
    return rc;
}

teal_status teal_load_csv_typed(const char *path, teal_type type, size_t block_rows, teal_input **out,
                                teal_error *error) {
    if (error) *error = (teal_error){0};
    if (!out) return TEAL_INVALID;
    *out = NULL;
    if (!path || !block_rows || type < TEAL_BIGINT || type > TEAL_TIMESTAMP) return TEAL_INVALID;
    teal_input *input = calloc(1, sizeof(*input));
    if (!input) return TEAL_NO_MEMORY;
    teal_status rc = parse_csv(path, input, type, NULL, NULL, error);
    if (rc == TEAL_OK) rc = teal_index_input(input, block_rows);
    if (rc != TEAL_OK) {
        teal_input_destroy(input);
        return rc;
    }
    input->table->amount_type = type;
    *out = input;
    return TEAL_OK;
}

teal_status teal_load_csv(const char *path, size_t block_rows, teal_input **out, teal_error *error) {
    return teal_load_csv_typed(path, TEAL_BIGINT, block_rows, out, error);
}
