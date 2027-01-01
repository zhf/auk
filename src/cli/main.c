#include "commands.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int demo(bool prune) {
    const int64_t id[] = {1, 2, 3, 4, 5, 6, 7, 8};
    const int64_t amount[] = {50, 12, 100, -7, 9, 24, 120, 7};
    const uint8_t valid[] = {0xef}; /* Row with event_id 5 has a NULL amount. */
    auk_table *table = NULL;
    auk_range_plan plan;
    auk_result result;
    auk_status rc = auk_table_create((auk_column){id, NULL}, (auk_column){amount, valid}, 8, 2, &table);
    if (rc == AUK_OK) rc = auk_prepare_range(table, AUK_SUM_AMOUNT, &plan);
    if (rc == AUK_OK) rc = auk_execute_range(&plan, 3, 7, prune, &result);
    auk_table_destroy(table);
    if (rc != AUK_OK) {
        fprintf(stderr, "auk: %s\n", auk_status_string(rc));
        return 1;
    }
    printf("Auk  |  range demo  |  3 <= event_id < 7\n");
    if (result.is_null) puts("sum=NULL");
    else printf("sum=%" PRId64 "\n", result.value);
    printf("rows_matched=%zu rows_scanned=%zu blocks_skipped=%zu blocks_total=%zu\n", result.rows_matched,
           result.rows_scanned, result.blocks_skipped, result.blocks_total);
    return 0;
}

typedef struct {
    const char *path, *lookup, *sql, *dialect, *format, *amount_type, *lookup_type;
    int64_t bindings[3];
    size_t count, budget;
    bool spill, stats, explicit_budget, prune, pushdown;
} query_args;

static bool invalid_option(const char *flag) {
    fprintf(stderr, "auk: unknown, repeated or incomplete option '%s'\n", flag);
    return false;
}

static bool parse_args(int argc, char **argv, int first, query_args *args) {
    for (int i = first; i < argc; ++i) {
        const char *flag = argv[i];
        if (!strcmp(flag, "--spill") && !args->spill) args->spill = true;
        else if (!strcmp(flag, "--stats") && !args->stats) args->stats = true;
        else if (!strcmp(flag, "--no-prune") && args->prune) args->prune = false;
        else if (!strcmp(flag, "--parquet-pushdown") && !args->pushdown) args->pushdown = true;
        else {
            if (++i >= argc) return invalid_option(flag);
            const char *value = argv[i];
            if (!strcmp(flag, "--input") && !args->path) args->path = value;
            else if (!strcmp(flag, "--lookup") && !args->lookup) args->lookup = value;
            else if (!strcmp(flag, "--lookup-type") && !args->lookup_type) args->lookup_type = value;
            else if (!strcmp(flag, "--amount-type") && !args->amount_type) args->amount_type = value;
            else if (!strcmp(flag, "--dialect") && !args->dialect) args->dialect = value;
            else if (!strcmp(flag, "--format") && !args->format) args->format = value;
            else if (!strcmp(flag, "--sql") && !args->sql) args->sql = value;
            else if (!strcmp(flag, "--memory-limit") && !args->explicit_budget) {
                if (!cli_bytes(value, &args->budget)) {
                    fputs("auk: --memory-limit requires a positive number of bytes\n", stderr);
                    return false;
                }
                args->explicit_budget = true;
            } else if (!strcmp(flag, "--bind")) {
                if (args->count == 3) {
                    fprintf(stderr, "auk: %s\n", auk_status_string(AUK_ARGUMENT_COUNT));
                    return false;
                }
                if (!auk_parse_i64(value, strlen(value), &args->bindings[args->count])) {
                    fprintf(stderr, "auk: --bind %zu requires a signed 64-bit integer\n", args->count + 1);
                    return false;
                }
                ++args->count;
            } else return invalid_option(flag);
        }
    }
    if (!args->path || !args->sql) {
        fputs("auk: query requires --input FILE and --sql SQL\n", stderr);
        return false;
    }
    return true;
}

static bool write_rows(const auk_rows *result) {
    for (size_t i = 0; i < result->row_count; ++i) {
        const auk_row *row = &result->rows[i];
        for (size_t j = 0; j < result->column_count; ++j) {
            if (j && putchar(',') == EOF) return false;
            if (row->nulls & (1u << j)) {
                if (fputs("NULL", stdout) < 0) return false;
            } else if (!cli_print_value(row->values[j], result->types[j])) return false;
        }
        if (putchar('\n') == EOF) return false;
    }
    return fflush(stdout) == 0 && !ferror(stdout);
}

static int query(int argc, char **argv, const char *profile) {
    query_args args = {.prune = true, .budget = AUK_DEFAULT_QUERY_BYTES, .dialect = profile};
    if (!parse_args(argc, argv, profile ? 4 : 2, &args)) return 2;
    auk_dialect dialect = AUK_NATIVE;
    if (args.dialect) {
        if (strcmp(args.dialect, "duckdb") == 0) dialect = AUK_DUCKDB_2;
        else if (strcmp(args.dialect, "postgres") == 0) dialect = AUK_POSTGRES_18;
        else if (strcmp(args.dialect, "native") != 0) {
            fputs("auk: --dialect expects native, duckdb or postgres\n", stderr);
            return 2;
        }
    }
    if (!cli_format(args.format)) {
        fputs("auk: --format expects csv, parquet or auk\n", stderr);
        return 2;
    }
    cli_source input = {0}, lookup = {0};
    auk_statement *statement = NULL;
    auk_error error;
    auk_rows result = {0};
    auk_cursor *cursor = NULL;
    const char *path = args.path;
    const char *format = cli_input_format(args.path, args.format);
    bool native = !strcmp(format, "auk");
    auk_type type = AUK_BIGINT;
    if (args.amount_type) {
        if (!cli_type(args.amount_type, &type)) return 2;
        if (strcmp(format, "csv")) {
            fputs("auk: --amount-type requires a CSV input\n", stderr);
            return 2;
        }
    }
    if (args.pushdown && (args.lookup || strcmp(format, "parquet"))) {
        fputs("auk: --parquet-pushdown requires one Parquet input\n", stderr);
        return 2;
    }
    auk_type right_type = AUK_BIGINT;
    const char *right_format = args.lookup ? cli_input_format(args.lookup, NULL) : NULL;
    if (args.lookup_type &&
        (!args.lookup || strcmp(right_format, "csv") || !cli_type(args.lookup_type, &right_type))) {
        fputs("auk: --lookup-type requires a CSV lookup and a supported type\n", stderr);
        return 2;
    }
    auk_status rc = AUK_OK;
    if (native) rc = cli_load(path, format, type, &input, &error);
    if (rc == AUK_OK && args.lookup) {
        path = args.lookup;
        if (input.db && !strcmp(args.path, args.lookup)) lookup.table = input.table;
        else if (args.spill && strcmp(right_format, "auk")) {
            auk_file_format fmt = !strcmp(right_format, "parquet") ? AUK_PARQUET : AUK_CSV;
            rc = auk_disk_lookup_open(path, fmt, right_type, &lookup.disk, &error);
            lookup.table = auk_disk_lookup_table(lookup.disk);
        } else rc = cli_load(path, NULL, right_type, &lookup, &error);
    }
    if (rc == AUK_OK) {
        path = args.path;
        if (native) {
            rc =
                auk_prepare_ex(input.table, lookup.table, dialect, args.sql, strlen(args.sql), &statement, &error);
            if (rc == AUK_OK && args.spill)
                rc = auk_execute_cursor(statement, args.bindings, args.count, args.prune, args.budget, &cursor);
            else if (rc == AUK_OK)
                rc = auk_execute_rows(statement, args.bindings, args.count, args.prune, args.budget, &result);
        } else {
            auk_file_options options = {.lookup = lookup.table,
                                        .max_bytes = args.budget,
                                        .dialect = dialect,
                                        .format = !strcmp(format, "parquet") ? AUK_PARQUET : AUK_CSV,
                                        .prune = args.prune,
                                        .parquet_pushdown = args.pushdown,
                                        .amount_type = type};
            if (args.spill)
                rc = auk_query_file_cursor(path, &options, args.sql, strlen(args.sql), args.bindings, args.count,
                                           &cursor, &error);
            else
                rc = auk_query_file(path, &options, args.sql, strlen(args.sql), args.bindings, args.count, &result,
                                    &error);
        }
    }
    auk_release(statement);
    cli_release(&lookup);
    cli_release(&input);
    if (rc != AUK_OK) {
        cli_diagnostic(rc, rc == AUK_SPILL_IO ? NULL : path, &error);
        return 1;
    }
    bool written = true;
    if (cursor) {
        auk_cursor_info info = auk_cursor_metadata(cursor);
        if (args.stats)
            fprintf(stderr, "rows=%zu spill_runs=%zu spill_bytes=%" PRIu64 " join_bytes=%" PRIu64 "\n",
                    info.row_count, info.spill_runs, info.spill_bytes, info.join_bytes);
        auk_row buffer[128];
        auk_rows batch = {.rows = buffer, .column_count = info.column_count};
        memcpy(batch.types, info.types, sizeof(batch.types));
        while (written && (rc = auk_cursor_read(cursor, buffer, 128, &batch.row_count)) == AUK_OK &&
               batch.row_count)
            written = write_rows(&batch);
        auk_cursor_close(cursor);
        if (rc != AUK_OK) {
            fputs("auk: cannot read temporary result\n", stderr);
            return 1;
        }
    } else {
        if (args.stats) fprintf(stderr, "rows=%zu spill_runs=0 spill_bytes=0\n", result.row_count);
        written = write_rows(&result);
        auk_rows_destroy(&result);
    }
    if (!written) {
        fputs("auk: cannot write query result to stdout\n", stderr);
        return 1;
    }
    return 0;
}

int r_cli(int argc, char **argv);

int main(int argc, char **argv) {
#ifdef AUK_AGENT
    int agent_cli(int, char **);
    if (argc >= 2 && (!strcmp(argv[1], "assert") || !strcmp(argv[1], "receipt") || !strcmp(argv[1], "verify") ||
                      !strcmp(argv[1], "table") || !strcmp(argv[1], "forget") ||
                      (!strcmp(argv[1], "export") &&
                       (getenv("AUK_AGENT_SESSION") || getenv("AUK_AGENT_ROOT") ||
                        getenv("AUK_AGENT_EXPORT_ROOT") || (argc > 3 && !strcmp(argv[3], "--to")))) ||
                      !strcmp(argv[1], "inspect") || !strcmp(argv[1], "sql") || !strcmp(argv[1], "policy") ||
                      (!strcmp(argv[1], "help") && argc >= 3 && !strcmp(argv[2], "--agent"))))
        return agent_cli(argc, argv);
#endif
    if (argc >= 2 && (!strcmp(argv[1], "pack") || !strcmp(argv[1], "run") || !strcmp(argv[1], "compile") ||
                      !strcmp(argv[1], "duckdb-info")))
        return r_cli(argc, argv);
    int qpos = argc >= 4 && !strcmp(argv[1], "--dialect") ? 3 : 1;
    if (argc > qpos && !strcmp(argv[qpos], "query")) {
        bool input = false, catalog = false;
        for (int i = qpos + 1; i < argc; i++) {
            if (!strcmp(argv[i], "--table")) catalog = true;
            if (!strcmp(argv[i], "--input")) input = true;
        }
        if (catalog || !input) {
            if (qpos == 3) {
                char *flag = argv[1], *dialect = argv[2];
                argv[1] = argv[3];
                argv[2] = flag;
                argv[3] = dialect;
            }
            return r_cli(argc, argv);
        }
    }
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        puts("Auk " AUK_VERSION);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "demo") == 0) return demo(true);
    if (argc == 3 && strcmp(argv[1], "demo") == 0 && strcmp(argv[2], "--no-prune") == 0) return demo(false);
    if (argc >= 2 && (!strcmp(argv[1], "create") || !strcmp(argv[1], "append") || !strcmp(argv[1], "compact") ||
                      !strcmp(argv[1], "info") || !strcmp(argv[1], "export")))
        return cli_storage(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "query") == 0) return query(argc, argv, NULL);
    if (argc >= 4 && !strcmp(argv[1], "--dialect") && !strcmp(argv[3], "query")) return query(argc, argv, argv[2]);
    bool help = argc == 2 && strcmp(argv[1], "--help") == 0;
    if (help) puts("Auk " AUK_VERSION "  " AUK_HOMEPAGE "\nAgent interface: auk help --agent");
    fputs(
        "Usage: auk query --input FILE --sql SQL [--bind INTEGER ...] [--no-prune]\n"
        "       [--lookup FILE] [--format csv|parquet|auk] [--dialect native|duckdb|postgres]\n"
        "       [--amount-type bigint|double|boolean|text|date|timestamp] [--lookup-type TYPE]\n"
        "       [--memory-limit BYTES] [--spill] [--stats]\n"
        "       auk query [--table NAME=PATH] [--schema NAME=TYPES] --sql SQL [--bind TYPE:VALUE] [--header]\n"
        "       auk duckdb-info FILE\n"
        "       auk query [--duckdb FILE | --attach ALIAS=FILE] --sql SQL [--workers N] [--header]\n"
        "       [--dialect native|duckdb] [--null-order first|last] [--null-on-division-by-zero] "
        "[--allow-constant-order]\n"
        "       auk pack --table NAME=PATH [--schema NAME=TYPES] --output FILE.aukpack\n"
        "       auk compile [--table NAME=PATH] --sql SQL [--param NAME:TYPE] --output PLAN [--example NAME=VALUE "
        "--expect CSV]\n"
        "       auk run [--table NAME=PATH] --plan PLAN [--bind TYPE:VALUE or NAME=VALUE] [--exit-code-if-rows]\n"
        "       auk create DB [--input FILE] [--amount-type TYPE] | append DB --input FILE\n"
        "       auk info DB | export DB | compact DB --output NEW_DB\n"
        "       auk demo [--no-prune] | --version | --help\n"
        "CSV and Parquet queries stream the primary input. Use --input - for CSV stdin.\n"
        "CSV requires event_id,amount. IDs and default amounts are BIGINT. Empty fields are NULL.\n"
        "--spill uses a disk index for CSV and Parquet lookups and spills groups, top-K and output.\n"
        "--stats prints row count, spill runs, bytes written and disk lookup size to stderr.\n"
        "Files ending in .auk open a committed database snapshot.\n"
        "Files ending in .parquet use flat INT64 event_id and amount columns.\n"
        "For a single Parquet range query, --parquet-pushdown skips unused amount chunks.\n"
        "SQL: SELECT COUNT(*) FROM events WHERE event_id >= ? AND event_id < ?\n"
        "SELECT MIN(amount), MAX(amount), COUNT(amount), CAST(SUM(amount) AS BIGINT) FROM events\n"
        "SELECT event_id, COALESCE(amount,0)*1.5, amount>0 FROM events WHERE amount IS NOT NULL\n"
        "SELECT event_id % 32, COUNT(*) FROM events GROUP BY event_id % 32\n"
        "SELECT event_id, amount FROM events ORDER BY amount DESC, event_id LIMIT 10\n"
        "SELECT e.event_id, l.amount FROM events e LEFT JOIN lookup l ON e.event_id=l.event_id\n"
        "The postgres profile uses $1, $2, ... for parameters.\n"
        "Groups and top-K also accept the range filter. Bind each ? in order.\n"
        "Output has comma-separated values, NULL for missing values and no header.\n",
        help ? stdout : stderr);
    return help ? 0 : 2;
}
