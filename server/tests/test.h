// A small test harness. Each test file is one program: TEST(name) { ... } and TEST_MAIN at the end.
// Run one test with `./program name`. Exit code 1 when any check failed.
#pragma once
#include "base/base.h"
#include "base/json.h"
#include "base/os.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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

#define CHECK_FAILED(...)                                                                                              \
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
        if (!(cond)) CHECK_FAILED("not true: %s", #cond);                                                              \
    } while (0)
#define REQUIRE(cond)                                                                                                  \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(cond)) {                                                                                                 \
            CHECK_FAILED("not true: %s", #cond);                                                                       \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)
#define CHECK_INT(got, want)                                                                                           \
    do {                                                                                                               \
        long long g_ = (long long)(got), w_ = (long long)(want);                                                       \
        test_checks++;                                                                                                 \
        if (g_ != w_) CHECK_FAILED("%s: got %lld, want %lld", #got, g_, w_);                                           \
    } while (0)
#define CHECK_STR(got, want)                                                                                           \
    do {                                                                                                               \
        Str g_ = (got), w_ = (want);                                                                                   \
        test_checks++;                                                                                                 \
        if (!str_eq(g_, w_) || str_is_some(g_) != str_is_some(w_))                                                     \
            CHECK_FAILED("%s:\n   got  %.*s\n   want %.*s", #got, (int)MIN(g_.len, 2000), g_.ptr ? g_.ptr : "(none)",  \
                         (int)MIN(w_.len, 2000), w_.ptr ? w_.ptr : "(none)");                                          \
    } while (0)

// Windows has no modes: every one is what it should be.
#ifdef _WIN32
#define CHECK_MODE(got, want) ((void)(got))
#define HOME_VAR "USERPROFILE" // where home_dir looks
// A file every computer has, that belongs to nothing of ours and that nobody can run.
#define OUTSIDE_FILE "C:/Windows/System32/drivers/etc/hosts"
#define OUTSIDE_FOLDER "C:/Windows"
#else
#define CHECK_MODE(got, want) CHECK_INT((got) & 07777, want)
#define HOME_VAR "HOME"
#define OUTSIDE_FILE "/etc/hosts"
#define OUTSIDE_FOLDER "/etc"
#endif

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

#if defined(__APPLE__) && __has_feature(address_sanitizer)
// The sanitizer looks for `atos` on PATH and complains on stderr without it. Some tests have another PATH.
[[gnu::weak]] const char *__asan_default_options(void) { return "external_symbolizer_path=/usr/bin/atos"; }
#endif

// A part of a test that needs a process of its own: this program, started again. (There is no fork on Windows.)
//   PROCESS(counts_up) { ... args->items[0] ...; return 0; }     the result is its exit code; a failed CHECK makes it 1
//   Proc p = process_start(a, "counts_up", (StrList){...}, FD_INHERIT);
typedef struct TestProcess {
    const char *name;
    int (*fn)(Arena *a, const StrList *args);
    struct TestProcess *next;
} TestProcess;
[[gnu::weak]] TestProcess *test_processes = nullptr;
#define PROCESS(name_)                                                                                                 \
    static int process_##name_(Arena *a, const StrList *args);                                                         \
    static TestProcess start_##name_ = {#name_, process_##name_, nullptr};                                             \
    [[gnu::constructor]] static void add_process_##name_(void) {                                                       \
        start_##name_.next = test_processes;                                                                           \
        test_processes = &start_##name_;                                                                               \
    }                                                                                                                  \
    static int process_##name_(Arena *a, const StrList *args)

// Only what is set after this is in the environment.
static inline void clear_env(void) {
    Arena *a = arena_new();
    StrMap *all = env_all(a);
    list_for(StrPair, pair, all) {
        // Without these Windows has no network and starts hardly any program.
        if (str_eq_nocase(pair->key, S("SystemRoot")) || str_eq_nocase(pair->key, S("SystemDrive"))) continue;
        unsetenv(str_c(a, pair->key));
    }
    arena_free(a);
}

static inline Proc process_start(Arena *a, const char *name, StrList args, int out) {
    ProcSpec spec = {.cwd = STR_NONE, .in = FD_NULL, .out = out, .err = out < 0 ? FD_INHERIT : out};
    list_push(a, &spec.argv, self_exe(a));
    list_push(a, &spec.argv, S("--process"));
    list_push(a, &spec.argv, str_from(name));
    list_for(Str, arg, &args) list_push(a, &spec.argv, *arg);
    fflush(stdout);
    Proc p;
    Err err = {};
    if (!proc_start(a, &spec, &p, &err)) die("cannot start %s: %.*s", name, STR_ARG(err.msg));
    return p;
}
// The exit code, 1000 + the signal that ended it, or -1 when it still runs after `ms` (-1: waits for ever).
static inline int process_end(Proc *p, int64_t ms) {
    if (!proc_wait(p, ms, nullptr)) return -1;
    int status = p->status;
    proc_close(p);
    return (status & 0x7f) ? 1000 + (status & 0x7f) : status >> 8 & 0xff;
}

// Programs that stand in for real ones: a file at `path` (EXE is added) that runs `command` with its own arguments
// after it. Windows starts only real programs, so there it is this one again, which finds the command in a file beside
// it.
static inline Str stand_in(Arena *a, Str path, StrList command) {
    Buf text = {};
    Err err = {};
    path = str_fmt(a, "%.*s" EXE, STR_ARG(path));
#ifdef _WIN32
    list_for(Str, word, &command) buf_fmt(&text, "%.*s\n", STR_ARG(*word));
    Str self;
    if (!file_read(a, self_exe(a), SIZE_MAX, &self, &err) || !make_dirs(a, path_dir(path), 0777, &err) ||
        !file_write(a, path, self, 0755, &err) ||
        !file_write(a, str_fmt(a, "%.*s.command", STR_ARG(path)), buf_take(&text, a), 0644, &err))
        die("stand-in: %.*s", STR_ARG(err.msg));
#else
    buf_str(&text, S("#!/bin/sh\nexec"));
    list_for(Str, word, &command) buf_fmt(&text, " '%.*s'", STR_ARG(*word));
    buf_str(&text, S(" \"$@\"\n"));
    if (!make_dirs(a, path_dir(path), 0777, &err) || !file_write(a, path, buf_take(&text, a), 0755, &err))
        die("stand-in: %.*s", STR_ARG(err.msg));
#endif
    return path;
}
static inline Str stand_in_process(Arena *a, Str path, const char *process) {
    StrList command = {};
    list_push(a, &command, self_exe(a));
    list_push(a, &command, S("--process"));
    list_push(a, &command, str_from(process));
    return stand_in(a, path, command);
}
static inline Str stand_in_python(Arena *a, Str path, Str script) {
    static Str python; // looked up once: tests change PATH
    static Arena *kept;
    if (!python.len) python = find_program(kept = arena_new(), S("python3"), env_get("PATH"));
    if (!python.len) die("python3 runs the stand-ins and is not on PATH");
    StrList command = {};
    list_push(a, &command, python);
    list_push(a, &command, S("-I"));
    list_push(a, &command, script);
    return stand_in(a, path, command);
}
// On Windows: when this program was started as a stand-in, runs its command and ends.
static inline void be_stand_in(int argc, char **argv) {
#ifdef _WIN32
    Arena *a = arena_new();
    Str text;
    if (file_read(a, str_fmt(a, "%.*s.command", STR_ARG(self_exe(a))), 1 << 16, &text, nullptr)) {
        ProcSpec spec = {
            .cwd = STR_NONE, .in = FD_INHERIT, .out = FD_INHERIT, .err = FD_INHERIT, .die_with_parent = true};
        Str word;
        while (str_next_line(&text, &word)) list_push(a, &spec.argv, word);
        for (int i = 1; i < argc; i++) list_push(a, &spec.argv, str_from(argv[i]));
        Proc p;
        Err err = {};
        if (!proc_start(a, &spec, &p, &err)) die("stand-in: %.*s", STR_ARG(err.msg));
        proc_wait(&p, -1, nullptr);
        _exit(p.status >> 8 & 0xff);
    }
    arena_free(a);
#endif
    (void)argc, (void)argv;
}

static inline int test_run(int argc, char **argv) {
    be_stand_in(argc, argv);
    int ran = 0;
    for (TestProcess *p = argc > 2 && strcmp(argv[1], "--process") == 0 ? test_processes : nullptr; p; p = p->next) {
        if (strcmp(argv[2], p->name) != 0) continue;
        Arena *a = arena_new();
        StrList args = {};
        for (int i = 3; i < argc; i++) list_push(a, &args, str_from(argv[i]));
        test_context = p->name;
        int code = p->fn(a, &args);
        arena_free(a); // the leak check would change the exit code
        return test_failures ? 1 : code;
    }
    for (TestCase *t = test_first; t; t = t->next) {
        if (argc > 1 && strcmp(argv[1], t->name) != 0) continue;
        int before = test_failures;
        test_context = t->name;
        t->fn();
        ran++;
        printf("%s %s\n", test_failures == before ? "ok  " : "FAIL", t->name);
        fflush(stdout); // when one never ends, the output shows which
    }
    printf("%d tests, %d checks, %d failures\n", ran, test_checks, test_failures);
    return ran == 0 || test_failures ? 1 : 0;
}
#define TEST_MAIN                                                                                                      \
    int main(int argc, char **argv) { return test_run(argc, argv); }
