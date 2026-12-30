#ifndef TEAL_CATALOG_H
#define TEAL_CATALOG_H
#include "teal.h"
#ifdef __cplusplus
extern "C" {
#endif

#define TEAL_FIELDS 32
#define TEAL_NAME 64
/* Scalar ids 0 through 5 are the teal_type values. Decimal coefficients are
 * signed integers. Precision 19..38 uses the same coefficient span as HUGEINT. */
#define TEAL_DECIMAL 6
#define TEAL_INTEGER 7
#define TEAL_HUGEINT 8
/* FLOAT uses an exactly widened binary32 in as.real. TIMESTAMP_TZ holds
 * UTC microseconds since the Unix epoch in as.i. */
#define TEAL_FLOAT 9
#define TEAL_TIMESTAMP_TZ 10
/* TIME holds microseconds since midnight. TIMESTAMP_NS uses Unix nanoseconds.
 * SQLNULL is the type of an untyped NULL result. */
#define TEAL_TIME 11
#define TEAL_TIMESTAMP_NS 12
#define TEAL_SQLNULL 13
#define TEAL_SMALLINT 14
typedef struct {
    uint8_t id, precision, scale;
} teal_dtype;
typedef struct {
    char name[TEAL_NAME];
    teal_dtype type;
} teal_field;
typedef struct {
    uint32_t count;
    teal_field fields[TEAL_FIELDS];
} teal_schema;
typedef struct {
    union {
        int64_t i;
        double real;
        const char *text;
    } as;
    /* INTEGER uses as.i. HUGEINT uses a canonical signed base-10 span in
     * as.text, preserving all 128 bits without exposing a compiler extension. */
    uint32_t length; /* TEXT, HUGEINT or wide decimal coefficient bytes, no terminator required */
    uint32_t is_null;
} teal_datum;
typedef struct teal_catalog teal_catalog;
typedef struct teal_program teal_program;
typedef struct teal_output teal_output;
typedef struct teal_budget teal_budget;
typedef struct {
    size_t max_bytes; /* zero selects 64 MiB */
    teal_budget *shared;
    bool spill;
    bool no_prune;
} teal_run_options;
typedef struct {
    uint64_t scanned, skipped, runs, written, join_bytes;
    size_t peak_bytes;
} teal_run_stats;

teal_status teal_catalog_create(teal_catalog **out);
void teal_catalog_destroy(teal_catalog *catalog);
/* CSV field names come from the header, types from an ordered list such as
 * "bigint,text,decimal(12,2)". Pass NULL for a self-describing file. */
teal_status teal_catalog_file(teal_catalog *catalog, const char *name, const char *path,
                              const char *csv_types, teal_error *error);
/* Borrow the existing range engine table until catalog destruction. */
teal_status teal_catalog_table(teal_catalog *catalog, const char *name, const teal_table *table);
/* Native .teal registrations pin the file and a verified manifest. Check
 * recovered and tail_bytes before using data from a damaged file. */
teal_status teal_catalog_info(const teal_catalog *, const char *name, teal_storage_info *info);
const teal_schema *teal_catalog_schema(const teal_catalog *catalog, const char *name);
teal_status teal_catalog_pack(const teal_catalog *catalog, const char *name, const char *destination,
                              teal_error *error);
/* Stable category label for catalog diagnostics. Specifics remain in teal_error. */
const char *teal_catalog_error_class(teal_status status);
teal_status teal_dtype_parse(const char *spec, teal_dtype *out);
teal_status teal_datum_parse(teal_dtype type, const char *value, teal_datum *out);

/* Programs own their constants and schema requirements. Catalogs and programs
 * may be shared after registration. Use separate outputs for each execution. */
typedef struct {
    teal_dialect dialect; /* TEAL_NATIVE (default) or TEAL_DUCKDB_2 */
    bool nulls_first;
    bool allow_non_integer_order;
    bool null_on_division_by_zero;
    bool scalar_subquery_first; /* Take the first row on a multi-row scalar result. */
    bool compact_decimals; /* Retain the original 18-digit coefficient limit. */
} teal_compile_options;

/* An empty catalog supports SELECT without FROM. Options are resolved at
 * compilation, including when saving a plan for the runtime-only build. */
teal_status teal_catalog_macro(teal_catalog *catalog, const char *sql, teal_error *error);
teal_status teal_compile_ex(const teal_catalog *catalog, const char *sql, const teal_dtype *parameters,
                            size_t count, const teal_compile_options *options, teal_program **out,
                            teal_error *error);
teal_status teal_compile(const teal_catalog *catalog, const char *sql, const teal_dtype *parameters,
                         size_t count, teal_program **out, teal_error *error);
teal_status teal_program_save(const teal_program *program, const char *path);
teal_status teal_program_load(const teal_catalog *catalog, const char *path, teal_program **out);
void teal_program_destroy(teal_program *program);
teal_status teal_budget_create(size_t bytes, teal_budget **out);
void teal_budget_destroy(teal_budget *budget); /* after all outputs are released */
teal_status teal_run(const teal_catalog *catalog, const teal_program *program,
                     const teal_datum *parameters, size_t count, const teal_run_options *options,
                     teal_output **out, teal_error *error);
const teal_schema *teal_output_schema(const teal_output *output);
teal_run_stats teal_output_stats(const teal_output *output);
/* The row and all of its strings are borrowed until the next call or destroy.
 * End of input returns TEAL_OK and a NULL row. */
teal_status teal_output_next(teal_output *output, const teal_datum **row);
void teal_output_destroy(teal_output *output);

struct ArrowArray;
struct ArrowSchema;
struct ArrowArrayStream;
/* Borrow immutable Arrow C Data buffers without taking ownership. */
teal_status teal_catalog_arrow(teal_catalog *catalog, const char *name, const struct ArrowSchema *schema,
                               const struct ArrowArray *array);
/* Consume an Arrow C Stream into a private seekable table. The caller owns
 * the stream. Successfully returned arrays are released by Teal. */
teal_status teal_catalog_stream(teal_catalog *catalog, const char *name,
                                struct ArrowArrayStream *stream);
/* Export the remaining result as one Arrow record batch with independent
 * ownership. Call both release callbacks. */
teal_status teal_output_arrow(teal_output *output, struct ArrowSchema *schema, struct ArrowArray *array);
#ifdef __cplusplus
}
#endif
#endif
