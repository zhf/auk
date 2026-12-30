/* Run the standalone upstream TEST_CASE bodies against either C library. */
#include <duckdb.h>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>

namespace {
using Test = void (*)();
struct Case {
    const char *name;
    Test call;
};
std::vector<Case> tests;
int failed;
struct Register {
    Register(const char *name, Test t) {
        tests.push_back({name, t});
    }
};
#define JOIN2(x, y) x##y
#define JOIN(x, y) JOIN2(x, y)
#define TEST_CASE(name, tag)                                                                            \
    static void JOIN(test_, __LINE__)();                                                                \
    static Register JOIN(reg_, __LINE__)(name, JOIN(test_, __LINE__));                                  \
    static void JOIN(test_, __LINE__)()
#define REQUIRE(expr)                                                                                   \
    do {                                                                                                \
        if (!(expr)) {                                                                                  \
            std::fprintf(stderr, "upstream check failed at line %d: %s\n", __LINE__, #expr);            \
            ++failed;                                                                                   \
            return;                                                                                     \
        }                                                                                               \
    } while (false)
#include "cases.inc"
#include "additional.inc"
using std::string;
#include "values.inc"
} // namespace

extern "C" int run_cases() {
    if (tests.size() != 12)
        return 1;
    for (const auto &test : tests) {
        test.call();
        if (failed) {
            std::fprintf(stderr, "Failed %s\n", test.name);
            return 1;
        }
    }
    std::puts("DuckDB upstream C API cases passed (12)");
    return 0;
}
#ifndef SHARED_CLIENT
int main() {
    return run_cases();
}
#endif
