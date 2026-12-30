#ifndef AUK_AGENT_HOOKS_H
#define AUK_AGENT_HOOKS_H
#ifdef AUK_AGENT
#include <stdio.h>
/* Only enabled in the optional agent build. A request uses the serial
 * file catalog. Ordinary calls on this thread have no active policy. */
enum { AG_POLL, AG_SCAN, AG_PROBE, AG_JOIN, AG_PAIR, AG_MATCH, AG_WORK };
bool ag_active(void);
auk_status ag_event(int kind, const void *stage);
auk_status ag_scratch(uint64_t bytes);
size_t ag_limit(size_t);
FILE *ag_file(const char *name);
#define AG_CHECK(kind, stage)                        \
    do {                                             \
        if (ag_active()) TRY(ag_event(kind, stage)); \
    } while (0)
#define AG_FILE(path) ag_file(path)
#define AG_LIMIT(n) ag_limit(n)
#else
#define AG_CHECK(kind, stage) ((void)0)
#define AG_FILE(path) fopen(path, "rb")
#define AG_LIMIT(n) (n)
#endif
#endif
