#ifndef AUK_CATALOG_H
#define AUK_CATALOG_H
#include "auk.h"
#ifdef __cplusplus
extern "C" {
#endif

#define AUK_FIELDS 32
#define AUK_NAME 64
/* Scalar ids 0 through 5 are the auk_type values. Decimal coefficients are
 * signed integers. Precision 19..38 uses the same coefficient span as HUGEINT. */
#define AUK_DECIMAL 6
#define AUK_INTEGER 7
#define AUK_HUGEINT 8
/* FLOAT uses an exactly widened binary32 in as.real. TIMESTAMP_TZ holds
 * UTC microseconds since the Unix epoch in as.i. */
#define AUK_FLOAT 9
#define AUK_TIMESTAMP_TZ 10
/* TIME holds microseconds since midnight. TIMESTAMP_NS uses Unix nanoseconds.
 * SQLNULL is the type of an untyped NULL result. */
#define AUK_TIME 11
#define AUK_TIMESTAMP_NS 12
#define AUK_SQLNULL 13
#define AUK_SMALLINT 14
typedef struct {
    uint8_t id, precision, scale;
} auk_dtype;
typedef struct {
    char name[AUK_NAME];
    auk_dtype type;
} auk_field;
typedef struct {
    uint32_t count;
    auk_field fields[AUK_FIELDS];
} auk_schema;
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
} auk_datum;
typedef struct auk_catalog auk_catalog;
typedef struct auk_program auk_program;
typedef struct auk_output auk_output;
typedef struct auk_budget auk_budget;
typedef struct {
    size_t max_bytes; /* zero selects 64 MiB */
    auk_budget *shared;
    bool spill;
    bool no_prune;
} auk_run_options;
typedef struct {
    uint64_t scanned, skipped, runs, written, join_bytes;
    size_t peak_bytes;
} auk_run_stats;

auk_status auk_catalog_create(auk_catalog **out);
void auk_catalog_destroy(auk_catalog *catalog);
/* Attach a checkpointed DuckDB file read-only. NULL alias registers main
 * tables under their original names. Registration is all-or-nothing. */
auk_status auk_catalog_attach_duckdb(auk_catalog *catalog, const char *path, const char *alias, auk_error *error);
/* CSV field names come from the header, types from an ordered list such as
 * "bigint,text,decimal(12,2)". Pass NULL for a self-describing file. */
auk_status auk_catalog_file(auk_catalog *catalog, const char *name, const char *path,
                              const char *csv_types, auk_error *error);
/* Borrow the existing range engine table until catalog destruction. */
auk_status auk_catalog_table(auk_catalog *catalog, const char *name, const auk_table *table);
/* Native .auk registrations pin the file and a verified manifest. Check
 * recovered and tail_bytes before using data from a damaged file. */
auk_status auk_catalog_info(const auk_catalog *, const char *name, auk_storage_info *info);
const auk_schema *auk_catalog_schema(const auk_catalog *catalog, const char *name);
auk_status auk_catalog_pack(const auk_catalog *catalog, const char *name, const char *destination,
                              auk_error *error);
/* Stable category label for catalog diagnostics. Specifics remain in auk_error. */
const char *auk_catalog_error_class(auk_status status);
auk_status auk_dtype_parse(const char *spec, auk_dtype *out);
auk_status auk_datum_parse(auk_dtype type, const char *value, auk_datum *out);

/* Programs own their constants and schema requirements. Catalogs and programs
 * may be shared after registration. Use separate outputs for each execution. */
typedef struct {
    auk_dialect dialect; /* AUK_NATIVE (default) or AUK_DUCKDB_2 */
    bool nulls_first;
    bool allow_non_integer_order;
    bool null_on_division_by_zero;
    bool scalar_subquery_first; /* Take the first row on a multi-row scalar result. */
    bool compact_decimals; /* Retain the original 18-digit coefficient limit. */
} auk_compile_options;

/* An empty catalog supports SELECT without FROM. Options are resolved at
 * compilation, including when saving a plan for the runtime-only build. */
auk_status auk_catalog_macro(auk_catalog *catalog, const char *sql, auk_error *error);
auk_status auk_compile_ex(const auk_catalog *catalog, const char *sql, const auk_dtype *parameters,
                            size_t count, const auk_compile_options *options, auk_program **out,
                            auk_error *error);
auk_status auk_compile(const auk_catalog *catalog, const char *sql, const auk_dtype *parameters,
                         size_t count, auk_program **out, auk_error *error);
auk_status auk_program_save(const auk_program *program, const char *path);
auk_status auk_program_load(const auk_catalog *catalog, const char *path, auk_program **out);
void auk_program_destroy(auk_program *program);
auk_status auk_budget_create(size_t bytes, auk_budget **out);
void auk_budget_destroy(auk_budget *budget); /* after all outputs are released */
auk_status auk_run(const auk_catalog *catalog, const auk_program *program,
                     const auk_datum *parameters, size_t count, const auk_run_options *options,
                     auk_output **out, auk_error *error);
const auk_schema *auk_output_schema(const auk_output *output);
auk_run_stats auk_output_stats(const auk_output *output);
/* The row and all of its strings are borrowed until the next call or destroy.
 * End of input returns AUK_OK and a NULL row. */
auk_status auk_output_next(auk_output *output, const auk_datum **row);
void auk_output_destroy(auk_output *output);

struct ArrowArray;
struct ArrowSchema;
struct ArrowArrayStream;
/* Borrow immutable Arrow C Data buffers without taking ownership. */
auk_status auk_catalog_arrow(auk_catalog *catalog, const char *name, const struct ArrowSchema *schema,
                               const struct ArrowArray *array);
/* Consume an Arrow C Stream into a private seekable table. The caller owns
 * the stream. Successfully returned arrays are released by Auk. */
auk_status auk_catalog_stream(auk_catalog *catalog, const char *name,
                                struct ArrowArrayStream *stream);
/* Export the remaining result as one Arrow record batch with independent
 * ownership. Call both release callbacks. */
auk_status auk_output_arrow(auk_output *output, struct ArrowSchema *schema, struct ArrowArray *array);
#ifdef __cplusplus
}
#endif
#endif
