// Whole installs of made-up packages from a local server: the receipt and the records, progress, what is refused
// before anything is downloaded, what a failure leaves, uninstall, verify, cleaning the cache, and the locks between
// them.
#include "_install_support.h"

#include <unistd.h>

static const char *const STEMS[] = {"fix-base-1.0-h0_0", "python-3.12.1-h0_0", "fix-noarch-1.0-pyh0_0",
                                    "fix-legacy-0.1-0"};

typedef struct Flow {
    Arena *a;
    ItServer *server;
    SimStore store;
    Simulator entry;
    Machine machine;
    Str dir;
} Flow;

// The smoke check of the engine: says its first argument, after leaving the file named by the second and waiting.
PROCESS(checks) {
    if (args->len > 1) {
        Err err = {};
        if (!file_write(a, args->items[1], S(""), 0644, &err)) die("%.*s", STR_ARG(err.msg));
        sleep_ms(1000);
    }
    printf("%.*s\n", STR_ARG(args->items[0]));
    return 0;
}

static Flow start(const char *name) {
    it_fix_env();
    Flow f = {.a = arena_new()};
    f.dir = it_scratch(f.a, name);
    f.store.root = path_join(f.a, f.dir, S("sims"));
    f.server = it_serve(f.a, it_fixtures(f.a));
    f.machine = (Machine){.glibc = S("2.44"), .kernel = S("7.3.10"), .cpu_level = 3};
    f.entry = (Simulator){.id = S("fake"), .name = S("Fake"), .version = S("1"), .approx_size_mb = 1};
    list_push(f.a, &f.entry.platforms, str_from(host_platform()));
    list_push(f.a, &f.entry.specs, S("fix-base"));
    f.entry.check.program = self_exe(f.a);
    list_push(f.a, &f.entry.check.args, S("--process"));
    list_push(f.a, &f.entry.check.args, S("checks"));
    list_push(f.a, &f.entry.check.args, S("ready"));
    f.entry.check.expect = S("ready");
    return f;
}

static void finish(Flow *f) {
    it_stop(f->server);
    arena_free(f->a);
}

// The lock of the four fixture packages, fetched the way `how` says.
static Lockfile locked(Flow *f, const char *how) {
    Lockfile l = {.id = S("fake"), .specs = f->entry.specs, .pypi = f->entry.pypi};
    for (size_t i = 0; i < COUNT_OF(STEMS); i++) {
        Package p;
        it_package(f->a, STEMS[i], it_url(f->a, f->server, how), &p);
        list_push(f->a, &l.packages, p);
    }
    return l;
}

typedef struct Watch {
    Mutex mutex;
    SimProgress last;
    int calls, phases;
    bool backwards;
} Watch;

static void on_progress(void *ctx, const SimProgress *p) {
    Watch *w = ctx;
    lock(&w->mutex);
    w->calls++;
    w->phases |= 1 << p->phase;
    if (w->calls > 1 && p->phase < w->last.phase) w->backwards = true;
    w->last = *p;
    w->last.started_at = w->last.updated_at = STR_NONE;
    unlock(&w->mutex);
}

static bool install(Flow *f, const Lockfile *l, bool force, Watch *watch, Cancel *cancel, SimReceipt *out, Err *err) {
    *err = (Err){};
    SimReceipt unused;
    return sim_install_lockfile(f->a, &f->store, &f->entry, l, &f->machine, force, watch ? on_progress : nullptr, watch,
                                cancel, out ? out : &unused, err);
}

static SimState state(Flow *f) {
    SimStatus s;
    sim_status(f->a, &f->store, &f->entry, &s);
    return s.status;
}

static bool there(Flow *f, const char *rel) { return file_exists(path_join(f->a, f->store.root, str_from(rel))); }

static void said(const Err *err, int kind, const char *part) {
    CHECK_INT(err->kind, kind);
    if (!str_has(err->msg, str_from(part))) CHECK_FAILED("`%s` not in: %.*s", part, STR_ARG(err->msg));
    test_checks++;
}

TEST(an_install_from_start_to_end) {
    Flow f = start("flow");
    Lockfile l = locked(&f, "ok");
    Watch watch = {.mutex = MUTEX_INIT};
    SimReceipt receipt = {};
    Err err;
    if (!install(&f, &l, false, &watch, nullptr, &receipt, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
    CHECK_STR(receipt.id, S("fake"));
    CHECK_STR(receipt.catalog_version, S("1"));
    CHECK_STR(receipt.check_output, S("ready\n"));
    REQUIRE(receipt.packages.len == COUNT_OF(STEMS));
    for (size_t i = 0; i < COUNT_OF(STEMS); i++) {
        CHECK_STR(receipt.packages.items[i].name, l.packages.items[i].name);
        CHECK_STR(receipt.packages.items[i].sha256, l.packages.items[i].sha256);
    }
    CHECK(receipt.size_bytes > 0);
    CHECK_INT(it_requests(f.server), 4);

    uint64_t total = 0;
    list_for(Package, p, &l.packages) total += p->size;
    CHECK(watch.calls >= 3);
    CHECK(!watch.backwards);
    CHECK_INT(watch.last.phase, PHASE_CHECKING);
    CHECK_INT(watch.last.packages_total, 4);
    CHECK_INT(watch.last.packages_done, 4);
    CHECK_INT(watch.last.bytes_total, total);
    CHECK_INT(watch.last.bytes_done, total);
    CHECK_INT(watch.last.pid, getpid());
    CHECK(watch.phases & 1 << PHASE_RESOLVING && watch.phases & 1 << PHASE_DOWNLOADING);
    CHECK(!(watch.phases & (1 << PHASE_PYPI | 1 << PHASE_BUILDING)));

    CHECK_INT(state(&f), SIM_STATE_INSTALLED);
    CHECK(there(&f, "envs/fake/.physical-sim.json"));
    CHECK(there(&f, "envs/fake/conda-meta/fix-base-1.0-h0_0.json"));
    CHECK(!there(&f, "progress/fake.json"));
    LastInstall last;
    REQUIRE(sim_last_install(f.a, &f.store, S("fake"), &last));
    CHECK_INT(last.outcome, INSTALL_INSTALLED);
    CHECK(!str_is_some(last.error));

    StrMap env;
    REQUIRE(sim_activated_env(f.a, sim_env_dir(f.a, &f.store, S("fake")), &env, &err));
    CHECK_STR(strmap_get(&env, S("CONDA_PREFIX")), native_path(f.a, sim_env_dir(f.a, &f.store, S("fake"))));
    CHECK(str_has(strmap_get(&env, S("PATH")), env_path(f.a, sim_env_dir(f.a, &f.store, S("fake")))));

    CHECK(!install(&f, &l, false, nullptr, nullptr, nullptr, &err));
    said(&err, SIM_ALREADY_INSTALLED, "already installed");
    // Again by force: everything is in the cache.
    watch = (Watch){.mutex = MUTEX_INIT};
    CHECK(install(&f, &l, true, &watch, nullptr, nullptr, &err));
    CHECK_INT(it_requests(f.server), 4);
    CHECK_INT(watch.last.bytes_done, total);

    Str output = S("");
    CHECK(sim_verify(f.a, &f.store, &f.entry, &output, &err));
    CHECK_STR(output, S("ready\n"));

    uint64_t would = sim_uninstall_frees(f.a, &f.store, S("fake")), freed = 0;
    CHECK(would > 0);
    CHECK(sim_uninstall(f.a, &f.store, &f.entry, &freed, &err));
    CHECK_INT(freed, would);
    CHECK_INT(state(&f), SIM_STATE_NOT_INSTALLED);
    err = (Err){};
    CHECK(!sim_uninstall(f.a, &f.store, &f.entry, &freed, &err));
    said(&err, SIM_NOT_INSTALLED, "is not installed");
    CHECK(!sim_verify(f.a, &f.store, &f.entry, &output, &err));
    said(&err, SIM_NOT_INSTALLED, "is not installed");

    CHECK(sim_gc(f.a, &f.store, &freed, &err));
    CHECK(freed > total / 2);
    StrList names = {};
    CHECK(list_dir(f.a, path_join(f.a, f.store.root, S("pkgs")), &names, &err));
    CHECK_INT(names.len, 0);
    finish(&f);
}

TEST(refused_before_anything_is_downloaded) {
    Flow f = start("flow-refused");
    Lockfile l = locked(&f, "ok");
    Err err;
    Flow other = f;

    other.entry.platforms = (StrList){};
    list_push(f.a, &other.entry.platforms, S("linux-aarch64"));
    CHECK(!install(&other, &l, false, nullptr, nullptr, nullptr, &err));
    said(&err, SIM_PLATFORM, "cannot run `fake`");

    other = f;
    other.entry.approx_size_mb = UINT64_MAX / 4;
    CHECK(!install(&other, &l, false, nullptr, nullptr, nullptr, &err));
    said(&err, SIM_NO_DISK, "Not enough disk space");

    other = f;
    other.entry.specs = (StrList){};
    list_push(f.a, &other.entry.specs, S("something-else"));
    CHECK(!install(&other, &l, false, nullptr, nullptr, nullptr, &err));
    said(&err, SIM_CATALOG, "does not match its specs");

    Lockfile cuda = locked(&f, "ok");
    list_push(f.a, &cuda.packages.items[0].depends, S("__cuda >=12"));
    CHECK(!install(&f, &cuda, false, nullptr, nullptr, nullptr, &err));
    said(&err, SIM_PLATFORM, "an NVIDIA GPU");

    CHECK_INT(it_requests(f.server), 0);
    CHECK_INT(state(&f), SIM_STATE_NOT_INSTALLED);
    CHECK(!there(&f, "installs/fake.json"));

    // An entry without a lockfile, and one whose lockfile this machine cannot run.
    SimReceipt receipt;
    err = (Err){};
    CHECK(!sim_install(f.a, &f.store, &f.entry, false, nullptr, nullptr, nullptr, &receipt, &err));
    said(&err, SIM_CATALOG, "has no lockfile");
    finish(&f);
}

TEST(downloads_that_go_wrong) {
    Flow f = start("flow-downloads");
    Err err;
    Lockfile wrong = locked(&f, "wrong");
    CHECK(!install(&f, &wrong, false, nullptr, nullptr, nullptr, &err));
    said(&err, SIM_DOWNLOAD, "has SHA-256");
    CHECK_INT(state(&f), SIM_STATE_NOT_INSTALLED);
    LastInstall last;
    REQUIRE(sim_last_install(f.a, &f.store, S("fake"), &last));
    CHECK_INT(last.outcome, INSTALL_FAILED);
    CHECK_STR(last.error, err.msg);
    CHECK(!there(&f, "progress/fake.json"));
    CHECK(!there(&f, "envs/fake/.physical-sim.json"));

    Lockfile broken = locked(&f, "break");
    if (!install(&f, &broken, false, nullptr, nullptr, nullptr, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
    CHECK_INT(state(&f), SIM_STATE_INSTALLED);
    finish(&f);
}

TEST(a_failed_check_leaves_a_broken_engine) {
    Flow f = start("flow-check");
    Lockfile l = locked(&f, "ok");
    f.entry.check.expect = S("never printed");
    Err err;
    CHECK(!install(&f, &l, false, nullptr, nullptr, nullptr, &err));
    said(&err, SIM_CHECK_FAILED, "ready");
    CHECK_INT(state(&f), SIM_STATE_BROKEN);
    Str output;
    err = (Err){};
    CHECK(!sim_verify(f.a, &f.store, &f.entry, &output, &err));
    said(&err, SIM_BROKEN, "is broken");
    LastInstall last;
    REQUIRE(sim_last_install(f.a, &f.store, S("fake"), &last));
    CHECK_INT(last.outcome, INSTALL_FAILED);
    // A broken one is installed again without force.
    f.entry.check.expect = S("ready");
    CHECK(install(&f, &l, false, nullptr, nullptr, nullptr, &err));
    CHECK_INT(state(&f), SIM_STATE_INSTALLED);
    finish(&f);
}

typedef struct Background {
    Flow flow;
    Lockfile lock;
    Cancel *cancel;
    bool ok;
    Err err;
} Background;

static void in_background(void *arg) {
    Background *b = arg;
    b->ok = install(&b->flow, &b->lock, false, nullptr, b->cancel, nullptr, &b->err);
}

static bool appears(Str path) {
    for (int i = 0; i < 500; i++) {
        if (file_exists(path)) return true;
        sleep_ms(10);
    }
    return false;
}

// While an install is at work, nothing else may touch its engine or the cache.
static void all_busy(Flow *f, const Lockfile *l) {
    Err err = {};
    uint64_t freed = 0;
    CHECK(!sim_gc(f->a, &f->store, &freed, &err));
    said(&err, SIM_BUSY, "cache cannot be cleaned yet");
    err = (Err){};
    CHECK(!sim_uninstall(f->a, &f->store, &f->entry, &freed, &err));
    said(&err, SIM_BUSY, "`fake`");
    err = (Err){};
    Str output;
    CHECK(!sim_verify(f->a, &f->store, &f->entry, &output, &err));
    said(&err, SIM_BUSY, "being installed or uninstalled");
    CHECK(!install(f, l, true, nullptr, nullptr, nullptr, &err));
    said(&err, SIM_BUSY, "cannot be installed now");
    CHECK_INT(state(f), SIM_STATE_INSTALLING);
}

TEST(busy_while_checking) {
    Flow f = start("flow-busy");
    Str mark = path_join(f.a, f.dir, S("checking"));
    list_push(f.a, &f.entry.check.args, mark);
    Background b = {.flow = f, .lock = locked(&f, "ok")};
    b.flow.a = arena_new();
    Thread *t = thread_start("install", in_background, &b);
    CHECK(appears(mark));
    all_busy(&f, &b.lock);
    thread_join(t);
    if (!b.ok) CHECK_FAILED("%.*s", STR_ARG(b.err.msg));
    CHECK_INT(state(&f), SIM_STATE_INSTALLED);
    arena_free(b.flow.a);
    finish(&f);
}

TEST(cancel_stops_an_install) {
    Flow f = start("flow-cancel");
    Background b = {.flow = f, .lock = locked(&f, "stall"), .cancel = cancel_new()};
    b.flow.a = arena_new();
    Thread *t = thread_start("install", in_background, &b);
    CHECK(appears(path_join(f.a, f.store.root, S("progress/fake.json"))));
    sleep_ms(200);
    Lockfile l = locked(&f, "ok");
    all_busy(&f, &l);
    int64_t before = mono_ms();
    cancel_fire(b.cancel);
    thread_join(t);
    CHECK(mono_ms() - before < 3000);
    CHECK(!b.ok);
    CHECK(str_has(b.err.msg, S("The install of `fake` was cancelled.")));
    LastInstall last;
    REQUIRE(sim_last_install(f.a, &f.store, S("fake"), &last));
    CHECK_INT(last.outcome, INSTALL_FAILED);
    CHECK(str_has(last.error, S("was cancelled")));
    CHECK(!there(&f, "progress/fake.json"));
    StrList names = {};
    Err err = {};
    CHECK(list_dir(f.a, path_join(f.a, f.store.root, S("pkgs")), &names, &err));
    list_for(Str, n, &names) CHECK(!str_has(*n, S(".part-")));
    cancel_unref(b.cancel);
    arena_free(b.flow.a);
    finish(&f);
}

// ---- the installs a server keeps ------------------------------------------------------------------------------------

// Holding the cache gate keeps a real entry's install waiting before it does anything, so nothing is downloaded.
TEST(a_second_call_attaches_to_the_install_in_flight) {
    Flow f = start("flow-attach");
    Err err = {};
    Catalog catalog;
    REQUIRE(catalog_builtin(f.a, &catalog, &err));
    const Simulator *calculix = catalog_get(&catalog, S("calculix"));
    REQUIRE(calculix != nullptr);
    REQUIRE(sim_store_prepare(f.a, &f.store, &err));
    int gate;
    REQUIRE(cache_gate(f.a, &f.store, true, nullptr, &gate, &err) == LOCK_TAKEN);

    SimInstalls *installs = sim_installs_new();
    SimJob job = {};
    CHECK(!sim_installs_peek(installs, f.a, S("calculix"), &job));
    sim_installs_run(installs, f.a, &f.store, calculix, false, 0, nullptr, &job);
    CHECK(!job.ended);
    sim_installs_run(installs, f.a, &f.store, calculix, false, 200, nullptr, &job);
    CHECK(!job.ended);
    CHECK(job.took_ms >= 200); // the same job, not a new one
    Cancel *cancel = cancel_new();
    cancel_fire(cancel);
    int64_t before = mono_ms();
    sim_installs_run(installs, f.a, &f.store, calculix, false, -1, cancel, &job);
    CHECK(mono_ms() - before < 1000);
    CHECK(!job.ended);
    REQUIRE(sim_installs_peek(installs, f.a, S("calculix"), &job));
    CHECK(!job.ended);
    before = mono_ms();
    sim_installs_free(installs); // cancels and waits
    CHECK(mono_ms() - before < 2000);

    // One that ends: the next call starts another.
    installs = sim_installs_new();
    Simulator unknown = f.entry;
    for (int i = 0; i < 2; i++) {
        sim_installs_run(installs, f.a, &f.store, &unknown, false, -1, nullptr, &job);
        CHECK(job.ended);
        CHECK(!job.ok);
        CHECK_INT(job.error.kind, SIM_CATALOG);
        CHECK(job.progress == nullptr);
    }
    REQUIRE(sim_installs_peek(installs, f.a, S("fake"), &job));
    CHECK(job.ended && !job.ok);
    sim_installs_free(installs);
    sim_installs_free(nullptr);
    close(gate);
    cancel_unref(cancel);
    finish(&f);
}

TEST_MAIN
