/* One process per case and mode. Keep type, NULL and error status separate
 * from display strings, including empty text and the literal string NULL. */
#include "auk_catalog.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static const char *category(auk_status status) {
    switch (status) {
    case AUK_SQL_ARGUMENT:
        return "invalid_input";
    case AUK_SYNTAX:
        return "parser";
    case AUK_BINDING:
        return "binder";
    case AUK_INPUT:
        return "input";
    case AUK_CONVERSION:
        return "conversion";
    case AUK_CATALOG_ERROR:
        return "catalog";
    case AUK_OVERFLOW:
    case AUK_NUMERIC_RANGE:
        return "range";
    case AUK_DIVIDE_BY_ZERO:
        return "division";
    case AUK_RESOURCE_LIMIT:
        return "resource";
    case AUK_ARGUMENT_COUNT:
        return "parameters";
    default:
        return "internal";
    }
}

static void print_value(auk_dtype t, auk_datum x) {
    if (x.is_null) {
        fputs("NULL", stdout);
    } else if (t.id == AUK_TEXT) {
        static const char digits[] = "0123456789abcdef";
        putchar('x');
        for (uint32_t i = 0; i < x.length; ++i) {
            unsigned char v = (unsigned char)x.as.text[i];
            putchar(digits[v >> 4]);
            putchar(digits[v & 15]);
        }
    } else if (t.id == AUK_HUGEINT || (t.id == AUK_DECIMAL && t.precision > 18)) {
        fwrite(x.as.text, 1, x.length, stdout);
    } else if (t.id == AUK_DOUBLE || t.id == AUK_FLOAT) {
        printf("%.17g", x.as.real);
    } else {
        /* Decimals use the coefficient, temporal types use the Unix epoch. */
        printf("%" PRId64, x.as.i);
    }
}

static auk_status read_rows(auk_output *out) {
    const auk_schema *s = auk_output_schema(out);
    for (uint32_t i = 0; i < s->count; ++i) {
        auk_dtype t = s->fields[i].type;
        if (i)
            putchar('\t');
        if (t.id == AUK_SQLNULL)
            fputs("\"NULL\"", stdout);
        else if (t.id == AUK_TIMESTAMP_NS)
            fputs("timestamp_ns", stdout);
        else if (t.id == AUK_TIME)
            fputs("time", stdout);
        else if (t.id == AUK_SMALLINT)
            fputs("smallint", stdout);
        else if (t.id == AUK_INTEGER)
            fputs("integer", stdout);
        else if (t.id == AUK_FLOAT)
            fputs("float", stdout);
        else if (t.id == AUK_TIMESTAMP_TZ)
            fputs("timestamp with time zone", stdout);
        else if (t.id == AUK_HUGEINT)
            fputs("hugeint", stdout);
        else if (t.id == AUK_DECIMAL)
            printf("decimal(%u,%u)", (unsigned)t.precision, (unsigned)t.scale);
        else
            fputs(auk_type_name((auk_type)t.id), stdout);
    }
    putchar('\n');
    for (;;) {
        const auk_datum *row;
        auk_status rc = auk_output_next(out, &row);
        if (rc != AUK_OK || !row)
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
    auk_compile_options policy = {0};
    const char *checkpoint = NULL;
    const char *macros[8];
    int count = 0;
    int start = 3;
    while (start < argc && argv[start][0] == '-') {
        const char *option = argv[start++];
        if (!strcmp(option, "--duckdb"))
            policy.dialect = AUK_DUCKDB_2;
        else if (!strcmp(option, "--checkpoint") && start < argc && !checkpoint)
            checkpoint = argv[start++];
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
    auk_run_options opts = {0};
    if (!strcmp(argv[1], "full"))
        opts.no_prune = true;
    else if (!strcmp(argv[1], "spill")) {
        opts.spill = true;
        opts.max_bytes = 4096;
    } else if (strcmp(argv[1], "prune"))
        return 2;

    auk_catalog *catalog = NULL;
    auk_program *program = NULL;
    auk_output *out = NULL;
    auk_error error = {0};
    const char *phase = "fixture";
    auk_status rc = auk_catalog_create(&catalog);
    if (rc == AUK_OK && checkpoint)
        rc = auk_catalog_attach_duckdb(catalog, checkpoint, NULL, &error);
    for (int i = 0; rc == AUK_OK && i < count; ++i)
        rc = auk_catalog_macro(catalog, macros[i], &error);
    for (int i = start; rc == AUK_OK && i < argc; i += 3)
        rc = auk_catalog_file(catalog, argv[i], argv[i + 2], argv[i + 1], &error);
    if (rc == AUK_OK) {
        phase = "compile";
        rc = auk_compile_ex(catalog, argv[2], NULL, 0, &policy, &program, &error);
    }
    if (rc == AUK_OK) {
        phase = "execute";
        rc = auk_run(catalog, program, NULL, 0, &opts, &out, &error);
    }
    if (rc == AUK_OK) {
        phase = "fetch";
        rc = read_rows(out);
    }
    if (rc != AUK_OK)
        fprintf(stderr, "%s\t%s\t%zu\t%s: %s\n", phase, category(rc), error.offset,
                auk_catalog_error_class(rc), error.message ? error.message : auk_status_string(rc));
    auk_output_destroy(out);
    auk_program_destroy(program);
    auk_catalog_destroy(catalog);
    if (fflush(stdout) || ferror(stdout))
        return 2;
    return rc == AUK_OK ? 0 : 1;
}
