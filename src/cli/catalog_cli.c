#define _POSIX_C_SOURCE 200809L
#include "catalog.h"
#include "commands.h"
#include <inttypes.h>

typedef struct {
    char names[R_TABLES][TEAL_NAME];
    const char *paths[R_TABLES], *schemas[R_TABLES];
    const char *macros[R_MACROS];
    int tables, macro_count;
    dtype types[R_PARAMS];
    cell values[R_PARAMS];
    int params;
    const char *sql, *plan, *output;
    bool stats, header, pack, compile;
    teal_run_options options;
    teal_compile_options sql_options;
    bool dialect_set, order_set;
} arguments;
static teal_status table_arg(arguments *a, const char *v, bool schema) {
    const char *eq = strchr(v, '=');
    if (!eq || eq == v || eq - v >= TEAL_NAME || !eq[1]) return TEAL_INVALID;
    int i = 0;
    size_t size = (size_t)(eq - v);
    for (; i < a->tables; i++)
        if (strlen(a->names[i]) == size && !strncasecmp(a->names[i], v, size)) break;
    if (i == R_TABLES) return TEAL_RESOURCE_LIMIT;
    if (i == a->tables) {
        memcpy(a->names[i], v, size);
        a->tables++;
    }
    const char **dest = schema ? &a->schemas[i] : &a->paths[i];
    if (*dest) return TEAL_INVALID;
    *dest = eq + 1;
    return TEAL_OK;
}
static teal_status parse_args(int argc, char **argv, arguments *a) {
    if (argc < 2) return TEAL_INVALID;
    a->pack = !strcmp(argv[1], "pack");
    a->compile = !strcmp(argv[1], "compile");
    if (!a->pack && !a->compile && strcmp(argv[1], "query") && strcmp(argv[1], "run")) return TEAL_INVALID;
    for (int i = 2; i < argc; i++) {
        const char *k = argv[i];
        if (!strcmp(k, "--stats")) a->stats = true;
        else if (!strcmp(k, "--spill")) a->options.spill = true;
        else if (!strcmp(k, "--no-prune")) a->options.no_prune = true;
        else if (!strcmp(k, "--header")) a->header = true;
        else if (!strcmp(k, "--allow-constant-order")) a->sql_options.allow_non_integer_order = true;
        else if (!strcmp(k, "--null-on-division-by-zero")) a->sql_options.null_on_division_by_zero = true;
        else {
            if (++i >= argc) return TEAL_INVALID;
            const char *v = argv[i];
            if (!strcmp(k, "--dialect") && !a->dialect_set) {
                a->dialect_set = true;
                if (!strcmp(v, "duckdb")) a->sql_options.dialect = TEAL_DUCKDB_2;
                else if (strcmp(v, "native")) return TEAL_INVALID;
            } else if (!strcmp(k, "--null-order") && !a->order_set) {
                a->order_set = true;
                if (!strcmp(v, "first")) a->sql_options.nulls_first = true;
                else if (strcmp(v, "last")) return TEAL_INVALID;
            } else if (!strcmp(k, "--macro") && a->macro_count < R_MACROS) a->macros[a->macro_count++] = v;
            else if (!strcmp(k, "--table") || !strcmp(k, "--schema")) TRY(table_arg(a, v, !strcmp(k, "--schema")));
            else if (!strcmp(k, "--sql") && !a->sql) a->sql = v;
            else if (!strcmp(k, "--plan") && !a->plan) a->plan = v;
            else if (!strcmp(k, "--output") && !a->output) a->output = v;
            else if (!strcmp(k, "--memory-limit")) {
                if (!cli_bytes(v, &a->options.max_bytes)) return TEAL_INVALID;
            } else if (!strcmp(k, "--bind") || !strcmp(k, "--null") || !strcmp(k, "--param")) {
                if (a->params >= R_PARAMS) return TEAL_RESOURCE_LIMIT;
                int j = a->params++;
                if (!strcmp(k, "--bind") && !a->compile) {
                    const char *sep = strchr(v, ':');
                    if (sep) {
                        char buf[64] = {0};
                        if (sep - v >= 64) return TEAL_INVALID;
                        memcpy(buf, v, (size_t)(sep - v));
                        TRY(teal_dtype_parse(buf, &a->types[j]));
                        v = sep + 1;
                    }
                    TRY(teal_datum_parse(a->types[j], v, &a->values[j]));
                } else if (!strcmp(k, a->compile ? "--param" : "--null")) {
                    TRY(teal_dtype_parse(v, &a->types[j]));
                    a->values[j].is_null = 1;
                } else return TEAL_INVALID;
            } else return TEAL_INVALID;
        }
    }
    if (a->macro_count && !a->sql) return TEAL_INVALID;
    if (!a->sql && (a->dialect_set || a->order_set || a->sql_options.allow_non_integer_order ||
                    a->sql_options.null_on_division_by_zero))
        return TEAL_INVALID;
    if ((a->output != NULL) != (a->compile || a->pack)) return TEAL_INVALID;
    if (a->pack) return a->tables == 1 && !a->params && !a->sql && !a->plan ? TEAL_OK : TEAL_INVALID;
    if ((a->plan != NULL) != (!strcmp(argv[1], "run")) || !!a->sql == !!a->plan) return TEAL_INVALID;
    return TEAL_OK;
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
    if (t.id == TEAL_TEXT) return cli_print_text(x.as.text, x.length);
    char buf[R_SCRATCH];
    if (t.id == TEAL_TIMESTAMP_NS && x.as.i % 1000 == 0) {
        x.as.i /= 1000;
        t = KIND(TEAL_TIMESTAMP);
    }
    if (t.id == TEAL_DATE || (t.id == TEAL_TIMESTAMP && teal_valid_time(TEAL_TIMESTAMP, x.as.i)))
        return !teal_format_temporal((teal_type)t.id, x.as.i, buf, sizeof(buf)) && fputs(buf, stdout) >= 0;
    if (t.id == TEAL_DECIMAL && !r_wide_decimal(t) && t.scale) {
        int64_t v = x.as.i < 0 ? -x.as.i : x.as.i, scale = r_power(t.scale);
        return printf("%s%" PRId64 ".%0*" PRId64, x.as.i < 0 ? "-" : "", v / scale, (int)t.scale, v % scale) >= 0;
    }
    cell text;
    return !r_cast(x, t, KIND(TEAL_TEXT), &text, buf, true) &&
           fwrite(text.as.text, 1, text.length, stdout) == text.length;
}

static teal_status print_output(teal_output *o, bool header, bool stats) {
    const teal_schema *s = teal_output_schema(o);
    size_t rows = 0;
    for (;;) {
        const cell *row = NULL;
        if (!header) {
            TRY(teal_output_next(o, &row));
            if (!row) break;
            rows++;
        }
        for (unsigned j = 0; j < s->count; j++) {
            if (j && putchar(',') < 0) return TEAL_IO;
            const teal_field *f = s->fields + j;
            if (!(header ? cli_print_text(f->name, strlen(f->name)) : print_cell(f->type, row[j]))) return TEAL_IO;
        }
        if (putchar('\n') < 0) return TEAL_IO;
        header = false;
    }
    if (fflush(stdout)) return TEAL_IO;
    if (stats) {
        teal_run_stats m = teal_output_stats(o);
        fprintf(stderr,
                "rows=%zu scanned=%" PRIu64 " skipped=%" PRIu64 " peak_bytes=%zu spill_runs=%" PRIu64
                " spill_bytes=%" PRIu64 " join_bytes=%" PRIu64 "\n",
                rows, m.scanned, m.skipped, m.peak_bytes, m.runs, m.written, m.join_bytes);
    }
    return TEAL_OK;
}
int r_cli(int argc, char **argv) {
    arguments a = {0};
    teal_error e = {0};
    teal_status rc = parse_args(argc, argv, &a);
#ifdef TEAL_RUNTIME
    if (!a.plan) rc = TEAL_INVALID;
#endif
    teal_catalog *catalog = NULL;
    teal_program *p = NULL;
    teal_output *o = NULL;
    if (!rc) rc = teal_catalog_create(&catalog);
#ifndef TEAL_RUNTIME
    for (int i = 0; i < a.macro_count && !rc; ++i) rc = teal_catalog_macro(catalog, a.macros[i], &e);
#endif
    for (int i = 0; i < a.tables && !rc; i++) {
        rc = teal_catalog_file(catalog, a.names[i], a.paths[i], a.schemas[i], &e);
        teal_storage_info info;
        if (!rc && !teal_catalog_info(catalog, a.names[i], &info) && (info.recovered || info.tail_bytes))
            fprintf(stderr, "teal: %s using generation %" PRIu64 " recovered=%d tail_bytes=%" PRIu64 "\n",
                    a.names[i], info.generation, (int)info.recovered, info.tail_bytes);
    }
    if (!rc && a.pack) rc = teal_catalog_pack(catalog, a.names[0], a.output, &e);
    else if (!rc) {
        if (a.plan) rc = teal_program_load(catalog, a.plan, &p);
#ifndef TEAL_RUNTIME
        else rc = teal_compile_ex(catalog, a.sql, a.types, a.params, &a.sql_options, &p, &e);
#endif
        if (!rc && a.compile) rc = teal_program_save(p, a.output);
        else if (!rc) {
            if ((unsigned)a.params != p->params) rc = TEAL_ARGUMENT_COUNT;
            for (int i = 0; i < a.params && !rc; i++)
                if (!r_same(a.types[i], p->args[i])) rc = TEAL_BINDING;
            if (!rc) rc = teal_run(catalog, p, a.values, a.params, &a.options, &o, &e);
            if (!rc) rc = print_output(o, a.header, a.stats);
        }
    }
    if (rc) {
        fprintf(stderr, "teal: %s", teal_catalog_error_class(rc));
        if (e.message) {
            fprintf(stderr, ": %s", e.message);
            if (rc == TEAL_SYNTAX || rc == TEAL_BINDING || rc == TEAL_CATALOG_ERROR || e.offset)
                fprintf(stderr, " at byte %zu", e.offset);
        }
        if (!a.tables && a.sql &&
            (rc == TEAL_ARGUMENT_COUNT || rc == TEAL_CATALOG_ERROR ||
             (rc == TEAL_BINDING && e.message && !strcmp(e.message, "unknown table"))))
            fputs(" (table queries require --table or --input)", stderr);
        if (e.row) fprintf(stderr, " at row %zu field %zu", e.row, e.field);
        fputc('\n', stderr);
    }
    teal_output_destroy(o);
    teal_program_destroy(p);
    teal_catalog_destroy(catalog);
    return rc ? 1 : 0;
}
#ifdef TEAL_RUNTIME
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("Teal runtime " TEAL_VERSION);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        puts("teal-runtime run --plan FILE [--table NAME=PATH] [--schema NAME=TYPES] [--bind "
             "TYPE:VALUE]");
        return 0;
    }
    return r_cli(argc, argv);
}
#endif
