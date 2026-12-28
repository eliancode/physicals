// An install, in the order tests/golden/sims/README.md gives: locks, disk, download and link the lockfile's
// packages, then wheels and a source build, the smoke check, and the receipt last. A failed install leaves an
// environment without a receipt, which reads as broken, and every attempt is written to installs/<id>.json.
#include "sims/parts.h"

#include <unistd.h>

#define COMPONENT "sims"
#define PROGRESS_INTERVAL_MS 500
#define DOWNLOADS 8

// ---- progress -------------------------------------------------------------------------------------------------------

typedef struct Tracker {
    Mutex mutex; // guards the rest
    Str path;
    SimProgressFn fn;
    void *ctx;
    SimProgress progress;
    int64_t bytes;   // downloaded; an attempt thrown away is taken off again
    int64_t written; // mono_ms of the last write, 0: none
} Tracker;

// Writes the progress file and tells the caller, at most twice a second unless forced. The mutex is held.
static void report(Tracker *t, bool force) {
    int64_t now = mono_ms();
    if (!force && t->written && now - t->written < PROGRESS_INTERVAL_MS) return;
    t->written = now;
    Arena *a = arena_new();
    t->progress.bytes_done = t->bytes > 0 ? (uint64_t)t->bytes : 0;
    t->progress.updated_at = time_rfc3339(a, now_ms(), true);
    Err why = {};
    // A progress file that cannot be written must not fail the install; the status just shows less.
    if (!sim_write_atomic(a, t->path, type_to_text(a, &T_SIM_PROGRESS, &t->progress), &why))
        log_warn("cannot write the install progress: %.*s", STR_ARG(why.msg));
    if (t->fn) t->fn(t->ctx, &t->progress);
    arena_free(a);
}

static void enter(Tracker *t, SimPhase phase) {
    lock(&t->mutex);
    t->progress.phase = phase;
    report(t, true);
    unlock(&t->mutex);
}

static void count(Tracker *t, uint64_t done, uint64_t total, bool force) {
    lock(&t->mutex);
    t->progress.packages_done = done;
    t->progress.packages_total = total;
    report(t, force);
    unlock(&t->mutex);
}

static void add_bytes(void *ctx, int64_t delta) {
    Tracker *t = ctx;
    lock(&t->mutex);
    t->bytes += delta;
    report(t, false);
    unlock(&t->mutex);
}

static void package_linked(void *ctx) {
    Tracker *t = ctx;
    lock(&t->mutex);
    t->progress.phase = PHASE_LINKING;
    t->progress.packages_done++;
    report(t, false);
    unlock(&t->mutex);
}

// ---- conda ----------------------------------------------------------------------------------------------------------

typedef struct Downloads {
    const PackageList *packages;
    size_t *order; // largest first
    Str pkgs;
    Tracker *tracker;
} Downloads;

static bool download_one(void *ctx, size_t index, Arena *a, HttpClient *client, Cancel *stop, Err *err) {
    Downloads *d = ctx;
    const Package *p = &d->packages->items[d->order[index]];
    return cache_fetch(a, client, d->pkgs, p, (Meter){add_bytes, d->tracker}, stop, err);
}

typedef struct Sized {
    uint64_t size;
    size_t index;
} Sized;

static int largest_first(const void *x, const void *y) {
    const Sized *a = x, *b = y;
    if (a->size != b->size) return a->size > b->size ? -1 : 1;
    return a->index < b->index ? -1 : a->index > b->index;
}

typedef struct Install {
    Arena *a;
    const SimStore *s;
    const Simulator *e;
    const Lockfile *lock;
    Str env;
    Tracker tracker;
    Cancel *cancel;
    SimPackageList packages; // of the receipt
} Install;

static bool conda_packages(Install *in, Err *err) {
    Arena *a = in->a;
    const PackageList *packages = &in->lock->packages;
    Sized *sized = NEW_N(a, Sized, packages->len);
    uint64_t total = 0;
    for (size_t i = 0; i < packages->len; i++) {
        sized[i] = (Sized){packages->items[i].size, i};
        total += packages->items[i].size;
    }
    if (packages->len) qsort(sized, packages->len, sizeof *sized, largest_first);
    Downloads d = {.packages = packages, .pkgs = sim_pkgs_dir(a, in->s), .tracker = &in->tracker};
    d.order = NEW_N(a, size_t, packages->len);
    for (size_t i = 0; i < packages->len; i++) d.order[i] = sized[i].index;
    lock(&in->tracker.mutex);
    in->tracker.progress.bytes_total = total;
    in->tracker.progress.phase = PHASE_DOWNLOADING;
    in->tracker.progress.packages_total = packages->len;
    report(&in->tracker, true);
    unlock(&in->tracker.mutex);
    Err why = {};
    if (!jobs_run(a, packages->len, DOWNLOADS, download_one, &d, in->cancel, &why) ||
        !link_environment(a, d.pkgs, packages, in->env, package_linked, &in->tracker, in->cancel, &why)) {
        if (why.kind != SIM_DOWNLOAD) {
            if (err) *err = why;
            return false;
        }
        return err_download(a, err, why.msg);
    }
    list_for(Package, p, packages)
        list_push(a, &in->packages, (SimPackage){p->name, p->version, p->build, p->url, p->sha256});
    return true;
}

// ---- wheels ---------------------------------------------------------------------------------------------------------

static bool fetch_wheel(Install *in, HttpClient *client, const Wheel *w, Str path, Err *err) {
    Download d = {.url = w->url, .sha256 = w->sha256, .size = w->size, .dest = path};
    Str got;
    Err why = {};
    if (fetch_file(in->a, client, &d, (Meter){}, in->cancel, &got, &why)) return true;
    if (!str_is_some(got)) return err_pypi(in->a, err, why.msg);
    return err_pypi(in->a, err,
                    str_fmt(in->a, "%.*s has SHA-256 %.*s, but PyPI lists %.*s; nothing was installed from it",
                            STR_ARG(w->url), STR_ARG(got), STR_ARG(w->sha256)));
}

static bool wheels(Install *in, const StrMap *env, Err *err) {
    Arena *a = in->a;
    const WheelList *list = &in->lock->wheels;
    enter(&in->tracker, PHASE_PYPI);
    count(&in->tracker, 0, 0, true);
    Schemes schemes;
    if (!python_schemes(a, in->env, env, in->cancel, &schemes, err)) return false;
    Str dir = path_join(a, sim_pkgs_dir(a, in->s), S("pypi"));
    Err why = {};
    if (!make_dirs(a, dir, 0777, &why)) return err_io_at(a, err, dir, why.kind);
    count(&in->tracker, 0, list->len, true);
    HttpClient *client = http_client_new();
    bool ok = true;
    for (size_t i = 0; ok && i < list->len; i++) {
        const Wheel *w = &list->items[i];
        Str path = path_join(a, dir, w->filename);
        ok = fetch_wheel(in, client, w, path, err) && wheel_install(a, path, w->name, &schemes, in->env, err);
        if (ok) {
            list_push(a, &in->packages, (SimPackage){w->name, w->version, S("pypi"), w->url, w->sha256});
            count(&in->tracker, i + 1, list->len, true);
        }
    }
    http_client_free(client);
    return ok;
}

// ---- the steps ------------------------------------------------------------------------------------------------------

static bool steps(Install *in, SimReceipt *out, Err *err) {
    Arena *a = in->a;
    const Simulator *e = in->e;
    if (!conda_packages(in, err)) return false;
    if (in->lock->wheels.len || e->source) {
        StrMap env;
        if (!sim_activated_env(a, in->env, &env, err)) return false;
        if (in->lock->wheels.len && !wheels(in, &env, err)) return false;
        if (e->source) {
            enter(&in->tracker, PHASE_BUILDING);
            SimPackage line;
            if (!source_build(a, in->s, e, in->env, &env, in->cancel, &line, err)) return false;
            list_push(a, &in->packages, line);
        }
    }
    enter(&in->tracker, PHASE_CHECKING);
    Str output;
    if (!sim_run_check(a, in->env, e, in->cancel, &output, err)) return false;
    SimReceipt r = {.id = e->id,
                    .catalog_version = e->version,
                    .specs = e->specs,
                    .packages = in->packages,
                    .installed_at = time_rfc3339(a, now_ms(), true),
                    .check_output = truncate_output(output)};
    tree_sizes(a, in->env, &r.size_bytes, &r.exclusive_bytes);
    if (cancel_fired(in->cancel)) return fail(a, err, SIM_OTHER, "cancelled");
    if (!sim_receipt_write(a, sim_receipt_path(a, in->s, e->id), &r, err)) return false;
    *out = r;
    return true;
}

// The lock is held, and from here on the attempt is recorded whatever its outcome, so that a failure can still be
// read after the call that started it has returned.
static bool recorded(Install *in, SimReceipt *out, Err *err) {
    Arena *a = in->a;
    Str id = in->e->id;
    Str started = time_rfc3339(a, now_ms(), true);
    Err why = {}, removing = {};
    bool ok = remove_tree(a, in->env, &removing) || err_io_at(a, &why, in->env, removing.kind);
    if (ok) {
        in->tracker.progress = (SimProgress){
            .phase = PHASE_RESOLVING, .started_at = started, .updated_at = started, .pid = (uint32_t)getpid()};
        lock(&in->tracker.mutex);
        report(&in->tracker, true);
        unlock(&in->tracker.mutex);
        ok = steps(in, out, &why);
    }
    unlink(str_c(a, in->tracker.path));
    if (!ok && cancel_fired(in->cancel))
        fail(a, &why, SIM_OTHER,
             "The install of `%.*s` was cancelled. Call `install_simulator` to start it again; downloads already made "
             "are kept in the cache.",
             STR_ARG(id));
    LastInstall record = {.started_at = started,
                          .ended_at = time_rfc3339(a, now_ms(), true),
                          .outcome = ok ? INSTALL_INSTALLED : INSTALL_FAILED,
                          .error = ok ? STR_NONE : why.msg,
                          .pid = (uint32_t)getpid()};
    Err writing = {};
    if (!sim_last_install_write(a, in->s, id, &record, &writing))
        log_warn("cannot record the outcome of the install of %.*s: %.*s", STR_ARG(id), STR_ARG(writing.msg));
    if (!ok && err) *err = why;
    return ok;
}

// What must hold before anything is deleted or downloaded.
static bool can_install(Install *in, const Machine *machine, bool force, Err *err) {
    Arena *a = in->a;
    const Simulator *e = in->e;
    SimStatus status;
    sim_status(a, in->s, e, &status);
    if (status.status == SIM_STATE_INSTALLED && !force) return err_already_installed(a, err, e->id);
    StrList const *mine[] = {&e->specs, &e->pypi}, *locked[] = {&in->lock->specs, &in->lock->pypi};
    for (size_t k = 0; k < COUNT_OF(mine); k++) {
        bool same = mine[k]->len == locked[k]->len;
        for (size_t i = 0; same && i < mine[k]->len; i++) same = str_eq(mine[k]->items[i], locked[k]->items[i]);
        if (!same)
            return err_catalog(a, err,
                               str_fmt(a,
                                       "the lockfile of `%.*s` does not match its specs; write "
                                       "src/sims/locks/%.*s.json again",
                                       STR_ARG(e->id), STR_ARG(e->id)));
    }
    if (!lockfile_check_machine(a, in->lock, machine, err)) return false;
    uint64_t free_bytes = 0, needed_mb = e->approx_size_mb * 2;
    if (!disk_free(in->s->root, &free_bytes)) return err_io_at(a, err, in->s->root, 0);
    if (free_bytes >> 20 < needed_mb) return err_no_disk(a, err, needed_mb, free_bytes >> 20);
    return true;
}

static bool platform_supported(Arena *a, const Simulator *e, Err *err) {
    const char *platform = host_platform();
    Str name = str_from(platform ? platform : "unknown");
    return strlist_has(&e->platforms, name) || err_platform(a, err, e->id, name, &e->platforms);
}

bool sim_install_lockfile(Arena *a, const SimStore *s, const Simulator *e, const Lockfile *locked_file,
                          const Machine *machine, bool force, SimProgressFn fn, void *ctx, Cancel *cancel,
                          SimReceipt *out, Err *err) {
    if (!platform_supported(a, e, err) || !sim_store_prepare(a, s, err)) return false;
    int gate, held;
    if (cache_gate(a, s, false, cancel, &gate, err) != LOCK_TAKEN) return false;
    LockResult got = sim_lock(a, s, e->id, true, &held, err);
    if (got != LOCK_TAKEN) {
        close(gate);
        if (got == LOCK_BUSY)
            return err_busy(a, err, e->id,
                            S("being installed or used by a run, so it cannot be installed now; wait for that to "
                              "finish, or cancel the run with `cancel_simulation`"));
        return false;
    }
    Install in = {.a = a,
                  .s = s,
                  .e = e,
                  .lock = locked_file,
                  .env = sim_env_dir(a, s, e->id),
                  .cancel = cancel,
                  .tracker = {.path = sim_progress_path(a, s, e->id), .fn = fn, .ctx = ctx}};
    mutex_init(&in.tracker.mutex);
    // We hold the lock, so a progress file is left over from an install that was killed.
    unlink(str_c(a, in.tracker.path));
    bool ok = can_install(&in, machine, force, err) && recorded(&in, out, err);
    pthread_mutex_destroy(&in.tracker.mutex);
    close(held);
    close(gate);
    return ok;
}

bool sim_install(Arena *a, const SimStore *s, const Simulator *e, bool force, SimProgressFn fn, void *ctx,
                 Cancel *cancel, SimReceipt *out, Err *err) {
    if (!platform_supported(a, e, err)) return false;
    Machine machine;
    machine_detect(a, &machine);
    Lockfile locked_file;
    if (!lockfile_select(a, e->id, &machine, &locked_file, err)) return false;
    return sim_install_lockfile(a, s, e, &locked_file, &machine, force, fn, ctx, cancel, out, err);
}
