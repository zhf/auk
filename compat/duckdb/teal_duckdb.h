#ifndef TEAL_DUCKDB_EXTENSION_H
#define TEAL_DUCKDB_EXTENSION_H
#include <duckdb.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Teal-only extension. Register an immutable file in a shared database.
 * CSV needs a comma-separated type list. Pass NULL for self-describing files. */
DUCKDB_C_API duckdb_state teal_duckdb_register_file(duckdb_connection connection, const char *name,
                                                    const char *path, const char *csv_types,
                                                    char **out_error);

#ifdef __cplusplus
}
#endif
#endif
