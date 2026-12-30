#include "commands.h"
#include "internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

void cli_diagnostic(auk_status rc, const char *path, const auk_error *error) {
    fprintf(stderr, "auk: %s", auk_status_string(rc));
    if (rc == AUK_SYNTAX || rc == AUK_BINDING) {
        fprintf(stderr, " at byte %zu", error->offset);
    } else if (path) {
        fprintf(stderr, " in %s", path);
        if (error->row) fprintf(stderr, " row %zu", error->row);
        if (error->field) fprintf(stderr, " field %zu", error->field);
    }
    if (error->message) fprintf(stderr, ": %s", error->message);
    fputc('\n', stderr);
}

bool cli_type(const char *name, auk_type *type) {
    for (int i = AUK_BIGINT; i <= AUK_TIMESTAMP; ++i) {
        if (!strcmp(name, auk_type_name((auk_type)i))) {
            *type = (auk_type)i;
            return true;
        }
    }
    if (!strcmp(name, "utf8")) {
        *type = AUK_TEXT;
        return true;
    }
    fputs("auk: expected bigint, double, boolean, text, date or timestamp\n", stderr);
    return false;
}

bool cli_print_value(int64_t slot, auk_type type) {
    if (type == AUK_TEXT) {
        const char *p = slot_text(slot);
        return cli_print_text(p, strlen(p));
    }
    if (type == AUK_DATE || type == AUK_TIMESTAMP) {
        char buf[40];
        return !auk_format_temporal(type, slot, buf, sizeof(buf)) && fputs(buf, stdout) >= 0;
    }
    if (type == AUK_BOOLEAN) return fputs(slot ? "true" : "false", stdout) >= 0;
    if (type == AUK_DOUBLE) return printf("%.17g", decode_double(slot)) >= 0;
    return printf("%" PRId64, slot) >= 0;
}

bool cli_format(const char *format) {
    return !format || !strcmp(format, "csv") || !strcmp(format, "parquet") || !strcmp(format, "auk");
}

static auk_status open_db(const char *path, bool writable, cli_source *source, auk_error *error) {
    auk_status rc = auk_db_open(path, writable, &source->db, error);
    if (rc != AUK_OK) return rc;
    rc = auk_db_snapshot(source->db, &source->snapshot);
    if (rc != AUK_OK) return rc;
    source->table = auk_snapshot_table(source->snapshot);
    auk_storage_info info = auk_snapshot_info(source->snapshot);
    if (info.recovered)
        fprintf(stderr, "auk: damaged commit in %s, recovered generation %" PRIu64 "\n", path, info.generation);
    if (info.tail_bytes)
        fprintf(stderr, "auk: ignoring %" PRIu64 " trailing bytes in %s\n", info.tail_bytes, path);
    return AUK_OK;
}

const char *cli_input_format(const char *path, const char *format) {
    if (format) return format;
    const char *suffix = strrchr(path, '.');
    if (suffix && cli_format(suffix + 1)) return suffix + 1;
    return "csv";
}

auk_status cli_load(const char *path, const char *format, auk_type type, cli_source *source, auk_error *error) {
    format = cli_input_format(path, format);
    if (!strcmp(format, "auk")) return open_db(path, false, source, error);
    auk_status rc;
    if (!strcmp(format, "parquet")) rc = auk_load_parquet(path, AUK_DEFAULT_BLOCK_ROWS, &source->input, error);
    else rc = auk_load_csv_typed(path, type, AUK_DEFAULT_BLOCK_ROWS, &source->input, error);
    if (rc == AUK_OK) source->table = auk_input_table(source->input);
    return rc;
}

void cli_release(cli_source *source) {
    auk_input_destroy(source->input);
    auk_disk_lookup_destroy(source->disk);
    auk_snapshot_release(source->snapshot);
    auk_db_close(source->db);
}

static bool print_info(const auk_snapshot *snapshot) {
    auk_storage_info info = auk_snapshot_info(snapshot);
    if (info.amount_type != AUK_BIGINT &&
        printf("format=2 amount_type=%s ", auk_type_name(info.amount_type)) < 0)
        return false;
    return printf("generation=%" PRIu64 " rows=%zu block_rows=%zu segments=%zu "
                  "tail_bytes=%" PRIu64 " recovered=%d\n",
                  info.generation, info.rows, info.block_rows, info.segments, info.tail_bytes,
                  (int)info.recovered) >= 0;
}

static bool export_csv(const auk_table *t) {
    if (puts("event_id,amount") < 0) return false;
    for (size_t b = 0; b < t->blocks; ++b) {
        auk_view v = view_block(t, b);
        for (size_t i = v.start; i < v.end; ++i) {
            if (valid_at(v.keys, i) && printf("%" PRId64, v.keys.values[i]) < 0) return false;
            if (putchar(',') == EOF) return false;
            if (valid_at(v.amounts, i) && !cli_print_value(v.amounts.values[i], t->amount_type)) return false;
            if (putchar('\n') == EOF) return false;
        }
    }
    return true;
}

static int usage(void) {
    fputs("Usage: auk create DB [--input FILE [--format csv|parquet|auk]]\n"
          "       auk append DB --input FILE [--format csv|parquet|auk]\n"
          "       auk info DB | export DB | compact DB --output NEW_DB\n",
          stderr);
    return 2;
}

int cli_storage(int argc, char **argv) {
    if (argc < 3) return usage();
    bool create = !strcmp(argv[1], "create"), append = !strcmp(argv[1], "append");
    bool compact = !strcmp(argv[1], "compact"), info = !strcmp(argv[1], "info");
    const char *type_name = NULL;
    const char *db = argv[2], *input = NULL, *format = NULL, *destination = NULL;
    for (int i = 3; i < argc; ++i) {
        if (i + 1 >= argc) return usage();
        if (!strcmp(argv[i], "--input") && !input && (create || append)) input = argv[++i];
        else if (!strcmp(argv[i], "--format") && !format && (create || append)) format = argv[++i];
        else if (!strcmp(argv[i], "--amount-type") && !type_name && (create || append)) type_name = argv[++i];
        else if (!strcmp(argv[i], "--output") && !destination && compact) destination = argv[++i];
        else return usage();
    }
    if ((append && !input) || (format && !input) || (compact && !destination) || !cli_format(format))
        return usage();

    cli_source batch = {0}, database = {0};
    auk_error error = {0};
    auk_status rc = AUK_OK;
    const char *path = db;
    auk_type type = AUK_BIGINT;
    if (type_name && !cli_type(type_name, &type)) return 2;
    if (!create) rc = open_db(db, append, &database, &error);
    if (rc == AUK_OK && append) {
        if (type_name && type != database.table->amount_type) rc = AUK_INCOMPATIBLE;
        type = database.table->amount_type;
    }
    if (rc == AUK_OK && input) {
        path = input;
        rc = cli_load(input, format, type, &batch, &error);
        if (rc == AUK_OK && create && !type_name) type = batch.table->amount_type;
    }
    if (rc == AUK_OK && create) {
        path = db;
        rc = auk_db_create_typed(db, batch.table, type, AUK_DEFAULT_BLOCK_ROWS, &database.db, &error);
    }
    if (rc == AUK_OK) path = db;
    bool written = true;
    if (rc == AUK_OK && append) rc = auk_db_append(database.db, batch.table, &error);
    else if (rc == AUK_OK && compact) {
        path = destination;
        rc = auk_db_compact(database.db, destination, &error);
    } else if (rc == AUK_OK && !create) {
        written = info ? print_info(database.snapshot) : export_csv(database.table);
    }
    cli_release(&database);
    cli_release(&batch);
    if (rc != AUK_OK) {
        cli_diagnostic(rc, path, &error);
        return 1;
    }
    if (!create && !append && !compact && (!written || fflush(stdout) || ferror(stdout))) {
        fputs("auk: cannot write output to stdout\n", stderr);
        return 1;
    }
    return 0;
}
