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
    auk_agent_session session = auk_agent_session_defaults();
    session.directory = getenv("AUK_AGENT_SESSION");
    session.export_root = getenv("AUK_AGENT_EXPORT_ROOT");
    size_t max = session.max_bytes, exports = session.export_bytes;
    if (!setting("AUK_AGENT_SESSION_BYTES", &max) || !setting("AUK_AGENT_EXPORT_BYTES", &exports)) return 2;
    session.max_bytes = max;
    session.export_bytes = exports;
    const char *schemas[16], *types[32];
    auk_agent_task task = {.types = types};
    auk_agent_request r = {.schemas = schemas,
                           .op = !strcmp(argv[1], "assert")    ? AUK_ASSERT
                                 : !strcmp(argv[1], "receipt") ? AUK_RECEIPT
                                 : !strcmp(argv[1], "verify")  ? AUK_VERIFY
                                 : !strcmp(argv[1], "table")   ? AUK_TABLE
                                 : !strcmp(argv[1], "forget")  ? AUK_FORGET
                                 : !strcmp(argv[1], "export")  ? AUK_EXPORT
                                 : !strcmp(argv[1], "inspect") ? AUK_INSPECT
                                 : !strcmp(argv[1], "sql")     ? AUK_SQL
                                 : !strcmp(argv[1], "policy")  ? AUK_POLICY
                                                               : AUK_AGENT_HELP};
    for (int i = r.op == AUK_AGENT_HELP ? 3 : 2; i < argc; i++) {
        const char *arg = argv[i];
        if (r.op == AUK_SQL && !strcmp(arg, "--keep-as") && !task.name && i + 1 < argc) task.name = argv[++i];
        else if ((r.op == AUK_EXPORT || r.op == AUK_RECEIPT || r.op == AUK_TABLE || r.op == AUK_FORGET) && i == 2)
            task.name = arg;
        else if ((r.op == AUK_EXPORT || r.op == AUK_RECEIPT) && !strcmp(arg, "--to") && i + 1 < argc &&
                 !task.destination)
            task.destination = argv[++i];
        else if (r.op == AUK_TABLE && !strcmp(arg, "--type") && i + 1 < argc && task.type_count < 32)
            types[task.type_count++] = argv[++i];
        else if (r.op == AUK_TABLE && !strcmp(arg, "--null-token") && i + 1 < argc && !task.null_token)
            task.null_token = argv[++i];
        else if (r.op == AUK_TABLE && !strcmp(arg, "--thousands") && i + 1 < argc && !task.thousands)
            task.thousands = argv[++i];
        else if (r.op == AUK_INSPECT && !strcmp(arg, "--offset") && i + 1 < argc &&
                 (!strcmp(argv[i + 1], "0") || cli_bytes(argv[i + 1], &r.offset)))
            i++;
        else if ((r.op == AUK_SQL || r.op == AUK_ASSERT || r.op == AUK_INSPECT) && !strcmp(arg, "--schema") &&
                 i + 1 < argc && r.schema_count < 16)
            schemas[r.schema_count++] = argv[++i];
        else if (r.op == AUK_VERIFY && !task.destination) task.destination = arg;
        else if (r.op == AUK_ASSERT && strcmp(arg, "--no-prune") && task.assertion_count < 32)
            types[task.assertion_count++] = arg;
        else if ((r.op == AUK_SQL || r.op == AUK_ASSERT) && !strcmp(arg, "--no-prune")) r.no_prune = true;
        else if (r.op == AUK_SQL && !strcmp(arg, "--plan")) r.plan = true;
        else if (r.op == AUK_SQL && !r.sql) r.sql = arg;
        else if (r.op == AUK_INSPECT && !r.file) r.file = arg;
        else {
            r.op = (auk_agent_op)99;
            break;
        }
    }
    char *result = NULL;
    task.request = r;
    auk_status rc = auk_agent_run_ex(&p, &session, &task, &result);
    if (!result) return 2;
    int written = puts(result);
    free(result);
    return rc || written < 0 ? 1 : 0;
}
