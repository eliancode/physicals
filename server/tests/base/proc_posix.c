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

static ProcSpec shell(Arena *a, const char *script) {
    ProcSpec s = {.cwd = STR_NONE, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true};
    list_push(a, &s.argv, S("sh"));
    list_push(a, &s.argv, S("-c"));
    list_push(a, &s.argv, str_from(script));
    return s;
}

static int open_descriptors(Arena *a) {
    StrList names;
    Err err = {};
    CHECK_OK(list_dir(a, S("/dev/fd"), &names, &err));
    return (int)names.len;
}

static bool running(int pid) {
    uint64_t start;
    return proc_alive((uint32_t)pid, &start); // not a zombie
}

static bool gone_soon(int pid) {
    for (int i = 0; i < 300 && running(pid); i++) sleep_ms(10);
    return !running(pid);
}

TEST(output_and_exit) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    CHECK_OK(proc_run(a, shell(a, "printf out; printf err >&2; exit 3"), (ProcLimits){}, &r, &err));
    CHECK_STR(r.out, S("out"));
    CHECK_STR(r.err, S("err"));
    CHECK_INT(r.exit_code, 3);
    CHECK_INT(r.signal, 0);
    CHECK(!r.timed_out && !r.cancelled && !r.out_cut && !r.err_cut);

    CHECK_OK(proc_run(a, shell(a, "kill -TERM $$"), (ProcLimits){}, &r, &err));
    CHECK_INT(r.exit_code, -1);
    CHECK_INT(r.signal, SIGTERM);
    CHECK_STR(r.out, S(""));

    CHECK_OK(proc_run(a, shell(a, "cat"), (ProcLimits){}, &r, &err)); // stdin is /dev/null
    CHECK_INT(r.exit_code, 0);

    ProcSpec s = shell(a, "pwd; echo $X; echo ${HOME-none}");
    StrMap env = {};
    strmap_set(a, &env, S("X"), S("y z"));
    strmap_set(a, &env, S("PATH"), S("/usr/bin:/bin"));
    s.env = &env;
    s.cwd = S("/usr");
    CHECK_OK(proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_STR(r.out, S("/usr\ny z\nnone\n"));
    arena_free(a);
}

TEST(cannot_start) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    ProcSpec s = shell(a, "true");
    s.die_with_parent = true;
    CHECK_OK(proc_run(a, s, (ProcLimits){}, &r, &err)); // macOS keeps two descriptors from the first such child on
    int before = open_descriptors(a);
    s.argv.items[0] = S("physical-no-such-program");
    for (int die_with_parent = 0; die_with_parent < 2; die_with_parent++) {
        s.die_with_parent = die_with_parent;
        CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
        CHECK_INT(err.kind, ENOENT);
        CHECK_STR(err.msg, S("cannot start `physical-no-such-program`: No such file or directory (os error 2)"));
    }
    s.argv.items[0] = S(OUTSIDE_FILE);
    s.die_with_parent = false;
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK(err.kind == EACCES || err.kind == ENOENT);
    s = shell(a, "true");
    s.cwd = S("/physical-no-such-folder");
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_INT(err.kind, ENOENT);
    CHECK(str_has(err.msg, S("in `/physical-no-such-folder`")));
    s = shell(a, "true");
    s.argv.items[2] = S("a\0b");
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_INT(err.kind, EINVAL);
    s.argv.len = 0;
    CHECK(!proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_INT(open_descriptors(a), before);
    CHECK(waitpid(-1, nullptr, WNOHANG) <= 0); // nothing left to reap
    arena_free(a);
}

TEST(nothing_is_inherited) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    int extra = open("/dev/null", O_RDONLY | O_CLOEXEC);
    Cancel *c = cancel_new();
    signal(SIGPIPE, SIG_IGN);
#ifdef __linux__
    CHECK_OK(proc_run(a, shell(a, "ls /proc/$$/fd; true"), (ProcLimits){}, &r, &err));
    CHECK_STR(r.out, S("0\n1\n2\n"));
    // Asked of the program itself: a shell may block signals for the moment in which it starts another program.
    ProcSpec s = shell(a, "");
    s.argv = (StrList){};
    static const char *const words[] = {"grep", "-E", "Sig(Blk|Ign)", "/proc/self/status"};
    for (size_t i = 0; i < COUNT_OF(words); i++) list_push(a, &s.argv, str_from(words[i]));
    CHECK_OK(proc_run(a, s, (ProcLimits){}, &r, &err));
    CHECK_STR(r.out, S("SigBlk:\t0000000000000000\nSigIgn:\t0000000000000000\n"));
#else // a program that ignores SIGPIPE says so when it writes
    static const char OPEN[] = "for i in 0 1 2 3 4 5 6 7 8 9; do (eval \": <&$i\") 2>/dev/null && echo $i; done; true";
    CHECK_OK(proc_run(a, shell(a, OPEN), (ProcLimits){}, &r, &err));
    CHECK_STR(r.out, S("0\n1\n2\n"));
    CHECK_OK(proc_run(a, shell(a, "(sleep 0.2; yes; echo $? >&2) | true"), (ProcLimits){}, &r, &err));
    CHECK_STR(r.err, S("141\n"));
#endif
    signal(SIGPIPE, SIG_DFL);
    cancel_unref(c);
    close(extra);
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
    int before = open_descriptors(a);
    CHECK_OK(proc_run(a, shell(a, "tee /dev/stderr"), (ProcLimits){.input = input}, &r, &err));
    CHECK(str_eq(r.out, input));
    CHECK(str_eq(r.err, input));

    // The program stops reading early: no SIGPIPE, no error.
    CHECK_OK(proc_run(a, shell(a, "head -c 3"), (ProcLimits){.input = input}, &r, &err));
    CHECK_STR(r.out, S("abc"));
    CHECK_INT(r.exit_code, 0);

    CHECK_OK(proc_run(a, shell(a, "cat"), (ProcLimits){.input = input, .max_out = 5}, &r, &err));
    CHECK_STR(r.out, S("abcde"));
    CHECK(r.out_cut && !r.err_cut);
    CHECK_OK(proc_run(a, shell(a, "cat"), (ProcLimits){.input = input, .max_out = 5, .keep_tail = true}, &r, &err));
    CHECK_STR(r.out, str_sub(input, size - 5, size));
    CHECK(r.out_cut);
    CHECK_OK(proc_run(a, shell(a, "printf abcdefg"), (ProcLimits){.max_out = 5, .keep_tail = true}, &r, &err));
    CHECK_STR(r.out, S("cdefg"));
    CHECK(r.out_cut);
    CHECK_OK(proc_run(a, shell(a, "printf abcde"), (ProcLimits){.max_out = 5}, &r, &err));
    CHECK_STR(r.out, S("abcde"));
    CHECK(!r.out_cut);
    CHECK_INT(open_descriptors(a), before);
    arena_free(a);
}

TEST(timeout_kills_the_group) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    int64_t before = mono_ms();
    CHECK_OK(proc_run(a, shell(a, "sleep 30 & echo $!; wait"), (ProcLimits){.timeout_ms = 300}, &r, &err));
    CHECK(mono_ms() - before < 5000);
    CHECK(r.timed_out && !r.cancelled);
    CHECK_INT(r.signal, SIGKILL);
    int64_t pid = 0;
    CHECK(str_to_i64(str_trim(r.out), &pid));
    CHECK(gone_soon((int)pid));

    // Also while it prints without end.
    CHECK_OK(proc_run(a, shell(a, "exec yes"), (ProcLimits){.timeout_ms = 200, .max_out = 100}, &r, &err));
    CHECK(r.timed_out && r.out_cut);
    CHECK_INT(r.out.len, 100);
    arena_free(a);
}

static void fire_later(void *p) {
    sleep_ms(100);
    cancel_fire(p);
}

TEST(cancel) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    Cancel *c = cancel_new();
    Thread *t = thread_start("fire", fire_later, c);
    CHECK_OK(proc_run(a, shell(a, "exec sleep 30"), (ProcLimits){.cancel = c}, &r, &err));
    CHECK(r.cancelled && !r.timed_out);
    CHECK_INT(r.signal, SIGKILL);
    thread_join(t);
    cancel_unref(c);
    arena_free(a);
}

TEST(grandchild_holds_the_pipe) {
    Arena *a = arena_new();
    Err err = {};
    ProcResult r;
    int64_t before = mono_ms();
    CHECK_OK(proc_run(a, shell(a, "sleep 30 & echo $!"), (ProcLimits){.timeout_ms = 20000}, &r, &err));
    int64_t took = mono_ms() - before;
    CHECK(took >= 900 && took < 5000);
    CHECK(!r.timed_out);
    CHECK_INT(r.exit_code, 0);
    int64_t pid = 0;
    CHECK(str_to_i64(str_trim(r.out), &pid));
    if (pid > 1) kill((pid_t)pid, SIGKILL);
    arena_free(a);
}

TEST(start_wait_signal_close) {
    Arena *a = arena_new();
    Err err = {};
    Proc p;
    ProcSpec s = shell(a, "read line; echo got $line; exec sleep 30");
    s.in = FD_PIPE;
    CHECK_OK(proc_start(a, &s, &p, &err));
    CHECK(fcntl(p.in, F_GETFD) == FD_CLOEXEC);
    CHECK(fcntl(p.out, F_GETFD) == FD_CLOEXEC);
    CHECK(write(p.in, "hi\n", 3) == 3);
    char buf[16] = {};
    CHECK(read(p.out, buf, sizeof buf - 1) == 7);
    CHECK_STR(str_from(buf), S("got hi\n"));
    CHECK(!proc_wait(&p, 0, nullptr));
    CHECK(!proc_wait(&p, 30, nullptr));
    Cancel *c = cancel_new();
    cancel_fire(c);
    CHECK(!proc_wait(&p, -1, c));
    cancel_unref(c);
    proc_signal(&p, SIGTERM);
    CHECK(proc_wait(&p, -1, nullptr));
    CHECK(p.reaped && WIFSIGNALED(p.status) && WTERMSIG(p.status) == SIGTERM);
    CHECK(proc_wait(&p, 0, nullptr));
    proc_close(&p);
    CHECK_INT(p.in, -1);

    CHECK_OK(proc_start(a, &s, &p, &err));
    int pid = p.pid;
    proc_close(&p);
    CHECK(p.reaped);
    CHECK(!running(pid));
    arena_free(a);
}

TEST(own_descriptors) {
    Arena *a = arena_new();
    Err err = {};
    Str dir = temp_dir(a, "physical-proc-test-"), log = path_join(a, dir, S("log"));
    int fd = open(str_c(a, log), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    ProcSpec s = shell(a, "echo one; echo two >&2");
    s.out = s.err = fd;
    Proc p;
    CHECK_OK(proc_start(a, &s, &p, &err));
    CHECK(proc_wait(&p, 5000, nullptr));
    proc_close(&p);
    close(fd);
    Str text;
    CHECK_OK(file_read(a, log, 100, &text, &err));
    CHECK_STR(text, S("one\ntwo\n"));

    // With our own stdin closed, the new pipes get the numbers 0 to 2.
    int saved = fcntl(0, F_DUPFD_CLOEXEC, 3);
    close(0);
    ProcResult r;
    bool ok = proc_run(a, shell(a, "cat; echo e >&2"), (ProcLimits){.input = S("in")}, &r, &err);
    dup2(saved, 0);
    close(saved);
    CHECK(ok);
    CHECK_STR(r.out, S("in"));
    CHECK_STR(r.err, S("e\n"));
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

typedef struct Starter {
    Arena *a;
    Proc p;
    bool ok;
} Starter;

static void start_and_leave(void *arg) {
    Starter *s = arg;
    ProcSpec spec = shell(s->a, "exec sleep 30");
    spec.die_with_parent = true;
    s->ok = proc_start(s->a, &spec, &s->p, nullptr);
}

TEST(die_with_parent_outlives_the_starting_thread) {
    Starter s = {.a = arena_new()};
    thread_join(thread_start("starter", start_and_leave, &s));
    REQUIRE(s.ok);
    CHECK(!proc_wait(&s.p, 300, nullptr));
    proc_close(&s.p);
    arena_free(s.a);
}

TEST(die_with_parent) {
    Arena *a = arena_new();
    // Start the helper thread here first, so that the copy below has to start its own.
    Starter first = {.a = a};
    start_and_leave(&first);
    CHECK(first.ok);
    proc_close(&first.p);
    int ends[2];
    CHECK(pipe2(ends, O_CLOEXEC) == 0);
    pid_t middle = fork();
    if (middle == 0) {
        Starter s = {.a = arena_new()};
        thread_join(thread_start("starter", start_and_leave, &s));
        int pid = s.ok ? s.p.pid : -1;
        if (write(ends[1], &pid, sizeof pid) != sizeof pid) _exit(1);
        pause();
        _exit(0);
    }
    close(ends[1]);
    int pid = -1;
    CHECK(read(ends[0], &pid, sizeof pid) == sizeof pid);
    close(ends[0]);
    REQUIRE(pid > 1);
    sleep_ms(100);
    CHECK(running(pid));
    kill(middle, SIGKILL);
    waitpid(middle, nullptr, 0);
    CHECK(gone_soon(pid));
    arena_free(a);
}

// The threads count their own failures: the harness counts without a lock.
static void run_many(void *arg) {
    Arena *a = arena_new();
    for (int i = 0; i < 20; i++) {
        ProcSpec s = shell(a, "cat");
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
    int64_t before = mono_ms();
    for (int i = 0; i < 4; i++) t[i] = thread_start("run", run_many, &failed[i]);
    for (int i = 0; i < 4; i++) {
        thread_join(t[i]);
        CHECK_INT(failed[i], 0);
    }
    CHECK(mono_ms() - before < 20000);
}

int main(int argc, char **argv) {
    // What this program itself was started with is not what it passes on.
    for (int fd = 3; fd < 1024; fd++) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return test_run(argc, argv);
}
