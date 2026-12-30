/* One process per case and mode. Keep type, NULL and error status separate
 * from display strings, including empty text and the literal string NULL. */
#include "teal_catalog.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static const char *category(teal_status status) {
    switch (status) {
    case TEAL_SQL_ARGUMENT:
        return "invalid_input";
    case TEAL_SYNTAX:
        return "parser";
    case TEAL_BINDING:
        return "binder";
    case TEAL_INPUT:
        return "input";
    case TEAL_CONVERSION:
        return "conversion";
    case TEAL_CATALOG_ERROR:
        return "catalog";
    case TEAL_OVERFLOW:
    case TEAL_NUMERIC_RANGE:
        return "range";
    case TEAL_DIVIDE_BY_ZERO:
        return "division";
    case TEAL_RESOURCE_LIMIT:
        return "resource";
    case TEAL_ARGUMENT_COUNT:
        return "parameters";
    default:
        return "internal";
    }
}

static void print_value(teal_dtype t, teal_datum x) {
    if (x.is_null) {
        fputs("NULL", stdout);
    } else if (t.id == TEAL_TEXT) {
        static const char digits[] = "0123456789abcdef";
        putchar('x');
        for (uint32_t i = 0; i < x.length; ++i) {
            unsigned char v = (unsigned char)x.as.text[i];
            putchar(digits[v >> 4]);
            putchar(digits[v & 15]);
        }
    } else if (t.id == TEAL_HUGEINT || (t.id == TEAL_DECIMAL && t.precision > 18)) {
        fwrite(x.as.text, 1, x.length, stdout);
    } else if (t.id == TEAL_DOUBLE || t.id == TEAL_FLOAT) {
        printf("%.17g", x.as.real);
    } else {
        /* Decimals use the coefficient, temporal types use the Unix epoch. */
        printf("%" PRId64, x.as.i);
    }
}

static teal_status read_rows(teal_output *out) {
    const teal_schema *s = teal_output_schema(out);
    for (uint32_t i = 0; i < s->count; ++i) {
        teal_dtype t = s->fields[i].type;
        if (i)
            putchar('\t');
        if (t.id == TEAL_SQLNULL)
            fputs("\"NULL\"", stdout);
        else if (t.id == TEAL_TIMESTAMP_NS)
            fputs("timestamp_ns", stdout);
        else if (t.id == TEAL_TIME)
            fputs("time", stdout);
        else if (t.id == TEAL_SMALLINT)
            fputs("smallint", stdout);
        else if (t.id == TEAL_INTEGER)
            fputs("integer", stdout);
        else if (t.id == TEAL_FLOAT)
            fputs("float", stdout);
        else if (t.id == TEAL_TIMESTAMP_TZ)
            fputs("timestamp with time zone", stdout);
        else if (t.id == TEAL_HUGEINT)
            fputs("hugeint", stdout);
        else if (t.id == TEAL_DECIMAL)
            printf("decimal(%u,%u)", (unsigned)t.precision, (unsigned)t.scale);
        else
            fputs(teal_type_name((teal_type)t.id), stdout);
    }
    putchar('\n');
    for (;;) {
        const teal_datum *row;
        teal_status rc = teal_output_next(out, &row);
        if (rc != TEAL_OK || !row)
            return rc;
        for (uint32_t i = 0; i < s->count; ++i) {
            if (i)
                putchar('\t');
            print_value(s->fields[i].type, row[i]);
        }
        putchar('\n');
    }
}

int main(int argc, char **argv) {
    if (argc < 3)
        return 2;
    teal_compile_options policy = {0};
    const char *macros[8];
    int count = 0;
    int start = 3;
    while (start < argc && argv[start][0] == '-') {
        const char *option = argv[start++];
        if (!strcmp(option, "--duckdb"))
            policy.dialect = TEAL_DUCKDB_2;
        else if (!strcmp(option, "--nulls-first"))
            policy.nulls_first = true;
        else if (!strcmp(option, "--scalar-first"))
            policy.scalar_subquery_first = true;
        else if (!strcmp(option, "--constant-order"))
            policy.allow_non_integer_order = true;
        else if (!strcmp(option, "--macro") && start < argc && count < 8)
            macros[count++] = argv[start++];
        else if (!strcmp(option, "--null-on-zero"))
            policy.null_on_division_by_zero = true;
        else
            return 2;
    }
    if ((argc - start) % 3)
        return 2;
    teal_run_options opts = {0};
    if (!strcmp(argv[1], "full"))
        opts.no_prune = true;
    else if (!strcmp(argv[1], "spill")) {
        opts.spill = true;
        opts.max_bytes = 4096;
    } else if (strcmp(argv[1], "prune"))
        return 2;

    teal_catalog *catalog = NULL;
    teal_program *program = NULL;
    teal_output *out = NULL;
    teal_error error = {0};
    const char *phase = "fixture";
    teal_status rc = teal_catalog_create(&catalog);
    for (int i = 0; rc == TEAL_OK && i < count; ++i)
        rc = teal_catalog_macro(catalog, macros[i], &error);
    for (int i = start; rc == TEAL_OK && i < argc; i += 3)
        rc = teal_catalog_file(catalog, argv[i], argv[i + 2], argv[i + 1], &error);
    if (rc == TEAL_OK) {
        phase = "compile";
        rc = teal_compile_ex(catalog, argv[2], NULL, 0, &policy, &program, &error);
    }
    if (rc == TEAL_OK) {
        phase = "execute";
        rc = teal_run(catalog, program, NULL, 0, &opts, &out, &error);
    }
    if (rc == TEAL_OK) {
        phase = "fetch";
        rc = read_rows(out);
    }
    if (rc != TEAL_OK)
        fprintf(stderr, "%s\t%s\t%zu\t%s: %s\n", phase, category(rc), error.offset,
                teal_catalog_error_class(rc), error.message ? error.message : teal_status_string(rc));
    teal_output_destroy(out);
    teal_program_destroy(program);
    teal_catalog_destroy(catalog);
    if (fflush(stdout) || ferror(stdout))
        return 2;
    return rc == TEAL_OK ? 0 : 1;
}
