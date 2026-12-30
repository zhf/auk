#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <unistd.h>
/* The host retains ownership of the policy and a cancelled call must
 * release all engine state before the same thread makes another call. */
#include "auk_agent.h"
#include "auk_arrow.h"
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool stop(void *ctx) {
    int *n = ctx;
    return --*n == 0;
}
static void check(auk_agent_policy *policy, const char *sql, const char *expected, bool error) {
    auk_agent_request request = {.op = AUK_SQL, .sql = sql};
    char *json = NULL;
    auk_status rc = auk_agent_run(policy, &request, &json);
    if (!json || (rc != AUK_OK) != error || strlen(json) >= policy->output_bytes || !strstr(json, expected)) {
        fprintf(stderr, "%s expected %s, got %s\n", sql, expected, json ? json : "no response");
        exit(1);
    }
    free(json);
}
static bool replace_file(void *ctx) {
    int *calls = ctx;
    /* The callback runs before both file opens and at request start. */
    if (++*calls == 3 && rename("next.csv", "items.csv")) exit(1);
    return false;
}

static void input(const char *name, const char *content) {
    FILE *f = fopen(name, "wx");
    if (!f || fputs(content, f) < 0 || fclose(f)) exit(1);
}

static void kept(void) {
    if (mkdir("private", 0700)) exit(1);
    auk_agent_policy p = auk_agent_defaults();
    auk_agent_session session = auk_agent_session_defaults();
    session.directory = "private";
    auk_agent_task t = {.name = "items_copy", .request = {.op = AUK_SQL, .sql = "SELECT i FROM range(6) t(i)"}};
    char *json = NULL;
    int ticks = 2;
    p.cancelled = stop;
    p.context = &ticks;
    if (!auk_agent_run_ex(&p, &session, &t, &json) || !json || !strstr(json, "CANCELLED")) exit(1);
    free(json);
    p.cancelled = NULL;
    if (auk_agent_run_ex(&p, &session, &t, &json) || !strstr(json, "\"result\":\"items_copy\"")) exit(1);
    free(json);
    struct ArrowArrayStream stream = {0};
    if (auk_agent_stream(&p, &session, t.name, 2, &stream)) exit(1);
    t.request = (auk_agent_request){.op = AUK_FORGET};
    if (auk_agent_run_ex(&p, &session, &t, &json)) exit(1);
    free(json);
    /* Unlinking the name leaves an already-open reader intact. */
    struct ArrowArray a = {0};
    if (stream.get_next(&stream, &a) || a.length != 2) exit(1);
    stream.release(&stream);
    if (((const int64_t *)a.children[0]->buffers[1])[1] != 1) exit(1);
    a.release(&a);
    if (rmdir("private")) exit(1);
}
int main(void) {
    auk_agent_policy policy = auk_agent_defaults();
    int ticks = 17;
    policy.cancelled = stop;
    policy.context = &ticks;
    check(&policy, "SELECT COUNT(*) FROM range(200) a(i) JOIN range(200) b(j) ON i>=j", "CANCELLED", true);
    ticks = 12;
    policy.memory_bytes = 2048;
    policy.scratch_bytes = 10000000;
    check(&policy, "SELECT i FROM range(20000) t(i) ORDER BY i DESC", "CANCELLED", true);
    policy.cancelled = NULL;
    check(&policy, "SELECT 42", "\"rows\":[[\"42\"]]", false);
    check(&policy, "DELETE FROM items", "READ_ONLY", true);
    policy.work_units = 5;
    check(&policy, "SELECT COUNT(*) FROM range(50000)", "ROW_BUDGET", true);
    check(&policy, "SELECT 'hello'", "\"hello\"", false);
    policy = auk_agent_defaults();
    int calls = 0;
    char dir[] = "build-agent-test-XXXXXX";
    if (!mkdtemp(dir) || chdir(dir)) return 1;
    kept();
    input("items.csv", "id\n1\n");
    input("next.csv", "id\n2\n");
    policy.cancelled = replace_file;
    policy.context = &calls;
    check(&policy, "SELECT id FROM items", "SOURCE_CHANGED", true);
    policy.cancelled = NULL;
    check(&policy, "SELECT id FROM items", "\"rows\":[[\"2\"]]", false);
    if (unlink("items.csv") || chdir("..") || rmdir(dir)) return 1;
    puts("Agent host cancellation, budgets, source replacement and recovery passed");
    return 0;
}
