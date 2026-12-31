// Processes on Windows. The child is this program itself, started with "child" and what it is to do, so the test needs
// no shell. proc_posix.c tests the same promises on Linux and macOS.
#include "test.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK_OK(call)                                                                                                 \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(call)) CHECK_FAILED("%s: %.*s", #call, STR_ARG(err.msg));                                                \
    } while (0)

static ProcSpec child(Arena *a, const char *what, const char *arg) {
    ProcSpec s = {.cwd = STR_NONE, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true};
    list_push(a, &s.argv, self_exe(a));
    list_push(a, &s.argv, S("child"));
    list_push(a, &s.argv, str_from(what));
    if (arg) list_push(a, &s.argv, str_from(arg));
    return s;
}

static void say(int fd, Str text) {
    for (size_t at = 0; at < text.len;) {
        ssize_t n = write(fd, text.ptr + at, text.len - at);
        if (n <= 0) _exit(9);
        at += (size_t)n;
    }
}

static Str copy_input(Arena *a, bool to_stderr) {
    static char chunk[65536];
    Buf all = {};
    ssize_t n;
    while ((n = read(0, chunk, sizeof chunk)) > 0) {
        say(1, (Str){chunk, (size_t)n});
        if (to_stderr) say(2, (Str){chunk, (size_t)n});
    }
    return buf_take(&all, a);
}

static void on_term(int sig) {
    say(1, S("asked to end\n"));
    _exit(sig);
}

// What the started copy does.
static int act(int argc, char **argv) {
    Arena *a = arena_new();
    const char *what = argv[2], *arg = argc > 3 ? argv[3] : "";
    if (strcmp(what, "print") == 0) {
        say(1, S("out"));
        say(2, S("err"));
        return atoi(arg);
    }
    if (strcmp(what, "args") == 0) {
        for (int i = 3; i < argc; i++) say(1, str_fmt(a, "[%s]", argv[i]));
        return 0;
    }
    if (strcmp(what, "cat") == 0 || strcmp(what, "tee") == 0) {
        copy_input(a, what[0] == 't');
        return 0;
    }
    if (strcmp(what, "place") == 0) {
        char cwd[1024];
        Str x = env_get("X"), profile = env_get("USERPROFILE");
        say(1, str_fmt(a, "%s\n%.*s\n%s\n", getcwd(cwd, sizeof cwd) ? cwd : "?", STR_ARG(x),
                       str_is_some(profile) ? "some" : "none"));
        return 0;
    }
    if (strcmp(what, "crash") == 0) {
        *(volatile int *)16 = 1; // NOLINT: on purpose
        return 0;
    }
    if (strcmp(what, "sleep") == 0) {
        sleep_ms(30000);
        return 0;
    }
    if (strcmp(what, "polite") == 0) {
        catch_signal(SIGTERM, on_term);
        say(1, S("ready\n"));
        sleep_ms(30000);
        return 0;
    }
    if (strcmp(what, "flood") == 0)
        for (;;) say(1, S("yyyyyyyyyyyyyyyyyyyyyyyyyyyyyy\n"));
    if (strcmp(what, "parent") == 0) { // starts one that sleeps, says its number, and waits when asked to
        ProcSpec s = child(a, "sleep", nullptr);
        s.out = s.err = FD_INHERIT;
        s.own_group = false;
        Proc p;
        if (!proc_start(a, &s, &p, nullptr)) return 8;
        say(1, str_fmt(a, "%d\n", (int)p.pid));
        if (strcmp(arg, "wait") == 0) proc_wait(&p, -1, nullptr);
        return 0;
    }
    if (strcmp(what, "keeper") == 0) { // starts one that is to die with it, says its number, and stays
        ProcSpec s = child(a, "sleep", nullptr);
        s.die_with_parent = true;
        Proc p;
        if (!proc_start(a, &s, &p, nullptr)) return 8;
        say(1, str_fmt(a, "%d\n", (int)p.pid));
        sleep_ms(30000);
        return 0;
    }
    return 7;
}

static bool running(int pid) {
    uint64_t start;
    return proc_alive((uint32_t)pid, &start);
}

static bool gone_soon(int pid) {
    for (int i = 0; i < 300 && running(pid); i++) sleep_ms(10);
    return !running(pid);
}

TEST(output_and_exit) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    CHECK_OK(proc_run(a, child(a, "print", "3"), (ProcLimits){}, &r, &err));
    CHECK_STR(r.out, S("out"));
    CHECK_STR(r.err, S("err"));
    CHECK_INT(r.exit_code, 3);
    CHECK_INT(r.signal, 0);
    CHECK(!r.timed_out && !r.cancelled && !r.out_cut && !r.err_cut);
    // A code that does not fit 8 bits must not read as success.
    CHECK_OK(proc_run(a, child(a, "print", "256"), (ProcLimits){}, &r, &err));
    CHECK(r.exit_code != 0);

    CHECK_OK(proc_run(a, child(a, "crash", nullptr), (ProcLimits){}, &r, &err));
    CHECK_INT(r.exit_code, -1);
    CHECK_INT(r.signal, SIGSEGV);

    CHECK_OK(proc_run(a, child(a, "cat", nullptr), (ProcLimits){}, &r, &err)); // stdin is NUL
    CHECK_INT(r.exit_code, 0);
    CHECK_STR(r.out, S(""));

    Str dir = temp_dir(a, "physical proc täst ");
    ProcSpec s = child(a, "place", nullptr);
    StrMap env = {};
    strmap_set(a, &env, S("X"), S("y ż"));
    strmap_set(a, &env, S("PATH"), env_get("PATH"));
    s.env = &env;
    s.cwd = dir;
    CHECK_OK(proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_STR(r.out, str_fmt(a, "%.*s\ny ż\nnone\n", STR_ARG(path_real(a, dir))));
    CHECK_OK(remove_tree(a, dir, &err));
    arena_free(a);
}

// Windows gives a program one line of text; the C runtime takes it apart again.
TEST(arguments) {
    Arena *a = arena_new();
    Err err = {};
    static const char *const hard[] = {"",           "a b",    "\"",    "a\\",       "a b\\",        "\\\"",
                                       "a\\\\\"b c", "%PATH%", "^&|<>", "tab\there", "naïve ☃ 日本", "C:\\x y\\",
                                       "--k=\"v\"",  "*",      "M*file"};
    ProcSpec s = child(a, "args", nullptr);
    Buf want = {};
    for (size_t i = 0; i < COUNT_OF(hard); i++) {
        list_push(a, &s.argv, str_from(hard[i]));
        buf_fmt(&want, "[%s]", hard[i]);
    }
    ProcResult r;
    CHECK_OK(proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_STR(r.out, buf_view(&want));
    buf_free(&want);
    arena_free(a);
}

TEST(cannot_start) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    ProcSpec s = child(a, "print", "0");
    s.argv.items[0] = S("physical-no-such-program");
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_INT(err.kind, ENOENT);
    CHECK_STR(err.msg, S("cannot start `physical-no-such-program`: No such file or directory (os error 2)"));
    // The command shell would take the arguments apart in its own way.
    Str dir = temp_dir(a, "physical-proc-test-"), batch = path_join(a, dir, S("x.bat"));
    CHECK_OK(file_write(a, batch, S("@echo hi\r\n"), 0600, &err));
    s.argv.items[0] = batch;
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    s = child(a, "print", "0");
    s.cwd = path_join(a, dir, S("absent"));
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_INT(err.kind, ENOENT);
    CHECK(str_has(err.msg, str_fmt(a, "in `%.*s`", STR_ARG(s.cwd))));
    s = child(a, "print", "0");
    s.argv.items[2] = S("a\0b");
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_INT(err.kind, EINVAL);
    s.argv.len = 0;
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_OK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST(big_input_and_output) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    size_t size = (size_t)8 * 1024 * 1024;
    char *data = arena_alloc(a, size);
    for (size_t i = 0; i < size; i++) data[i] = (char)('a' + i % 26);
    Str input = {data, size};
    CHECK_OK(proc_run(a, child(a, "tee", nullptr), (ProcLimits){.input = input}, &r, &err));
    CHECK(str_eq(r.out, input));
    CHECK(str_eq(r.err, input));
    // The program never reads: no error.
    CHECK_OK(proc_run(a, child(a, "print", "0"), (ProcLimits){.input = input}, &r, &err));
    CHECK_STR(r.out, S("out"));
    CHECK_INT(r.exit_code, 0);
    CHECK_OK(proc_run(a, child(a, "cat", nullptr), (ProcLimits){.input = input, .max_out = 5}, &r, &err));
    CHECK_STR(r.out, S("abcde"));
    CHECK(r.out_cut && !r.err_cut);
    ProcLimits tail = {.input = input, .max_out = 5, .keep_tail = true};
    CHECK_OK(proc_run(a, child(a, "cat", nullptr), tail, &r, &err));
    CHECK_STR(r.out, str_sub(input, size - 5, size));
    CHECK(r.out_cut);
    arena_free(a);
}

TEST(timeout_kills_the_group) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    int64_t before = mono_ms(), pid = 0;
    CHECK_OK(proc_run(a, child(a, "parent", "wait"), (ProcLimits){.timeout_ms = 3000}, &r, &err));
    CHECK(mono_ms() - before < 10000);
    CHECK(r.timed_out && !r.cancelled);
    CHECK_INT(r.signal, SIGKILL);
    CHECK(str_to_i64(str_trim(r.out), &pid) && pid > 0);
    CHECK(!running((int)pid)); // already, not soon

    CHECK_OK(proc_run(a, child(a, "flood", nullptr), (ProcLimits){.timeout_ms = 1000, .max_out = 100}, &r, &err));
    CHECK(r.timed_out && r.out_cut);
    CHECK_INT(r.out.len, 100);
    arena_free(a);
}

TEST(grandchild_holds_the_pipe) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    int64_t before = mono_ms(), pid = 0;
    CHECK_OK(proc_run(a, child(a, "parent", nullptr), (ProcLimits){.timeout_ms = 20000}, &r, &err));
    CHECK(mono_ms() - before < 10000);
    CHECK(!r.timed_out);
    CHECK_INT(r.exit_code, 0);
    CHECK(str_to_i64(str_trim(r.out), &pid) && pid > 0);
    if (pid > 0) proc_signal_pid((uint32_t)pid, SIGKILL);
    CHECK(gone_soon((int)pid));
    arena_free(a);
}

static Str read_line(Arena *a, int fd) {
    char line[128];
    size_t len = 0;
    while (len < sizeof line && read(fd, line + len, 1) == 1 && line[len] != '\n') len++;
    return str_dup(a, (Str){line, len});
}

TEST(start_wait_signal_close) {
    Arena *a = arena_new();
    Err err = {};
    Proc p;
    ProcSpec s = child(a, "cat", nullptr);
    s.in = FD_PIPE;
    CHECK_OK(proc_start(a, &s, &p, &err));
    CHECK(write(p.in, "hi\n", 3) == 3);
    CHECK_STR(read_line(a, p.out), S("hi"));
    CHECK(!proc_wait(&p, 30, nullptr));
    Cancel *c = cancel_new();
    cancel_fire(c);
    CHECK(!proc_wait(&p, -1, c));
    cancel_unref(c);
    CHECK(proc_group_alive(&p));
    proc_signal(&p, SIGTERM);
    CHECK(proc_wait(&p, -1, nullptr));
    CHECK(p.reaped && WIFSIGNALED(p.status) && WTERMSIG(p.status) == SIGTERM);
    CHECK(!proc_group_alive(&p));
    proc_close(&p);
    CHECK_INT(p.in, -1);

    CHECK_OK(proc_start(a, &s, &p, &err));
    int pid = p.pid;
    proc_close(&p);
    CHECK(p.reaped);
    CHECK(!running(pid));

    // The end of the input ends it by itself.
    CHECK_OK(proc_start(a, &s, &p, &err));
    close(p.in);
    p.in = -1;
    CHECK(proc_wait(&p, 10000, nullptr) && WIFEXITED(p.status) && WEXITSTATUS(p.status) == 0);
    proc_close(&p);
    arena_free(a);
}

// A program that listens is asked; it can put things in order before it goes.
TEST(asking_a_server_to_end) {
    Arena *a = arena_new();
    Err err = {};
    Proc p;
    ProcSpec s = child(a, "polite", nullptr);
    CHECK_OK(proc_start(a, &s, &p, &err));
    CHECK_STR(read_line(a, p.out), S("ready"));
    proc_signal_pid((uint32_t)p.pid, SIGTERM);
    CHECK_STR(read_line(a, p.out), S("asked to end"));
    CHECK(proc_wait(&p, 10000, nullptr) && WIFEXITED(p.status) && WEXITSTATUS(p.status) == SIGTERM);
    proc_close(&p);
    arena_free(a);
}

TEST(own_descriptors) {
    Arena *a = arena_new();
    Err err = {};
    Str dir = temp_dir(a, "physical-proc-test-"), log = path_join(a, dir, S("log"));
    int fd = open(str_c(a, log), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    ProcSpec s = child(a, "print", "0");
    s.out = s.err = fd;
    Proc p;
    CHECK_OK(proc_start(a, &s, &p, &err));
    CHECK(proc_wait(&p, 10000, nullptr));
    proc_close(&p);
    close(fd);
    Str text;
    CHECK_OK(file_read(a, log, 100, &text, &err));
    CHECK_STR(text, S("outerr"));
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST(die_with_parent) {
    Arena *a = arena_new();
    Err err = {};
    Proc p;
    ProcSpec s = child(a, "keeper", nullptr);
    s.own_group = false;
    CHECK_OK(proc_start(a, &s, &p, &err));
    int64_t pid = 0;
    CHECK(str_to_i64(read_line(a, p.out), &pid) && pid > 0);
    CHECK(running((int)pid));
    proc_signal(&p, SIGKILL); // that one alone
    CHECK(proc_wait(&p, 10000, nullptr));
    CHECK(gone_soon((int)pid));
    proc_close(&p);
    arena_free(a);
}

// The threads count their own failures: the harness counts without a lock.
static void run_many(void *arg) {
    Arena *a = arena_new();
    for (int i = 0; i < 10; i++) {
        ProcSpec s = child(a, "cat", nullptr);
        s.die_with_parent = i % 2;
        ProcResult r;
        Err err = {};
        if (!proc_run(a, s, (ProcLimits){.input = S("x"), .timeout_ms = 20000}, &r, &err) || !str_eq(r.out, S("x")))
            ++*(int *)arg;
    }
    arena_free(a);
}

TEST(from_many_threads) {
    Thread *t[4];
    int failed[4] = {};
    for (int i = 0; i < 4; i++) t[i] = thread_start("run", run_many, &failed[i]);
    for (int i = 0; i < 4; i++) {
        thread_join(t[i]);
        CHECK_INT(failed[i], 0);
    }
}

int main(int argc, char **argv) {
    if (argc > 2 && strcmp(argv[1], "child") == 0) return act(argc, argv);
    return test_run(argc, argv);
}
