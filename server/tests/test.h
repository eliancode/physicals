// A small test harness. Each test file is one program: TEST(name) { ... } and TEST_MAIN at the end.
// Run one test with `./program name`. Exit code 1 when any check failed.
#pragma once
#include "base/base.h"
#include "base/json.h"
#include "base/os.h"
#include <stdio.h>

typedef struct TestCase {
    const char *name;
    void (*fn)(void);
    struct TestCase *next;
} TestCase;
// Weak, so that the program and its helper files (_*.c) share one of each: a CHECK in a helper counts like any other.
[[gnu::weak]] TestCase *test_first = nullptr;
[[gnu::weak]] TestCase **test_last = &test_first;
[[gnu::weak]] _Atomic int test_failures = 0;
[[gnu::weak]] _Atomic int test_checks = 0;
[[gnu::weak]] const char *test_context = ""; // set it in loops over goldens: it is printed with every failure

#define TEST(name_)                                                                                                    \
    static void test_##name_(void);                                                                                    \
    static TestCase case_##name_ = {#name_, test_##name_, nullptr};                                                    \
    [[gnu::constructor]] static void add_##name_(void) {                                                               \
        *test_last = &case_##name_;                                                                                    \
        test_last = &case_##name_.next;                                                                                \
    }                                                                                                                  \
    static void test_##name_(void)

#define FAILED(...)                                                                                                    \
    do {                                                                                                               \
        if (test_failures++ < 60) {                                                                                    \
            fprintf(stderr, "%s:%d: [%s] ", __FILE__, __LINE__, test_context);                                         \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fputc('\n', stderr);                                                                                       \
        }                                                                                                              \
    } while (0)
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(cond)) FAILED("not true: %s", #cond);                                                                    \
    } while (0)
#define REQUIRE(cond)                                                                                                  \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(cond)) {                                                                                                 \
            FAILED("not true: %s", #cond);                                                                             \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)
#define CHECK_INT(got, want)                                                                                           \
    do {                                                                                                               \
        long long g_ = (long long)(got), w_ = (long long)(want);                                                       \
        test_checks++;                                                                                                 \
        if (g_ != w_) FAILED("%s: got %lld, want %lld", #got, g_, w_);                                                 \
    } while (0)
#define CHECK_STR(got, want)                                                                                           \
    do {                                                                                                               \
        Str g_ = (got), w_ = (want);                                                                                   \
        test_checks++;                                                                                                 \
        if (!str_eq(g_, w_) || str_is_some(g_) != str_is_some(w_))                                                     \
            FAILED("%s:\n   got  %.*s\n   want %.*s", #got, (int)MIN(g_.len, 2000), g_.ptr ? g_.ptr : "(none)",        \
                   (int)MIN(w_.len, 2000), w_.ptr ? w_.ptr : "(none)");                                                \
    } while (0)

// The folder with the goldens: $GOLDEN, or tests/golden below the current folder.
static inline Str golden(Arena *a, const char *path) {
    Str root = env_get("GOLDEN");
    return path_join(a, str_is_some(root) ? root : S("tests/golden"), str_from(path));
}
static inline Str golden_read(Arena *a, const char *path) {
    Str out;
    Err err = {};
    if (!file_read(a, golden(a, path), SIZE_MAX, &out, &err)) die("golden: %.*s", STR_ARG(err.msg));
    return out;
}
// for (Str rest = golden_read(a, "x.jsonl"); golden_line(a, &rest, &v);) { ... }
static inline bool golden_line(Arena *a, Str *rest, Json *out) {
    Str line;
    Err err = {};
    do {
        if (!str_next_line(rest, &line)) return false;
    } while (line.len == 0);
    if (!json_parse(a, line, out, &err)) die("golden line: %.*s", STR_ARG(err.msg));
    return true;
}

static inline int test_run(int argc, char **argv) {
    int ran = 0;
    for (TestCase *t = test_first; t; t = t->next) {
        if (argc > 1 && strcmp(argv[1], t->name) != 0) continue;
        int before = test_failures;
        test_context = t->name;
        t->fn();
        ran++;
        printf("%s %s\n", test_failures == before ? "ok  " : "FAIL", t->name);
    }
    printf("%d tests, %d checks, %d failures\n", ran, test_checks, test_failures);
    return ran == 0 || test_failures ? 1 : 0;
}
#define TEST_MAIN                                                                                                      \
    int main(int argc, char **argv) { return test_run(argc, argv); }
