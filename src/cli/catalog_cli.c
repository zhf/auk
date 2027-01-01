#define _POSIX_C_SOURCE 200809L
#include "catalog.h"
#include "commands.h"
#include <inttypes.h>

typedef struct {
    bool inspect;
    char names[R_TABLES][AUK_NAME];
    const char *paths[R_TABLES], *schemas[R_TABLES];
    const char *macros[R_MACROS];
    int tables, macro_count;
    size_t workers;
    const char *database, *alias;
    char prefix[AUK_NAME];
    dtype types[R_PARAMS];
    cell values[R_PARAMS];
    int params, examples;
    char param_names[R_PARAMS][AUK_NAME];
    const char *supplied[R_PARAMS], *example[R_PARAMS], *expect;
    bool watch;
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
    if (argc == 3 && !strcmp(argv[1], "duckdb-info")) {
        a->inspect = true;
        a->database = argv[2];
        return AUK_OK;
    }
    a->pack = !strcmp(argv[1], "pack");
    a->compile = !strcmp(argv[1], "compile");
    if (!a->pack && !a->compile && strcmp(argv[1], "query") && strcmp(argv[1], "run")) return AUK_INVALID;
    for (int i = 2; i < argc; i++) {
        const char *k = argv[i];
        if (!strcmp(k, "--exit-code-if-rows") && !a->watch && !strcmp(argv[1], "run")) a->watch = true;
        else if (!strcmp(k, "--stats")) a->stats = true;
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
            else if (!strcmp(k, "--duckdb") && !a->database) a->database = v;
            else if (!strcmp(k, "--attach") && !a->database) {
                const char *eq = strchr(v, '=');
                if (!eq || eq == v || eq - v >= AUK_NAME || !eq[1]) return AUK_INVALID;
                memcpy(a->prefix, v, (size_t)(eq - v));
                a->alias = a->prefix;
                a->database = eq + 1;
            } else if (!strcmp(k, "--workers") && !a->workers) {
                if (!cli_bytes(v, &a->workers) || a->workers > R_WORKERS) return AUK_INVALID;
            } else if (!strcmp(k, "--sql") && !a->sql) a->sql = v;
            else if (!strcmp(k, "--plan") && !a->plan) a->plan = v;
            else if (!strcmp(k, "--output") && !a->output) a->output = v;
            else if (!strcmp(k, "--expect") && !a->expect && (a->compile || !strcmp(argv[1], "run")))
                a->expect = v;
            else if (!strcmp(k, "--example") && a->compile && a->examples < R_PARAMS)
                a->example[a->examples++] = v;
            else if (!strcmp(k, "--memory-limit")) {
                if (!cli_bytes(v, &a->options.max_bytes)) return AUK_INVALID;
            } else if (!strcmp(k, "--bind") || !strcmp(k, "--null") || !strcmp(k, "--param")) {
                if (a->params >= R_PARAMS) return AUK_RESOURCE_LIMIT;
                int j = a->params++;
                if (!strcmp(k, "--bind") && !a->compile) {
                    const char *sep = strchr(v, ':');
                    const char *eq = strchr(v, '=');
                    if (a->plan && eq && (!sep || eq < sep)) {
                        a->supplied[j] = v;
                        continue;
                    }
                    if (sep) {
                        char buf[64] = {0};
                        if (sep - v >= 64) return AUK_INVALID;
                        memcpy(buf, v, (size_t)(sep - v));
                        TRY(auk_dtype_parse(buf, &a->types[j]));
                        v = sep + 1;
                    }
                    TRY(auk_datum_parse(a->types[j], v, &a->values[j]));
                } else if (!strcmp(k, a->compile ? "--param" : "--null")) {
                    if (a->compile) {
                        const char *sep = strchr(v, ':');
                        if (sep) {
                            if (sep - v >= AUK_NAME) return AUK_INVALID;
                            memcpy(a->param_names[j], v, (size_t)(sep - v));
                            if (!r_param_name(a->param_names[j])) return AUK_INVALID;
                            for (int h = 0; h < j; h++)
                                if (!strcasecmp(a->param_names[j], a->param_names[h])) return AUK_INVALID;
                            v = sep + 1;
                        }
                        if (j && !!sep != !!a->param_names[0][0]) return AUK_INVALID;
                    }
                    TRY(auk_dtype_parse(v, &a->types[j]));
                    a->values[j].is_null = 1;
                } else return AUK_INVALID;
            } else return AUK_INVALID;
        }
    }
    if ((a->examples && !a->expect) || (a->compile && a->expect && a->examples != a->params))
        return AUK_ARGUMENT_COUNT;
    if (a->macro_count && !a->sql) return AUK_INVALID;
    if (!a->sql && (a->dialect_set || a->order_set || a->sql_options.allow_non_integer_order ||
                    a->sql_options.null_on_division_by_zero))
        return AUK_INVALID;
    if ((a->output != NULL) != (a->compile || a->pack)) return AUK_INVALID;
    if (a->pack) return a->tables == 1 && !a->params && !a->sql && !a->plan ? AUK_OK : AUK_INVALID;
    if ((a->plan != NULL) != (!strcmp(argv[1], "run")) || !!a->sql == !!a->plan) return AUK_INVALID;
    return AUK_OK;
}
/* Names identify the original positional slots. Values are parsed
 * only after the checked plan has supplied their declared types. */
static auk_status bind_values(arguments *a, const auk_program *p) {
    if ((unsigned)a->params != p->params) return AUK_ARGUMENT_COUNT;
    bool named = p->params && p->param_names[0][0];
    bool used[R_PARAMS] = {0};
    for (int j = 0; j < a->params; j++) {
        const char *v = a->compile ? a->example[j] : a->supplied[j];
        if (!v) {
            if (named || !r_same(a->types[j], p->args[j])) return AUK_BINDING;
            continue;
        }
        unsigned slot = (unsigned)j;
        if (named) {
            const char *eq = strchr(v, '=');
            if (!eq) return AUK_ARGUMENT_COUNT;
            for (slot = 0; slot < p->params; slot++) {
                const char *name = p->param_names[slot];
                if (strlen(name) == (size_t)(eq - v) && !strncasecmp(name, v, (size_t)(eq - v))) break;
            }
            if (slot == p->params || used[slot]) return AUK_BINDING;
            v = eq + 1;
        } else if (!a->compile) return AUK_BINDING;
        used[slot] = true;
        TRY(auk_datum_parse(p->args[slot], v, &a->values[slot]));
    }
    return AUK_OK;
}

/* Compare an example as the normal CSV writer emits it. No additional
 * result buffer or plan file is needed while the check is pending. */
static bool emit(FILE *expected, const char *s, size_t n) {
    if (!expected) return fwrite(s, 1, n, stdout) == n;
    for (size_t i = 0; i < n; i++)
        if (fgetc(expected) != (unsigned char)s[i]) return false;
    return true;
}
static bool csv_text(FILE *f, const char *s, size_t n) {
    bool quote = !n || (n == 4 && !memcmp(s, "NULL", 4)) || memchr(s, '"', n) || memchr(s, ',', n) ||
                 memchr(s, '\n', n) || memchr(s, '\r', n);
    if (!quote) return emit(f, s, n);
    if (!emit(f, "\"", 1)) return false;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '"' && !emit(f, "\"", 1)) return false;
        if (!emit(f, s + i, 1)) return false;
    }
    return emit(f, "\"", 1);
}
bool cli_print_text(const char *s, size_t n) { return csv_text(NULL, s, n); }

static auk_status describe_tables(const auk_catalog *catalog) {
    if (puts("table_name,column_name,column_type") < 0) return AUK_IO;
    for (int i = 0; i < catalog->n; i++) {
        const relation *table = &catalog->entries[i].spec;
        for (unsigned j = 0; j < table->schema.count; ++j) {
            const auk_field *col = table->schema.fields + j;
            char decimal[32];
            const char *type = r_type_name(col->type, decimal);
            if (!cli_print_text(table->name, strlen(table->name)) || putchar(',') == EOF ||
                !cli_print_text(col->name, strlen(col->name)) || putchar(',') == EOF ||
                !cli_print_text(type, strlen(type)) || putchar('\n') == EOF)
                return AUK_IO;
        }
    }
    return fflush(stdout) ? AUK_IO : AUK_OK;
}

static bool print_cell(FILE *f, dtype t, cell x) {
    if (x.is_null) return emit(f, "NULL", 4);
    if (t.id == AUK_TEXT) return csv_text(f, x.as.text, x.length);
    char buf[R_SCRATCH];
    if (t.id == AUK_TIMESTAMP_NS && x.as.i % 1000 == 0) {
        x.as.i /= 1000;
        t = KIND(AUK_TIMESTAMP);
    }
    if (t.id == AUK_DATE || (t.id == AUK_TIMESTAMP && auk_valid_time(AUK_TIMESTAMP, x.as.i)))
        return !auk_format_temporal((auk_type)t.id, x.as.i, buf, sizeof(buf)) && emit(f, buf, strlen(buf));
    cell text;
    return !r_cast(x, t, KIND(AUK_TEXT), &text, buf, true) && emit(f, text.as.text, text.length);
}

static auk_status print_output(auk_output *o, bool header, bool stats, FILE *expected, size_t *count) {
    const auk_schema *s = auk_output_schema(o);
    for (;;) {
        const cell *row = NULL;
        if (!header) {
            TRY(auk_output_next(o, &row));
            if (!row) break;
            ++*count;
        }
        for (unsigned j = 0; j < s->count; j++) {
            if (j && !emit(expected, ",", 1)) return AUK_IO;
            const auk_field *f = s->fields + j;
            if (!(header ? csv_text(expected, f->name, strlen(f->name)) : print_cell(expected, f->type, row[j])))
                return AUK_IO;
        }
        if (!emit(expected, "\n", 1)) return AUK_IO;
        header = false;
    }
    if (expected && (fgetc(expected) != EOF || ferror(expected))) return AUK_IO;
    if (!expected && fflush(stdout)) return AUK_IO;
    size_t rows = *count;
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
    size_t rows = 0;
    if (!rc) rc = auk_catalog_create(&catalog);
#ifndef AUK_RUNTIME
    char path[4096] = {0};
    if (!rc && a.sql && !a.database) {
        rc = r_attach_sql(a.sql, path, sizeof(path), a.prefix, &a.sql);
        if (rc) e.message = "expected ATTACH 'file.duckdb' AS name (READ_ONLY); SELECT ...";
        if (*path) {
            a.database = path;
            a.alias = a.prefix;
        }
    }
#endif
    if (!rc) catalog->workers = (unsigned)a.workers;
    if (!rc && a.database) rc = auk_catalog_attach_duckdb(catalog, a.database, a.alias, &e);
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
    if (!rc && a.inspect) rc = describe_tables(catalog);
    else if (!rc && a.pack) rc = auk_catalog_pack(catalog, a.names[0], a.output, &e);
    else if (!rc) {
        if (a.plan) rc = r_load_plan(catalog, a.plan, &p, &e.message);
#ifndef AUK_RUNTIME
        else rc = auk_compile_ex(catalog, a.sql, a.types, a.params, &a.sql_options, &p, &e);
#endif
        if (!rc && a.compile) memcpy(p->param_names, a.param_names, sizeof(a.param_names));
        if (!rc && (!a.compile || a.expect)) {
            rc = bind_values(&a, p);
            if (!rc) rc = auk_run(catalog, p, a.values, a.params, &a.options, &o, &e);
            if (!rc) {
                FILE *expected = a.expect ? fopen(a.expect, "rb") : NULL;
                if (a.expect && !expected) {
                    rc = AUK_IO;
                    e.message = "cannot open expected CSV";
                } else rc = print_output(o, a.header, a.stats, expected, &rows);
                if (expected) {
                    if (fclose(expected)) rc = AUK_IO;
                    if (rc == AUK_IO)
                        e.message = r_detail("EXAMPLE_MISMATCH expected CSV differs near result row %zu", rows);
                }
            }
        }
        if (!rc && a.compile) {
            rc = auk_program_save(p, a.output);
            if (!rc && a.expect) fprintf(stderr, "example matched %zu rows\n", rows);
        }
    }
    if (rc) {
        fprintf(stderr, "auk: %s", auk_catalog_error_class(rc));
        if (e.message) {
            fprintf(stderr, ": %s", e.message);
            if (rc == AUK_SYNTAX || rc == AUK_BINDING || rc == AUK_CATALOG_ERROR || e.offset)
                fprintf(stderr, " at byte %zu", e.offset);
        }
        if (!a.tables && !a.database && a.sql &&
            (rc == AUK_ARGUMENT_COUNT || rc == AUK_CATALOG_ERROR ||
             (rc == AUK_BINDING && e.message && !strcmp(e.message, "unknown table"))))
            fputs(" (table queries require --table or --input)", stderr);
        if (e.row) fprintf(stderr, " at row %zu field %zu", e.row, e.field);
        fputc('\n', stderr);
    }
    auk_output_destroy(o);
    auk_program_destroy(p);
    auk_catalog_destroy(catalog);
    return rc ? 1 : a.watch && rows ? 3 : 0;
}
#ifdef AUK_RUNTIME
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("Auk runtime " AUK_VERSION);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        puts("auk-runtime run --plan FILE [--table NAME=PATH] [--schema NAME=TYPES] [--bind "
             "TYPE:VALUE or NAME=VALUE] [--expect CSV] [--exit-code-if-rows]");
        return 0;
    }
    return r_cli(argc, argv);
}
#endif
