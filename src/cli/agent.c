#include "commands.h"
#include "auk_agent.h"
#include <stdio.h>
#include <stdlib.h>

static bool setting(const char *name, size_t *v) {
    const char *value = getenv(name);
    if (!value) return true;
    if (!strcmp(value, "0")) {
        *v = 0;
        return true;
    }
    return cli_bytes(value, v);
}

int agent_cli(int argc, char **argv) {
    auk_agent_policy p = auk_agent_defaults();
    if (getenv("AUK_AGENT_ROOT")) p.root = getenv("AUK_AGENT_ROOT");
    size_t time = p.time_ms, work = p.work_units, scratch = 0;
    if (!setting("AUK_AGENT_MEMORY", &p.memory_bytes) || !setting("AUK_AGENT_OUTPUT", &p.output_bytes) ||
        !setting("AUK_AGENT_CELL", &p.cell_bytes) || !setting("AUK_AGENT_ROWS", &p.preview_rows) ||
        !setting("AUK_AGENT_TIME_MS", &time) || !setting("AUK_AGENT_WORK", &work) ||
        !setting("AUK_AGENT_SCRATCH", &scratch))
        return 2;
    p.work_units = work;
    p.time_ms = time;
    p.scratch_bytes = scratch;
    const char *schemas[16];
    auk_agent_request r = {.schemas = schemas,
                            .op = !strcmp(argv[1], "inspect")  ? AUK_INSPECT
                                  : !strcmp(argv[1], "sql")    ? AUK_SQL
                                  : !strcmp(argv[1], "policy") ? AUK_POLICY
                                                               : AUK_AGENT_HELP};
    for (int i = r.op == AUK_AGENT_HELP ? 3 : 2; i < argc; i++) {
        const char *arg = argv[i];
        if (r.op == AUK_INSPECT && !strcmp(arg, "--offset") && i + 1 < argc &&
            (!strcmp(argv[i + 1], "0") || cli_bytes(argv[i + 1], &r.offset)))
            i++;
        else if ((r.op == AUK_SQL || r.op == AUK_INSPECT) && !strcmp(arg, "--schema") && i + 1 < argc &&
                 r.schema_count < 16)
            schemas[r.schema_count++] = argv[++i];
        else if (r.op == AUK_SQL && !strcmp(arg, "--no-prune")) r.no_prune = true;
        else if (r.op == AUK_SQL && !strcmp(arg, "--plan")) r.plan = true;
        else if (r.op == AUK_SQL && !r.sql) r.sql = arg;
        else if (r.op == AUK_INSPECT && !r.file) r.file = arg;
        else {
            r.op = (auk_agent_op)99;
            break;
        }
    }
    char *result = NULL;
    auk_status rc = auk_agent_run(&p, &r, &result);
    if (!result) return 2;
    int written = puts(result);
    free(result);
    return rc || written < 0 ? 1 : 0;
}
