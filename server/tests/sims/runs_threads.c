// Many threads and several processes that start, wait for and cancel runs at once.
#include "sims/internal.h"
#include "test.h"

#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif

void fixture_new(Arena *a, const Json *runs, Str *root, SimStore *store, Str *work);
void fixture_catalog(Arena *a, Catalog *out);
void golden_runs_json(Arena *a, Json *out);

typedef struct Fx {
    Arena *a;
    Str root, work;
    SimStore store;
    Catalog catalog;
} Fx;

// What the stand-in simulator runs.
PROCESS(work) {
    puts("done");
    return 0;
}
PROCESS(sleepy) {
    sleep_ms(30000);
    return 0;
}
PROCESS(makes_a_file) {
    Err err = {};
    if (!file_write(a, S("made.txt"), S("hi\n"), 0644, &err)) die("%.*s", STR_ARG(err.msg));
    sleep_ms(30000);
    return 0;
}
PROCESS(brief) {
    sleep_ms(1000);
    return 0;
}

static void program(Fx *f, const char *name, const char *process) {
    Str bin = path_join(f->a, sim_env_dir(f->a, &f->store, S("fake")), S("bin"));
    stand_in_process(f->a, path_join(f->a, bin, str_from(name)), process);
}

static void fx_new(Fx *f) {
    f->a = arena_new();
    Json runs;
    golden_runs_json(f->a, &runs);
    fixture_new(f->a, &runs, &f->root, &f->store, &f->work);
    fixture_catalog(f->a, &f->catalog);
    program(f, "work", "work");
    program(f, "sleepy", "sleepy");
}

// The same in another process, which was given the folder.
static void fx_open(Fx *f, Arena *a, Str root) {
    *f = (Fx){.a = a, .root = root, .work = path_join(a, root, S("work")), .store = {path_join(a, root, S("sims"))}};
    fixture_catalog(a, &f->catalog);
}

static void fx_free(Fx *f) {
    remove_tree(f->a, f->root, nullptr);
    arena_free(f->a);
}

static SimRunRequest request(Fx *f, const char *program, double timeout) {
    return (SimRunRequest){.simulator = S("fake"),
                           .program = str_from(program),
                           .cwd = f->work,
                           .timeout = timeout,
                           .purpose = {S("q"), S("d"), S("a")}};
}

// What a program is given and what is kept of it: its arguments as they are, the folder, an empty stdin, the
// environment without what this one keeps to itself.
PROCESS(tells) {
    list_for(Str, arg, args) printf("[%.*s]\n", STR_ARG(*arg));
    printf("%.*s\n", STR_ARG(path_real(a, S("."))));
    printf("%s\n", getchar() == EOF ? "stdin is closed" : "stdin is open");
    printf("%s\n", getenv("SECRET_TOKEN") ? "the secret is known" : "no secret");
    printf("%s\n", getenv("CONDA_PREFIX") ? "activated" : "not activated");
    Err err = {};
    if (!file_write(a, S("made.txt"), S("hi\n"), 0644, &err)) die("%.*s", STR_ARG(err.msg));
    fputs("boom\n", stderr);
    return 3;
}

TEST(what_a_program_sees) {
    Fx f;
    fx_new(&f);
    program(&f, "args", "tells");
    setenv("SECRET_TOKEN", "must-not-reach-a-run", 1);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 1);
    static const char *const given[] = {"-a", "b c", "$HOME", "%PATH%", "", "é", "say \"hi\"", "back\\slash\\"};
    SimRunRequest q = request(&f, "args", 600);
    Buf want = {};
    for (size_t i = 0; i < COUNT_OF(given); i++) {
        list_push(f.a, &q.args, str_from(given[i]));
        buf_fmt(&want, "[%s]\n", given[i]);
    }
    buf_fmt(&want, "%.*s\nstdin is closed\nno secret\nactivated\n", STR_ARG(f.work));
    Err err = {};
    RunRecord record;
    RunView view;
    REQUIRE(sim_run_start(m, f.a, &q, &record, &err));
    REQUIRE(sim_run_wait(m, f.a, record.id, 30000, nullptr, &view, &err));
    CHECK_INT(view.record.state, RUN_FAILED);
    CHECK(view.record.exit_code.has && view.record.exit_code.v == 3);
    Buf got = {};
    list_for(Str, line, &view.stdout_tail) buf_fmt(&got, "%.*s\n", STR_ARG(*line));
    CHECK_STR(buf_take(&got, f.a), buf_take(&want, f.a));
    REQUIRE(view.stderr_tail.len == 1);
    CHECK_STR(view.stderr_tail.items[0], S("boom"));
    REQUIRE(view.record.files_changed.len == 1);
    CHECK_STR(view.record.files_changed.items[0].path, S("made.txt"));
    sim_runs_free(m);
    fx_free(&f);
}

enum { THREADS = 8, ROUNDS = 6 };

typedef struct Worker {
    Fx *f;
    SimRuns *m;
    int index;
    atomic_int *started, *refused, *bad;
} Worker;

static void work(void *arg) {
    Worker *w = arg;
    for (int i = 0; i < ROUNDS; i++) {
        Arena *a = arena_new();
        Err err = {};
        SimRunRequest q = request(w->f, (w->index + i) % 3 == 0 ? "work" : "sleepy", 600);
        RunRecord record;
        if (!sim_run_start(w->m, a, &q, &record, &err)) {
            if (err.kind != SIM_TOO_MANY_RUNS) atomic_fetch_add(w->bad, 1);
            atomic_fetch_add(w->refused, 1);
            arena_free(a);
            sleep_ms(20);
            continue;
        }
        atomic_fetch_add(w->started, 1);
        RunView view;
        RunRecordList list;
        if (!sim_run_wait(w->m, a, record.id, 30, nullptr, &view, &err) || !sim_run_list(w->m, a, 100, &list, &err))
            atomic_fetch_add(w->bad, 1);
        // Cancelling a run that already ended says so; anything else ends it.
        if (!sim_run_cancel(w->m, a, record.id, &view, &err) && err.kind != SIM_RUN_NOT_RUNNING)
            atomic_fetch_add(w->bad, 1);
        if (!sim_run_get(w->m, a, record.id, &view, &err) ||
            (view.record.state != RUN_CANCELLED && view.record.state != RUN_SUCCEEDED))
            atomic_fetch_add(w->bad, 1);
        arena_free(a);
    }
}

TEST(threads) {
    Fx f;
    fx_new(&f);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 3);
    atomic_int started = 0, refused = 0, bad = 0;
    Worker workers[THREADS];
    Thread *threads[THREADS];
    for (int i = 0; i < THREADS; i++) {
        workers[i] = (Worker){&f, m, i, &started, &refused, &bad};
        threads[i] = thread_start("worker", work, &workers[i]);
    }
    for (int i = 0; i < THREADS; i++) thread_join(threads[i]);
    CHECK_INT(bad, 0);
    CHECK(started > 0);
    CHECK_INT(started + refused, THREADS * ROUNDS);
    Err err = {};
    RunRecordList list;
    REQUIRE(sim_running(f.a, &f.store, &list, &err));
    CHECK_INT(list.len, 0);
    sim_runs_free(m);
    fx_free(&f);
}

typedef struct Canceller {
    SimRuns *m;
    Str id;
    atomic_int *bad;
    Cancel *give_up;
} Canceller;

static void cancel_one(void *arg) {
    Canceller *c = arg;
    Arena *a = arena_new();
    Err err = {};
    RunView view;
    if (!sim_run_cancel(c->m, a, c->id, &view, &err)) {
        if (err.kind != SIM_RUN_NOT_RUNNING) atomic_fetch_add(c->bad, 1);
    } else if (view.record.state != RUN_CANCELLED) {
        atomic_fetch_add(c->bad, 1);
    }
    arena_free(a);
}

static void wait_one(void *arg) {
    Canceller *c = arg;
    Arena *a = arena_new();
    Err err = {};
    RunView view;
    if (!sim_run_wait(c->m, a, c->id, 30000, c->give_up, &view, &err)) atomic_fetch_add(c->bad, 1);
    arena_free(a);
}

// One run, waited for and cancelled by many at once, through its own manager and through another.
TEST(many_on_one_run) {
    Fx f;
    fx_new(&f);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2), *other = sim_runs_new(&f.store, &f.catalog, 2);
    for (int round = 0; round < 3; round++) {
        Err err = {};
        SimRunRequest q = request(&f, "sleepy", 600);
        RunRecord record;
        REQUIRE(sim_run_start(m, f.a, &q, &record, &err));
        atomic_int bad = 0;
        Canceller c[6];
        Thread *t[6];
        for (int i = 0; i < 6; i++) {
            c[i] = (Canceller){i % 2 ? other : m, record.id, &bad, nullptr};
            t[i] = thread_start("canceller", i < 4 ? cancel_one : wait_one, &c[i]);
        }
        for (int i = 0; i < 6; i++) thread_join(t[i]);
        CHECK_INT(bad, 0);
        RunView view;
        REQUIRE(sim_run_get(m, f.a, record.id, &view, &err));
        CHECK_INT(view.record.state, RUN_CANCELLED);
        CHECK(view.record.signal.has && view.record.duration_s.has);
    }
    // A wait that is given up returns the run as it is.
    Err err = {};
    SimRunRequest q = request(&f, "sleepy", 600);
    RunRecord record;
    REQUIRE(sim_run_start(m, f.a, &q, &record, &err));
    Cancel *give_up = cancel_new();
    cancel_fire(give_up);
    RunView view;
    int64_t began = mono_ms();
    REQUIRE(sim_run_wait(m, f.a, record.id, 30000, give_up, &view, &err));
    CHECK_INT(view.record.state, RUN_RUNNING);
    REQUIRE(sim_run_wait(other, f.a, record.id, 30000, give_up, &view, &err));
    CHECK_INT(view.record.state, RUN_RUNNING);
    CHECK(mono_ms() - began < 2000);
    cancel_unref(give_up);
    REQUIRE(sim_run_cancel(m, f.a, record.id, &view, &err));
    sim_runs_free(other);
    sim_runs_free(m);
    fx_free(&f);
}

// The parallel limit holds across processes that start at the same moment.
PROCESS(starts_one) {
    Fx f;
    fx_open(&f, a, args->items[0]);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2);
    puts("ready");
    fflush(stdout);
    Str go = path_join(a, f.root, S("go"));
    for (int64_t until = mono_ms() + 20000; !file_exists(go);) {
        if (mono_ms() > until) return 9;
        sleep_ms(1);
    }
    Err err = {};
    SimRunRequest q = request(&f, "sleepy", 600);
    RunRecord record;
    if (!sim_run_start(m, a, &q, &record, &err)) {
        sim_runs_free(m);
        return err.kind == SIM_TOO_MANY_RUNS ? 11 : 2;
    }
    sleep_ms(2000);
    RunView view;
    bool ok = sim_run_cancel(m, a, record.id, &view, &err);
    sim_runs_free(m);
    return ok ? 10 : 4;
}

// The next `count` bytes a process prints.
static Str prints(Arena *a, Proc *p, size_t count) {
    char *bytes = arena_alloc(a, count);
    size_t have = 0;
    while (have < count) {
        ssize_t n = read(p->out, bytes + have, count - have);
        if (n <= 0) die("the other process ended early");
        have += (size_t)n;
    }
    return (Str){bytes, count};
}

static Proc other_process(Fx *f, const char *process) {
    ProcSpec spec = {.cwd = STR_NONE, .in = FD_NULL, .out = FD_PIPE, .err = FD_INHERIT};
    list_push(f->a, &spec.argv, self_exe(f->a));
    list_push(f->a, &spec.argv, S("--process"));
    list_push(f->a, &spec.argv, str_from(process));
    list_push(f->a, &spec.argv, f->root);
    Proc p;
    Err err = {};
    if (!proc_start(f->a, &spec, &p, &err)) die("%.*s", STR_ARG(err.msg));
    return p;
}

TEST(limit_between_processes) {
    Fx f;
    fx_new(&f);
    enum { PROCESSES = 6 };
    Proc children[PROCESSES];
    for (int i = 0; i < PROCESSES; i++) children[i] = other_process(&f, "starts_one");
    for (int i = 0; i < PROCESSES; i++) CHECK_STR(prints(f.a, &children[i], 5), S("ready"));
    Err err = {};
    REQUIRE(file_write(f.a, path_join(f.a, f.root, S("go")), S(""), 0644, &err)); // now all of them start
    int started = 0, refused = 0;
    for (int i = 0; i < PROCESSES; i++) {
        int code = process_end(&children[i], 60000);
        started += code == 10;
        refused += code == 11;
    }
    CHECK_INT(started, 2);
    CHECK_INT(refused, PROCESSES - 2);
    fx_free(&f);
}

// Another process watches; this one cancels. The watcher writes the record, with all it knows.
PROCESS(watches_until_cancelled) {
    Fx f;
    fx_open(&f, a, args->items[0]);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2);
    Err err = {};
    SimRunRequest q = request(&f, "sleepy", 600);
    RunRecord record;
    if (!sim_run_start(m, a, &q, &record, &err)) die("%.*s", STR_ARG(err.msg));
    printf("%.*s", STR_ARG(record.id));
    fflush(stdout);
    RunView view;
    CHECK(sim_run_wait(m, a, record.id, 30000, nullptr, &view, &err));
    CHECK_INT(view.record.state, RUN_CANCELLED);
    CHECK(view.record.signal.has);
    CHECK_INT(view.record.files_changed.len, 1);
    sim_runs_free(m);
    return 0;
}

TEST(cancel_from_another_process) {
    Fx f;
    fx_new(&f);
    program(&f, "sleepy", "makes_a_file");
    Proc owner = other_process(&f, "watches_until_cancelled");
    Str id = prints(f.a, &owner, 16);
    for (int i = 0; i < 1000 && !file_exists(path_join(f.a, f.work, S("made.txt"))); i++) sleep_ms(10);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2);
    Err err = {};
    RunView view;
    REQUIRE(sim_run_cancel(m, f.a, id, &view, &err));
    CHECK_INT(view.record.state, RUN_CANCELLED);
    CHECK(view.record.signal.has && view.record.signal.v == SIGTERM);
    CHECK_INT(view.record.files_changed.len, 1);
    CHECK_INT(process_end(&owner, 30000), 0);
    sim_runs_free(m);
    fx_free(&f);
}

// The watcher is killed. The run goes on, can be cancelled, and one that ends by itself is lost.
PROCESS(starts_two_and_waits) {
    Fx f;
    fx_open(&f, a, args->items[0]);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 4);
    Err err = {};
    SimRunRequest q = request(&f, "sleepy", 600), brief = request(&f, "work", 600);
    RunRecord record, short_one;
    if (!sim_run_start(m, a, &q, &record, &err) || !sim_run_start(m, a, &brief, &short_one, &err))
        die("%.*s", STR_ARG(err.msg));
    printf("%.*s%.*s", STR_ARG(record.id), STR_ARG(short_one.id));
    fflush(stdout);
    sleep_ms(30000);
    return 0;
}

TEST(watcher_gone) {
    Fx f;
    fx_new(&f);
    program(&f, "work", "brief");
    Proc owner = other_process(&f, "starts_two_and_waits");
    Str ids = prints(f.a, &owner, 32), first = str_sub(ids, 0, 16), second = str_sub(ids, 16, 32);
    proc_signal(&owner, SIGKILL);
    CHECK_INT(process_end(&owner, 10000), 1000 + SIGKILL);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 4);
    Err err = {};
    RunView view;
    REQUIRE(sim_run_get(m, f.a, first, &view, &err));
    CHECK_INT(view.record.state, RUN_RUNNING);
    REQUIRE(sim_run_cancel(m, f.a, first, &view, &err));
    CHECK_INT(view.record.state, RUN_CANCELLED);
    CHECK(view.record.ended_at.len > 0 && !view.record.signal.has);
    REQUIRE(sim_run_wait(m, f.a, second, 10000, nullptr, &view, &err));
    CHECK_INT(view.record.state, RUN_LOST);
    CHECK(!sim_run_cancel(m, f.a, second, &view, &err) && err.kind == SIM_RUN_NOT_RUNNING);
    sim_runs_free(m);
    fx_free(&f);
}

// A manager that goes away leaves its runs going; the next one finds and stops them.
TEST(abandoned) {
    Fx f;
    fx_new(&f);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2);
    Err err = {};
    SimRunRequest q = request(&f, "sleepy", 600);
    RunRecord record;
    REQUIRE(sim_run_start(m, f.a, &q, &record, &err));
    sim_runs_free(m);
    int lock;
    REQUIRE(sim_lock(f.a, &f.store, S("fake"), true, &lock, &err) == LOCK_TAKEN);
    close(lock);
    m = sim_runs_new(&f.store, &f.catalog, 2);
    RunView view;
    REQUIRE(sim_run_get(m, f.a, record.id, &view, &err));
    CHECK_INT(view.record.state, RUN_RUNNING);
    REQUIRE(sim_run_cancel(m, f.a, record.id, &view, &err));
    CHECK_INT(view.record.state, RUN_CANCELLED);
#ifndef _WIN32
    waitpid((pid_t)record.pid.v, nullptr, 0);
#endif
    sim_runs_free(m);
    fx_free(&f);
}

#ifndef _WIN32 // where a program cannot refuse to end
// The time limit has passed and the program is still being stopped: a cancel does not change what happened.
PROCESS(ignores_sigterm) {
    signal(SIGTERM, SIG_IGN);
    sleep_ms(30000);
    return 0;
}

TEST(cancel_during_time_out) {
    Fx f;
    fx_new(&f);
    program(&f, "stubborn", "ignores_sigterm");
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2), *other = sim_runs_new(&f.store, &f.catalog, 2);
    Err err = {};
    SimRunRequest q = request(&f, "stubborn", 0.5);
    RunRecord first, second;
    REQUIRE(sim_run_start(m, f.a, &q, &first, &err));
    REQUIRE(sim_run_start(m, f.a, &q, &second, &err));
    sleep_ms(1000);
    RunView view;
    REQUIRE(sim_run_cancel(m, f.a, first.id, &view, &err));
    CHECK_INT(view.record.state, RUN_TIMED_OUT);
    REQUIRE(sim_run_wait(m, f.a, second.id, 30000, nullptr, &view, &err));
    CHECK_INT(view.record.state, RUN_TIMED_OUT);
    CHECK(!sim_run_cancel(other, f.a, second.id, &view, &err) && err.kind == SIM_RUN_NOT_RUNNING);
    REQUIRE(sim_run_get(other, f.a, second.id, &view, &err));
    CHECK_INT(view.record.state, RUN_TIMED_OUT);
    sim_runs_free(other);
    sim_runs_free(m);
    fx_free(&f);
}
#endif

TEST_MAIN
