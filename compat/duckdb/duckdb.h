/* Optional Teal compatibility API. Types and declarations are a subset
 * of DuckDB 2.0.1's duckdb.h, copyright Stichting DuckDB Foundation.
 * See the accompanying DUCKDB-LICENSE. Only declared functions are provided. */
#ifndef TEAL_DUCKDB_H
#define TEAL_DUCKDB_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#ifndef DUCKDB_C_API
#if (defined(__GNUC__) || defined(__clang__)) && !defined(__FTLC__)
#define DUCKDB_C_API __attribute__((visibility("default")))
#else
#define DUCKDB_C_API
#endif
#endif
typedef struct {
    union {
        struct {
            uint32_t length;
            char prefix[4];
            char *ptr;
        } pointer;
        struct {
            uint32_t length;
            char inlined[12];
        } inlined;
    } value;
} duckdb_string_t;
typedef enum duckdb_state { DuckDBSuccess = 0, DuckDBError = 1 } duckdb_state;
typedef uint64_t idx_t;
typedef enum DUCKDB_TYPE {
    DUCKDB_TYPE_INVALID = 0,
    DUCKDB_TYPE_BOOLEAN = 1,
    DUCKDB_TYPE_TINYINT = 2,
    DUCKDB_TYPE_SMALLINT = 3,
    DUCKDB_TYPE_INTEGER = 4,
    DUCKDB_TYPE_BIGINT = 5,
    DUCKDB_TYPE_UTINYINT = 6,
    DUCKDB_TYPE_USMALLINT = 7,
    DUCKDB_TYPE_UINTEGER = 8,
    DUCKDB_TYPE_UBIGINT = 9,
    DUCKDB_TYPE_FLOAT = 10,
    DUCKDB_TYPE_DOUBLE = 11,
    DUCKDB_TYPE_TIMESTAMP = 12,
    DUCKDB_TYPE_DATE = 13,
    DUCKDB_TYPE_TIME = 14,
    DUCKDB_TYPE_INTERVAL = 15,
    DUCKDB_TYPE_HUGEINT = 16,
    DUCKDB_TYPE_VARCHAR = 17,
    DUCKDB_TYPE_BLOB = 18,
    DUCKDB_TYPE_DECIMAL = 19,
    DUCKDB_TYPE_TIMESTAMP_S = 20,
    DUCKDB_TYPE_TIMESTAMP_MS = 21,
    DUCKDB_TYPE_TIMESTAMP_NS = 22,
    DUCKDB_TYPE_ENUM = 23,
    DUCKDB_TYPE_LIST = 24,
    DUCKDB_TYPE_STRUCT = 25,
    DUCKDB_TYPE_MAP = 26,
    DUCKDB_TYPE_UUID = 27,
    DUCKDB_TYPE_UNION = 28,
    DUCKDB_TYPE_BIT = 29,
    DUCKDB_TYPE_TIME_TZ = 30,
    DUCKDB_TYPE_TIMESTAMP_TZ = 31,
    DUCKDB_TYPE_UHUGEINT = 32,
    DUCKDB_TYPE_ARRAY = 33,
    DUCKDB_TYPE_ANY = 34,
    DUCKDB_TYPE_BIGNUM = 35,
    DUCKDB_TYPE_SQLNULL = 36,
    DUCKDB_TYPE_STRING_LITERAL = 37,
    DUCKDB_TYPE_INTEGER_LITERAL = 38,
    DUCKDB_TYPE_TIME_NS = 39,
    DUCKDB_TYPE_GEOMETRY = 40,
    DUCKDB_TYPE_VARIANT = 41,
    DUCKDB_TYPE_TIMESTAMP_TZ_NS = 42,
} DUCKDB_TYPE;
typedef enum duckdb_result_type {
    DUCKDB_RESULT_TYPE_INVALID = 0,
    DUCKDB_RESULT_TYPE_CHANGED_ROWS = 1,
    DUCKDB_RESULT_TYPE_NOTHING = 2,
    DUCKDB_RESULT_TYPE_QUERY_RESULT = 3,
} duckdb_result_type;
typedef enum duckdb_statement_type {
    DUCKDB_STATEMENT_TYPE_INVALID = 0,
    DUCKDB_STATEMENT_TYPE_SELECT = 1,
    DUCKDB_STATEMENT_TYPE_INSERT = 2,
    DUCKDB_STATEMENT_TYPE_UPDATE = 3,
    DUCKDB_STATEMENT_TYPE_EXPLAIN = 4,
    DUCKDB_STATEMENT_TYPE_DELETE = 5,
    DUCKDB_STATEMENT_TYPE_PREPARE = 6,
    DUCKDB_STATEMENT_TYPE_CREATE = 7,
    DUCKDB_STATEMENT_TYPE_EXECUTE = 8,
    DUCKDB_STATEMENT_TYPE_ALTER = 9,
    DUCKDB_STATEMENT_TYPE_TRANSACTION = 10,
    DUCKDB_STATEMENT_TYPE_COPY = 11,
    DUCKDB_STATEMENT_TYPE_ANALYZE = 12,
    DUCKDB_STATEMENT_TYPE_VARIABLE_SET = 13,
    DUCKDB_STATEMENT_TYPE_CREATE_FUNC = 14,
    DUCKDB_STATEMENT_TYPE_DROP = 15,
    DUCKDB_STATEMENT_TYPE_EXPORT = 16,
    DUCKDB_STATEMENT_TYPE_PRAGMA = 17,
    DUCKDB_STATEMENT_TYPE_VACUUM = 18,
    DUCKDB_STATEMENT_TYPE_CALL = 19,
    DUCKDB_STATEMENT_TYPE_SET = 20,
    DUCKDB_STATEMENT_TYPE_LOAD = 21,
    DUCKDB_STATEMENT_TYPE_RELATION = 22,
    DUCKDB_STATEMENT_TYPE_EXTENSION = 23,
    DUCKDB_STATEMENT_TYPE_LOGICAL_PLAN = 24,
    DUCKDB_STATEMENT_TYPE_ATTACH = 25,
    DUCKDB_STATEMENT_TYPE_DETACH = 26,
    DUCKDB_STATEMENT_TYPE_MULTI = 27,
    DUCKDB_STATEMENT_TYPE_COPY_DATABASE = 28,
    DUCKDB_STATEMENT_TYPE_UPDATE_EXTENSIONS = 29,
    DUCKDB_STATEMENT_TYPE_MERGE_INTO = 30,
} duckdb_statement_type;
typedef enum duckdb_error_type {
    DUCKDB_ERROR_INVALID = 0,
    DUCKDB_ERROR_OUT_OF_RANGE = 1,
    DUCKDB_ERROR_CONVERSION = 2,
    DUCKDB_ERROR_UNKNOWN_TYPE = 3,
    DUCKDB_ERROR_DECIMAL = 4,
    DUCKDB_ERROR_MISMATCH_TYPE = 5,
    DUCKDB_ERROR_DIVIDE_BY_ZERO = 6,
    DUCKDB_ERROR_OBJECT_SIZE = 7,
    DUCKDB_ERROR_INVALID_TYPE = 8,
    DUCKDB_ERROR_SERIALIZATION = 9,
    DUCKDB_ERROR_TRANSACTION = 10,
    DUCKDB_ERROR_NOT_IMPLEMENTED = 11,
    DUCKDB_ERROR_EXPRESSION = 12,
    DUCKDB_ERROR_CATALOG = 13,
    DUCKDB_ERROR_PARSER = 14,
    DUCKDB_ERROR_PLANNER = 15,
    DUCKDB_ERROR_SCHEDULER = 16,
    DUCKDB_ERROR_EXECUTOR = 17,
    DUCKDB_ERROR_CONSTRAINT = 18,
    DUCKDB_ERROR_INDEX = 19,
    DUCKDB_ERROR_STAT = 20,
    DUCKDB_ERROR_CONNECTION = 21,
    DUCKDB_ERROR_SYNTAX = 22,
    DUCKDB_ERROR_SETTINGS = 23,
    DUCKDB_ERROR_BINDER = 24,
    DUCKDB_ERROR_NETWORK = 25,
    DUCKDB_ERROR_OPTIMIZER = 26,
    DUCKDB_ERROR_NULL_POINTER = 27,
    DUCKDB_ERROR_IO = 28,
    DUCKDB_ERROR_INTERRUPT = 29,
    DUCKDB_ERROR_FATAL = 30,
    DUCKDB_ERROR_INTERNAL = 31,
    DUCKDB_ERROR_INVALID_INPUT = 32,
    DUCKDB_ERROR_OUT_OF_MEMORY = 33,
    DUCKDB_ERROR_PERMISSION = 34,
    DUCKDB_ERROR_PARAMETER_NOT_RESOLVED = 35,
    DUCKDB_ERROR_PARAMETER_NOT_ALLOWED = 36,
    DUCKDB_ERROR_DEPENDENCY = 37,
    DUCKDB_ERROR_HTTP = 38,
    DUCKDB_ERROR_MISSING_EXTENSION = 39,
    DUCKDB_ERROR_AUTOLOAD = 40,
    DUCKDB_ERROR_SEQUENCE = 41,
    DUCKDB_ERROR_DATA_CORRUPTION = 43,
    DUCKDB_INVALID_CONFIGURATION = 42,
    DUCKDB_ERROR_RESOURCE_IN_USE = 44,
} duckdb_error_type;
typedef DUCKDB_TYPE duckdb_type;
struct duckdb_date {
    int32_t days;
};
typedef struct duckdb_date duckdb_date;
struct duckdb_timestamp {
    int64_t micros;
};
typedef struct duckdb_timestamp duckdb_timestamp;
struct duckdb_hugeint {
    uint64_t lower;
    int64_t upper;
};
typedef struct duckdb_hugeint duckdb_hugeint;
struct duckdb_decimal {
    uint8_t width;
    uint8_t scale;
    duckdb_hugeint value;
};
typedef struct duckdb_decimal duckdb_decimal;
struct duckdb_column {
    void *deprecated_data;
    bool *deprecated_nullmask;
    duckdb_type deprecated_type;
    char *deprecated_name;
    void *internal_data;
};
typedef struct duckdb_column duckdb_column;
struct duckdb_result {
    idx_t deprecated_column_count;
    idx_t deprecated_row_count;
    idx_t deprecated_rows_changed;
    duckdb_column *deprecated_columns;
    char *deprecated_error_message;
    void *internal_data;
};
typedef struct duckdb_result duckdb_result;
struct duckdb_string {
    char *data;
    idx_t size;
};
typedef struct duckdb_string duckdb_string;
typedef struct _duckdb_error_data {
    void *internal_ptr;
} *duckdb_error_data;
typedef struct _duckdb_database {
    void *internal_ptr;
} *duckdb_database;
typedef struct _duckdb_connection {
    void *internal_ptr;
} *duckdb_connection;
typedef struct _duckdb_config {
    void *internal_ptr;
} *duckdb_config;
typedef struct _duckdb_appender {
    void *internal_ptr;
} *duckdb_appender;
typedef struct _duckdb_prepared_statement {
    void *internal_ptr;
} *duckdb_prepared_statement;
typedef struct _duckdb_logical_type {
    void *internal_ptr;
} *duckdb_logical_type;
typedef struct _duckdb_data_chunk {
    void *internal_ptr;
} *duckdb_data_chunk;
typedef struct _duckdb_vector {
    void *internal_ptr;
} *duckdb_vector;

DUCKDB_C_API duckdb_state duckdb_appender_create(duckdb_connection connection, const char *schema,
                                                 const char *table, duckdb_appender *out_appender);
DUCKDB_C_API duckdb_state duckdb_appender_create_ext(duckdb_connection connection, const char *catalog,
                                                     const char *schema, const char *table,
                                                     duckdb_appender *out_appender);
DUCKDB_C_API idx_t duckdb_appender_column_count(duckdb_appender appender);
DUCKDB_C_API duckdb_logical_type duckdb_appender_column_type(duckdb_appender appender, idx_t col_idx);
DUCKDB_C_API const char *duckdb_appender_error(duckdb_appender appender);
DUCKDB_C_API duckdb_error_data duckdb_appender_error_data(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_appender_flush(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_appender_clear(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_appender_close(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_appender_destroy(duckdb_appender *appender);
DUCKDB_C_API duckdb_state duckdb_appender_add_column(duckdb_appender appender, const char *name);
DUCKDB_C_API duckdb_state duckdb_appender_clear_columns(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_appender_begin_row(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_appender_end_row(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_append_default(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_append_bool(duckdb_appender appender, bool value);
DUCKDB_C_API duckdb_state duckdb_append_int8(duckdb_appender appender, int8_t value);
DUCKDB_C_API duckdb_state duckdb_append_int16(duckdb_appender appender, int16_t value);
DUCKDB_C_API duckdb_state duckdb_append_int32(duckdb_appender appender, int32_t value);
DUCKDB_C_API duckdb_state duckdb_append_int64(duckdb_appender appender, int64_t value);
DUCKDB_C_API duckdb_state duckdb_append_hugeint(duckdb_appender appender, duckdb_hugeint value);
DUCKDB_C_API duckdb_state duckdb_append_uint8(duckdb_appender appender, uint8_t value);
DUCKDB_C_API duckdb_state duckdb_append_uint16(duckdb_appender appender, uint16_t value);
DUCKDB_C_API duckdb_state duckdb_append_uint32(duckdb_appender appender, uint32_t value);
DUCKDB_C_API duckdb_state duckdb_append_uint64(duckdb_appender appender, uint64_t value);
DUCKDB_C_API duckdb_state duckdb_append_float(duckdb_appender appender, float value);
DUCKDB_C_API duckdb_state duckdb_append_double(duckdb_appender appender, double value);
DUCKDB_C_API duckdb_state duckdb_append_date(duckdb_appender appender, duckdb_date value);
DUCKDB_C_API duckdb_state duckdb_append_timestamp(duckdb_appender appender, duckdb_timestamp value);
DUCKDB_C_API duckdb_state duckdb_append_varchar(duckdb_appender appender, const char *val);
DUCKDB_C_API duckdb_state duckdb_append_varchar_length(duckdb_appender appender, const char *val,
                                                       idx_t length);
DUCKDB_C_API duckdb_state duckdb_append_null(duckdb_appender appender);
DUCKDB_C_API duckdb_state duckdb_append_data_chunk(duckdb_appender appender, duckdb_data_chunk chunk);
DUCKDB_C_API duckdb_data_chunk duckdb_create_data_chunk(duckdb_logical_type *types, idx_t column_count);
DUCKDB_C_API void duckdb_data_chunk_reset(duckdb_data_chunk chunk);
DUCKDB_C_API void duckdb_data_chunk_set_size(duckdb_data_chunk chunk, idx_t size);
DUCKDB_C_API void duckdb_vector_ensure_validity_writable(duckdb_vector vector);
DUCKDB_C_API void duckdb_vector_assign_string_element(duckdb_vector vector, idx_t index,
                                                      const char *str);
DUCKDB_C_API void duckdb_vector_assign_string_element_len(duckdb_vector vector, idx_t index,
                                                          const char *str, idx_t str_len);
DUCKDB_C_API void duckdb_validity_set_row_validity(uint64_t *validity, idx_t row, bool valid);
DUCKDB_C_API void duckdb_validity_set_row_invalid(uint64_t *validity, idx_t row);
DUCKDB_C_API void duckdb_validity_set_row_valid(uint64_t *validity, idx_t row);

DUCKDB_C_API duckdb_error_data duckdb_create_error_data(duckdb_error_type type, const char *message);
DUCKDB_C_API void duckdb_destroy_error_data(duckdb_error_data *error_data);
DUCKDB_C_API duckdb_error_type duckdb_error_data_error_type(duckdb_error_data error_data);
DUCKDB_C_API const char *duckdb_error_data_message(duckdb_error_data error_data);
DUCKDB_C_API bool duckdb_error_data_has_error(duckdb_error_data error_data);
DUCKDB_C_API const char *duckdb_library_version(void);
DUCKDB_C_API void *duckdb_malloc(size_t size);
DUCKDB_C_API void duckdb_free(void *ptr);
DUCKDB_C_API duckdb_state duckdb_create_config(duckdb_config *out_config);
DUCKDB_C_API void duckdb_destroy_config(duckdb_config *config);
DUCKDB_C_API duckdb_state duckdb_set_config(duckdb_config config, const char *name, const char *option);
DUCKDB_C_API size_t duckdb_config_count(void);
DUCKDB_C_API duckdb_state duckdb_get_config_flag(size_t index, const char **out_name,
                                                 const char **out_description);
DUCKDB_C_API duckdb_state duckdb_open(const char *path, duckdb_database *out_database);
DUCKDB_C_API duckdb_state duckdb_open_ext(const char *path, duckdb_database *out_database,
                                          duckdb_config config, char **out_error);
DUCKDB_C_API void duckdb_close(duckdb_database *database);
DUCKDB_C_API duckdb_state duckdb_connect(duckdb_database database, duckdb_connection *out_connection);
DUCKDB_C_API void duckdb_disconnect(duckdb_connection *connection);
DUCKDB_C_API duckdb_state duckdb_query(duckdb_connection connection, const char *query,
                                       duckdb_result *out_result);
DUCKDB_C_API void duckdb_destroy_result(duckdb_result *result);
DUCKDB_C_API const char *duckdb_result_error(duckdb_result *result);
DUCKDB_C_API duckdb_error_type duckdb_result_error_type(duckdb_result *result);
DUCKDB_C_API idx_t duckdb_column_count(duckdb_result *result);
DUCKDB_C_API const char *duckdb_column_name(duckdb_result *result, idx_t col);
DUCKDB_C_API duckdb_type duckdb_column_type(duckdb_result *result, idx_t col);
DUCKDB_C_API duckdb_logical_type duckdb_column_logical_type(duckdb_result *result, idx_t col);
DUCKDB_C_API idx_t duckdb_row_count(duckdb_result *result);
DUCKDB_C_API idx_t duckdb_rows_changed(duckdb_result *result);
DUCKDB_C_API duckdb_statement_type duckdb_result_statement_type(duckdb_result result);
DUCKDB_C_API duckdb_result_type duckdb_result_return_type(duckdb_result result);
DUCKDB_C_API duckdb_state duckdb_prepare(duckdb_connection connection, const char *query,
                                         duckdb_prepared_statement *out_prepared_statement);
DUCKDB_C_API void duckdb_destroy_prepare(duckdb_prepared_statement *prepared_statement);
DUCKDB_C_API const char *duckdb_prepare_error(duckdb_prepared_statement prepared_statement);
DUCKDB_C_API idx_t duckdb_nparams(duckdb_prepared_statement prepared_statement);
DUCKDB_C_API const char *duckdb_parameter_name(duckdb_prepared_statement prepared_statement,
                                               idx_t index);
DUCKDB_C_API duckdb_type duckdb_param_type(duckdb_prepared_statement prepared_statement,
                                           idx_t param_idx);
DUCKDB_C_API duckdb_logical_type duckdb_param_logical_type(duckdb_prepared_statement prepared_statement,
                                                           idx_t param_idx);
DUCKDB_C_API duckdb_state duckdb_bind_parameter_index(duckdb_prepared_statement prepared_statement,
                                                      idx_t *param_idx_out, const char *name);
DUCKDB_C_API duckdb_state duckdb_clear_bindings(duckdb_prepared_statement prepared_statement);
DUCKDB_C_API duckdb_statement_type duckdb_prepared_statement_type(duckdb_prepared_statement statement);
DUCKDB_C_API idx_t duckdb_prepared_statement_column_count(duckdb_prepared_statement prepared_statement);
DUCKDB_C_API const char *
duckdb_prepared_statement_column_name(duckdb_prepared_statement prepared_statement, idx_t col_idx);
DUCKDB_C_API duckdb_type
duckdb_prepared_statement_column_type(duckdb_prepared_statement prepared_statement, idx_t col_idx);
DUCKDB_C_API duckdb_logical_type duckdb_prepared_statement_column_logical_type(
    duckdb_prepared_statement prepared_statement, idx_t col_idx);
DUCKDB_C_API duckdb_state duckdb_bind_null(duckdb_prepared_statement prepared_statement,
                                           idx_t param_idx);
DUCKDB_C_API duckdb_state duckdb_bind_boolean(duckdb_prepared_statement prepared_statement,
                                              idx_t param_idx, bool val);
DUCKDB_C_API duckdb_state duckdb_bind_int8(duckdb_prepared_statement prepared_statement, idx_t param_idx,
                                           int8_t val);
DUCKDB_C_API duckdb_state duckdb_bind_int16(duckdb_prepared_statement prepared_statement,
                                            idx_t param_idx, int16_t val);
DUCKDB_C_API duckdb_state duckdb_bind_int32(duckdb_prepared_statement prepared_statement,
                                            idx_t param_idx, int32_t val);
DUCKDB_C_API duckdb_state duckdb_bind_int64(duckdb_prepared_statement prepared_statement,
                                            idx_t param_idx, int64_t val);
DUCKDB_C_API duckdb_state duckdb_bind_uint8(duckdb_prepared_statement prepared_statement,
                                            idx_t param_idx, uint8_t val);
DUCKDB_C_API duckdb_state duckdb_bind_uint16(duckdb_prepared_statement prepared_statement,
                                             idx_t param_idx, uint16_t val);
DUCKDB_C_API duckdb_state duckdb_bind_uint32(duckdb_prepared_statement prepared_statement,
                                             idx_t param_idx, uint32_t val);
DUCKDB_C_API duckdb_state duckdb_bind_uint64(duckdb_prepared_statement prepared_statement,
                                             idx_t param_idx, uint64_t val);
DUCKDB_C_API duckdb_state duckdb_bind_float(duckdb_prepared_statement prepared_statement,
                                            idx_t param_idx, float val);
DUCKDB_C_API duckdb_state duckdb_bind_double(duckdb_prepared_statement prepared_statement,
                                             idx_t param_idx, double val);
DUCKDB_C_API duckdb_state duckdb_bind_hugeint(duckdb_prepared_statement prepared_statement,
                                              idx_t param_idx, duckdb_hugeint val);
DUCKDB_C_API duckdb_state duckdb_bind_decimal(duckdb_prepared_statement prepared_statement,
                                              idx_t param_idx, duckdb_decimal val);
DUCKDB_C_API duckdb_state duckdb_bind_date(duckdb_prepared_statement prepared_statement, idx_t param_idx,
                                           duckdb_date val);
DUCKDB_C_API duckdb_state duckdb_bind_timestamp(duckdb_prepared_statement prepared_statement,
                                                idx_t param_idx, duckdb_timestamp val);
DUCKDB_C_API duckdb_state duckdb_bind_timestamp_tz(duckdb_prepared_statement prepared_statement,
                                                   idx_t param_idx, duckdb_timestamp val);
DUCKDB_C_API duckdb_state duckdb_bind_varchar(duckdb_prepared_statement prepared_statement,
                                              idx_t param_idx, const char *val);
DUCKDB_C_API duckdb_state duckdb_bind_varchar_length(duckdb_prepared_statement prepared_statement,
                                                     idx_t param_idx, const char *val, idx_t length);
DUCKDB_C_API duckdb_state duckdb_execute_prepared(duckdb_prepared_statement prepared_statement,
                                                  duckdb_result *out_result);
DUCKDB_C_API bool duckdb_value_is_null(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API bool duckdb_value_boolean(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API int8_t duckdb_value_int8(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API int16_t duckdb_value_int16(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API int32_t duckdb_value_int32(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API int64_t duckdb_value_int64(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API uint8_t duckdb_value_uint8(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API uint16_t duckdb_value_uint16(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API uint32_t duckdb_value_uint32(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API uint64_t duckdb_value_uint64(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API float duckdb_value_float(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API double duckdb_value_double(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API duckdb_hugeint duckdb_value_hugeint(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API duckdb_decimal duckdb_value_decimal(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API duckdb_date duckdb_value_date(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API duckdb_timestamp duckdb_value_timestamp(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API char *duckdb_value_varchar(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API char *duckdb_value_varchar_internal(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API duckdb_string duckdb_value_string(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API duckdb_string duckdb_value_string_internal(duckdb_result *result, idx_t col, idx_t row);
DUCKDB_C_API void *duckdb_column_data(duckdb_result *result, idx_t col);
DUCKDB_C_API bool *duckdb_nullmask_data(duckdb_result *result, idx_t col);
DUCKDB_C_API duckdb_logical_type duckdb_create_logical_type(duckdb_type type);
DUCKDB_C_API duckdb_logical_type duckdb_create_decimal_type(uint8_t width, uint8_t scale);
DUCKDB_C_API void duckdb_destroy_logical_type(duckdb_logical_type *type);
DUCKDB_C_API duckdb_type duckdb_get_type_id(duckdb_logical_type type);
DUCKDB_C_API uint8_t duckdb_decimal_width(duckdb_logical_type type);
DUCKDB_C_API uint8_t duckdb_decimal_scale(duckdb_logical_type type);
DUCKDB_C_API duckdb_type duckdb_decimal_internal_type(duckdb_logical_type type);
DUCKDB_C_API bool duckdb_result_is_streaming(duckdb_result result);
DUCKDB_C_API idx_t duckdb_result_chunk_count(duckdb_result result);
DUCKDB_C_API duckdb_data_chunk duckdb_result_get_chunk(duckdb_result result, idx_t chunk_index);
DUCKDB_C_API duckdb_data_chunk duckdb_fetch_chunk(duckdb_result result);
DUCKDB_C_API void duckdb_destroy_data_chunk(duckdb_data_chunk *chunk);
DUCKDB_C_API idx_t duckdb_data_chunk_get_size(duckdb_data_chunk chunk);
DUCKDB_C_API idx_t duckdb_data_chunk_get_column_count(duckdb_data_chunk chunk);
DUCKDB_C_API duckdb_vector duckdb_data_chunk_get_vector(duckdb_data_chunk chunk, idx_t col_idx);
DUCKDB_C_API idx_t duckdb_vector_size(void);
DUCKDB_C_API void *duckdb_vector_get_data(duckdb_vector vector);
DUCKDB_C_API uint64_t *duckdb_vector_get_validity(duckdb_vector vector);
DUCKDB_C_API duckdb_logical_type duckdb_vector_get_column_type(duckdb_vector vector);
DUCKDB_C_API bool duckdb_validity_row_is_valid(uint64_t *validity, idx_t row);
DUCKDB_C_API uint32_t duckdb_string_t_length(duckdb_string_t string);
DUCKDB_C_API const char *duckdb_string_t_data(duckdb_string_t *string);
DUCKDB_C_API bool duckdb_string_is_inlined(duckdb_string_t string);
#ifdef __cplusplus
}
#endif
#endif
