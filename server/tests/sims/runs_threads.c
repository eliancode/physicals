// Many threads and several processes that start, wait for and cancel runs at once.
#include "sims/internal.h"
#include "test.h"

#include <signal.h>
#include <stdatomic.h>
#include <sys/wait.h>
#include <unistd.h>

void fixture_new(Arena *a, const Json *runs, Str *root, SimStore *store, Str *work);
void fixture_catalog(Arena *a, Catalog *out);
void golden_runs_json(Arena *a, Json *out);

typedef struct Fx {
    Arena *a;
    Str root, work;
    SimStore store;
    Catalog catalog;
} Fx;

static void fx_new(Fx *f) {
    f->a = arena_new();
    Json runs;
    golden_runs_json(f->a, &runs);
    fixture_new(f->a, &runs, &f->root, &f->store, &f->work);
    fixture_catalog(f->a, &f->catalog);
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

static void write_script(Fx *f, const char *program, const char *body) {
    Err err = {};
    Str path = path_join(f->a, sim_env_dir(f->a, &f->store, S("fake")), str_fmt(f->a, "bin/%s", program));
    if (!file_write(f->a, path, str_from(body), 0755, &err)) die("%.*s", STR_ARG(err.msg));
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
TEST(limit_between_processes) {
    Fx f;
    fx_new(&f);
    enum { PROCESSES = 6 };
    int ready[2], go[2];
    REQUIRE(pipe(ready) == 0 && pipe(go) == 0);
    pid_t children[PROCESSES];
    for (int p = 0; p < PROCESSES; p++) {
        children[p] = fork();
        if (children[p] != 0) continue;
        close(go[1]);
        SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2);
        char byte;
        if (read(go[0], &byte, 1) != 0) _exit(9); // all start when the parent closes its end
        Err err = {};
        SimRunRequest q = request(&f, "sleepy", 600);
        RunRecord record;
        bool ok = sim_run_start(m, f.a, &q, &record, &err);
        int result = ok ? 0 : err.kind == SIM_TOO_MANY_RUNS ? 1 : 2;
        if (write(ready[1], "x", 1) != 1) result = 3;
        if (ok) {
            sleep_ms(2000);
            RunView view;
            if (!sim_run_cancel(m, f.a, record.id, &view, &err)) result = 4;
        }
        sim_runs_free(m);
        _exit(result);
    }
    close(go[1]);
    int started = 0, refused = 0;
    for (int p = 0; p < PROCESSES; p++) {
        int status = 0;
        REQUIRE(waitpid(children[p], &status, 0) == children[p]);
        if (WEXITSTATUS(status) == 0)
            started++;
        else if (WEXITSTATUS(status) == 1)
            refused++;
    }
    CHECK_INT(started, 2);
    CHECK_INT(refused, PROCESSES - 2);
    close(go[0]);
    close(ready[0]);
    close(ready[1]);
    fx_free(&f);
}

// Another process watches; this one cancels. The watcher writes the record, with all it knows.
TEST(cancel_from_another_process) {
    Fx f;
    fx_new(&f);
    write_script(&f, "sleepy", "#!/bin/sh\necho hi > made.txt\nsleep 30\n");
    int ids[2];
    REQUIRE(pipe(ids) == 0);
    pid_t owner = fork();
    if (owner == 0) {
        SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2);
        Err err = {};
        SimRunRequest q = request(&f, "sleepy", 600);
        RunRecord record;
        if (!sim_run_start(m, f.a, &q, &record, &err) || write(ids[1], record.id.ptr, 16) != 16) _exit(1);
        RunView view;
        bool ok = sim_run_wait(m, f.a, record.id, 30000, nullptr, &view, &err) && view.record.state == RUN_CANCELLED &&
                  view.record.signal.has && view.record.files_changed.len == 1;
        sim_runs_free(m);
        _exit(ok ? 0 : 2);
    }
    char id[16];
    REQUIRE(read(ids[0], id, sizeof id) == sizeof id);
    sleep_ms(300);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 2);
    Err err = {};
    RunView view;
    REQUIRE(sim_run_cancel(m, f.a, (Str){id, sizeof id}, &view, &err));
    CHECK_INT(view.record.state, RUN_CANCELLED);
    CHECK(view.record.signal.has && view.record.signal.v == 15);
    CHECK_INT(view.record.files_changed.len, 1);
    int status = 0;
    REQUIRE(waitpid(owner, &status, 0) == owner);
    CHECK_INT(WEXITSTATUS(status), 0);
    sim_runs_free(m);
    close(ids[0]);
    close(ids[1]);
    fx_free(&f);
}

// The watcher is killed. The run goes on, can be cancelled, and one that ends by itself is lost.
TEST(watcher_gone) {
    Fx f;
    fx_new(&f);
    write_script(&f, "work", "#!/bin/sh\nsleep 1\n");
    int ids[2];
    REQUIRE(pipe(ids) == 0);
    pid_t owner = fork();
    if (owner == 0) {
        SimRuns *m = sim_runs_new(&f.store, &f.catalog, 4);
        Err err = {};
        SimRunRequest q = request(&f, "sleepy", 600), brief = request(&f, "work", 600);
        RunRecord record, short_one;
        if (!sim_run_start(m, f.a, &q, &record, &err) || !sim_run_start(m, f.a, &brief, &short_one, &err) ||
            write(ids[1], record.id.ptr, 16) != 16 || write(ids[1], short_one.id.ptr, 16) != 16)
            _exit(1);
        pause();
        _exit(0);
    }
    char id[32];
    size_t have = 0;
    while (have < sizeof id) {
        ssize_t n = read(ids[0], id + have, sizeof id - have);
        REQUIRE(n > 0);
        have += (size_t)n;
    }
    kill(owner, SIGKILL);
    int status = 0;
    REQUIRE(waitpid(owner, &status, 0) == owner);
    SimRuns *m = sim_runs_new(&f.store, &f.catalog, 4);
    Err err = {};
    RunView view;
    REQUIRE(sim_run_get(m, f.a, (Str){id, 16}, &view, &err));
    CHECK_INT(view.record.state, RUN_RUNNING);
    REQUIRE(sim_run_cancel(m, f.a, (Str){id, 16}, &view, &err));
    CHECK_INT(view.record.state, RUN_CANCELLED);
    CHECK(view.record.ended_at.len > 0 && !view.record.signal.has);
    REQUIRE(sim_run_wait(m, f.a, (Str){id + 16, 16}, 10000, nullptr, &view, &err));
    CHECK_INT(view.record.state, RUN_LOST);
    CHECK(!sim_run_cancel(m, f.a, (Str){id + 16, 16}, &view, &err) && err.kind == SIM_RUN_NOT_RUNNING);
    sim_runs_free(m);
    close(ids[0]);
    close(ids[1]);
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
    waitpid((pid_t)record.pid.v, nullptr, 0);
    sim_runs_free(m);
    fx_free(&f);
}

// The time limit has passed and the program is still being stopped: a cancel does not change what happened.
TEST(cancel_during_time_out) {
    Fx f;
    fx_new(&f);
    write_script(&f, "stubborn", "#!/bin/sh\ntrap '' TERM\nwhile :; do sleep 1; done\n");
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

TEST_MAIN
