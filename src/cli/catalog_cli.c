#define _POSIX_C_SOURCE 200809L
#include "catalog.h"
#include "commands.h"
#include <inttypes.h>

typedef struct {
    char names[R_TABLES][AUK_NAME];
    const char *paths[R_TABLES], *schemas[R_TABLES];
    const char *macros[R_MACROS];
    int tables, macro_count;
    dtype types[R_PARAMS];
    cell values[R_PARAMS];
    int params;
    const char *sql, *plan, *output;
    bool stats, header, pack, compile;
    auk_run_options options;
    auk_compile_options sql_options;
    bool dialect_set, order_set;
} arguments;
static auk_status table_arg(arguments *a, const char *v, bool schema) {
    const char *eq = strchr(v, '=');
    if (!eq || eq == v || eq - v >= AUK_NAME || !eq[1]) return AUK_INVALID;
    int i = 0;
    size_t size = (size_t)(eq - v);
    for (; i < a->tables; i++)
        if (strlen(a->names[i]) == size && !strncasecmp(a->names[i], v, size)) break;
    if (i == R_TABLES) return AUK_RESOURCE_LIMIT;
    if (i == a->tables) {
        memcpy(a->names[i], v, size);
        a->tables++;
    }
    const char **dest = schema ? &a->schemas[i] : &a->paths[i];
    if (*dest) return AUK_INVALID;
    *dest = eq + 1;
    return AUK_OK;
}
static auk_status parse_args(int argc, char **argv, arguments *a) {
    if (argc < 2) return AUK_INVALID;
    a->pack = !strcmp(argv[1], "pack");
    a->compile = !strcmp(argv[1], "compile");
    if (!a->pack && !a->compile && strcmp(argv[1], "query") && strcmp(argv[1], "run")) return AUK_INVALID;
    for (int i = 2; i < argc; i++) {
        const char *k = argv[i];
        if (!strcmp(k, "--stats")) a->stats = true;
        else if (!strcmp(k, "--spill")) a->options.spill = true;
        else if (!strcmp(k, "--no-prune")) a->options.no_prune = true;
        else if (!strcmp(k, "--header")) a->header = true;
        else if (!strcmp(k, "--allow-constant-order")) a->sql_options.allow_non_integer_order = true;
        else if (!strcmp(k, "--null-on-division-by-zero")) a->sql_options.null_on_division_by_zero = true;
        else {
            if (++i >= argc) return AUK_INVALID;
            const char *v = argv[i];
            if (!strcmp(k, "--dialect") && !a->dialect_set) {
                a->dialect_set = true;
                if (!strcmp(v, "duckdb")) a->sql_options.dialect = AUK_DUCKDB_2;
                else if (strcmp(v, "native")) return AUK_INVALID;
            } else if (!strcmp(k, "--null-order") && !a->order_set) {
                a->order_set = true;
                if (!strcmp(v, "first")) a->sql_options.nulls_first = true;
                else if (strcmp(v, "last")) return AUK_INVALID;
            } else if (!strcmp(k, "--macro") && a->macro_count < R_MACROS) a->macros[a->macro_count++] = v;
            else if (!strcmp(k, "--table") || !strcmp(k, "--schema")) TRY(table_arg(a, v, !strcmp(k, "--schema")));
            else if (!strcmp(k, "--sql") && !a->sql) a->sql = v;
            else if (!strcmp(k, "--plan") && !a->plan) a->plan = v;
            else if (!strcmp(k, "--output") && !a->output) a->output = v;
            else if (!strcmp(k, "--memory-limit")) {
                if (!cli_bytes(v, &a->options.max_bytes)) return AUK_INVALID;
            } else if (!strcmp(k, "--bind") || !strcmp(k, "--null") || !strcmp(k, "--param")) {
                if (a->params >= R_PARAMS) return AUK_RESOURCE_LIMIT;
                int j = a->params++;
                if (!strcmp(k, "--bind") && !a->compile) {
                    const char *sep = strchr(v, ':');
                    if (sep) {
                        char buf[64] = {0};
                        if (sep - v >= 64) return AUK_INVALID;
                        memcpy(buf, v, (size_t)(sep - v));
                        TRY(auk_dtype_parse(buf, &a->types[j]));
                        v = sep + 1;
                    }
                    TRY(auk_datum_parse(a->types[j], v, &a->values[j]));
                } else if (!strcmp(k, a->compile ? "--param" : "--null")) {
                    TRY(auk_dtype_parse(v, &a->types[j]));
                    a->values[j].is_null = 1;
                } else return AUK_INVALID;
            } else return AUK_INVALID;
        }
    }
    if (a->macro_count && !a->sql) return AUK_INVALID;
    if (!a->sql && (a->dialect_set || a->order_set || a->sql_options.allow_non_integer_order ||
                    a->sql_options.null_on_division_by_zero))
        return AUK_INVALID;
    if ((a->output != NULL) != (a->compile || a->pack)) return AUK_INVALID;
    if (a->pack) return a->tables == 1 && !a->params && !a->sql && !a->plan ? AUK_OK : AUK_INVALID;
    if ((a->plan != NULL) != (!strcmp(argv[1], "run")) || !!a->sql == !!a->plan) return AUK_INVALID;
    return AUK_OK;
}
bool cli_print_text(const char *s, size_t n) {
    bool quote = !n || (n == 4 && !memcmp(s, "NULL", 4)) || memchr(s, '"', n) || memchr(s, ',', n) ||
                 memchr(s, '\n', n) || memchr(s, '\r', n);
    if (!quote) return fwrite(s, 1, n, stdout) == n;
    if (putchar('"') < 0) return false;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '"' && putchar('"') < 0) return false;
        if (putchar((unsigned char)s[i]) < 0) return false;
    }
    return putchar('"') >= 0;
}
static bool print_cell(dtype t, cell x) {
    if (x.is_null) return fputs("NULL", stdout) >= 0;
    if (t.id == AUK_TEXT) return cli_print_text(x.as.text, x.length);
    char buf[R_SCRATCH];
    if (t.id == AUK_TIMESTAMP_NS && x.as.i % 1000 == 0) {
        x.as.i /= 1000;
        t = KIND(AUK_TIMESTAMP);
    }
    if (t.id == AUK_DATE || (t.id == AUK_TIMESTAMP && auk_valid_time(AUK_TIMESTAMP, x.as.i)))
        return !auk_format_temporal((auk_type)t.id, x.as.i, buf, sizeof(buf)) && fputs(buf, stdout) >= 0;
    if (t.id == AUK_DECIMAL && !r_wide_decimal(t) && t.scale) {
        int64_t v = x.as.i < 0 ? -x.as.i : x.as.i, scale = r_power(t.scale);
        return printf("%s%" PRId64 ".%0*" PRId64, x.as.i < 0 ? "-" : "", v / scale, (int)t.scale, v % scale) >= 0;
    }
    cell text;
    return !r_cast(x, t, KIND(AUK_TEXT), &text, buf, true) &&
           fwrite(text.as.text, 1, text.length, stdout) == text.length;
}

static auk_status print_output(auk_output *o, bool header, bool stats) {
    const auk_schema *s = auk_output_schema(o);
    size_t rows = 0;
    for (;;) {
        const cell *row = NULL;
        if (!header) {
            TRY(auk_output_next(o, &row));
            if (!row) break;
            rows++;
        }
        for (unsigned j = 0; j < s->count; j++) {
            if (j && putchar(',') < 0) return AUK_IO;
            const auk_field *f = s->fields + j;
            if (!(header ? cli_print_text(f->name, strlen(f->name)) : print_cell(f->type, row[j]))) return AUK_IO;
        }
        if (putchar('\n') < 0) return AUK_IO;
        header = false;
    }
    if (fflush(stdout)) return AUK_IO;
    if (stats) {
        auk_run_stats m = auk_output_stats(o);
        fprintf(stderr,
                "rows=%zu scanned=%" PRIu64 " skipped=%" PRIu64 " peak_bytes=%zu spill_runs=%" PRIu64
                " spill_bytes=%" PRIu64 " join_bytes=%" PRIu64 "\n",
                rows, m.scanned, m.skipped, m.peak_bytes, m.runs, m.written, m.join_bytes);
    }
    return AUK_OK;
}
int r_cli(int argc, char **argv) {
    arguments a = {0};
    auk_error e = {0};
    auk_status rc = parse_args(argc, argv, &a);
#ifdef AUK_RUNTIME
    if (!a.plan) rc = AUK_INVALID;
#endif
    auk_catalog *catalog = NULL;
    auk_program *p = NULL;
    auk_output *o = NULL;
    if (!rc) rc = auk_catalog_create(&catalog);
#ifndef AUK_RUNTIME
    for (int i = 0; i < a.macro_count && !rc; ++i) rc = auk_catalog_macro(catalog, a.macros[i], &e);
#endif
    for (int i = 0; i < a.tables && !rc; i++) {
        rc = auk_catalog_file(catalog, a.names[i], a.paths[i], a.schemas[i], &e);
        auk_storage_info info;
        if (!rc && !auk_catalog_info(catalog, a.names[i], &info) && (info.recovered || info.tail_bytes))
            fprintf(stderr, "auk: %s using generation %" PRIu64 " recovered=%d tail_bytes=%" PRIu64 "\n",
                    a.names[i], info.generation, (int)info.recovered, info.tail_bytes);
    }
    if (!rc && a.pack) rc = auk_catalog_pack(catalog, a.names[0], a.output, &e);
    else if (!rc) {
        if (a.plan) rc = auk_program_load(catalog, a.plan, &p);
#ifndef AUK_RUNTIME
        else rc = auk_compile_ex(catalog, a.sql, a.types, a.params, &a.sql_options, &p, &e);
#endif
        if (!rc && a.compile) rc = auk_program_save(p, a.output);
        else if (!rc) {
            if ((unsigned)a.params != p->params) rc = AUK_ARGUMENT_COUNT;
            for (int i = 0; i < a.params && !rc; i++)
                if (!r_same(a.types[i], p->args[i])) rc = AUK_BINDING;
            if (!rc) rc = auk_run(catalog, p, a.values, a.params, &a.options, &o, &e);
            if (!rc) rc = print_output(o, a.header, a.stats);
        }
    }
    if (rc) {
        fprintf(stderr, "auk: %s", auk_catalog_error_class(rc));
        if (e.message) {
            fprintf(stderr, ": %s", e.message);
            if (rc == AUK_SYNTAX || rc == AUK_BINDING || rc == AUK_CATALOG_ERROR || e.offset)
                fprintf(stderr, " at byte %zu", e.offset);
        }
        if (!a.tables && a.sql &&
            (rc == AUK_ARGUMENT_COUNT || rc == AUK_CATALOG_ERROR ||
             (rc == AUK_BINDING && e.message && !strcmp(e.message, "unknown table"))))
            fputs(" (table queries require --table or --input)", stderr);
        if (e.row) fprintf(stderr, " at row %zu field %zu", e.row, e.field);
        fputc('\n', stderr);
    }
    auk_output_destroy(o);
    auk_program_destroy(p);
    auk_catalog_destroy(catalog);
    return rc ? 1 : 0;
}
#ifdef AUK_RUNTIME
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("Auk runtime " AUK_VERSION);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        puts("auk-runtime run --plan FILE [--table NAME=PATH] [--schema NAME=TYPES] [--bind "
             "TYPE:VALUE]");
        return 0;
    }
    return r_cli(argc, argv);
}
#endif
