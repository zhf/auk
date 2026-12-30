/* Keep the pre-exec footprint small. On Linux a process launched directly
 * from the Python fixture driver can inherit its resident high-water mark. */
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) exit(1);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    uint64_t start = now();
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        execv(argv[1], argv + 1);
        _exit(127);
    }
    struct rusage usage;
    int status;
    while (wait4(child, &status, 0, &usage) < 0) {
        if (errno != EINTR) return 1;
    }
    uint64_t elapsed = now() - start;
    if (!WIFEXITED(status) || WEXITSTATUS(status)) return 1;
    uint64_t bytes = (uint64_t)usage.ru_maxrss;
#ifdef __linux__
    bytes *= 1024;
#endif
    fprintf(stderr, "%" PRIu64 " %" PRIu64 "\n", bytes, elapsed);
    return 0;
}
