// What removes files: uninstalling an engine and emptying the package cache, and the check that runs an installed one
// again. Installs take the cache gate (a lock on the locks folder) shared, and cleaning takes it exclusively, with
// the lock of every engine: the cache is never emptied under an install or a run.
#include "sims/parts.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#define GATE_RETRY_MS 100

LockResult cache_gate(Arena *a, const SimStore *s, bool exclusive, Cancel *cancel, int *fd, Err *err) {
    *fd = -1;
    Str dir = path_join(a, s->root, S("locks"));
    Err why = {};
    if (!make_dirs(a, dir, 0777, &why)) {
        err_io_at(a, err, dir, why.kind);
        return LOCK_FAILED;
    }
#ifdef _WIN32 // which cannot lock a folder
    int gate = open(str_c(a, path_join(a, dir, S("cache.gate"))), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
#else
    // The folder itself is the lock, so that the store holds no other files than before.
    int gate = open(str_c(a, dir), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
    if (gate < 0) {
        err_io_at(a, err, dir, errno);
        return LOCK_FAILED;
    }
    int64_t deadline = mono_ms() + GATE_RETRY_MS;
    for (;;) {
        if (flock(gate, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) {
            *fd = gate;
            return LOCK_TAKEN;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
            err_io_at(a, err, dir, errno);
            close(gate);
            return LOCK_FAILED;
        }
        if (exclusive && mono_ms() >= deadline) break;
        if (cancel_fired(cancel)) {
            close(gate);
            fail(a, err, SIM_OTHER, "waiting for the package cache was cancelled");
            return LOCK_FAILED;
        }
        sleep_ms(exclusive ? 5 : 50);
    }
    close(gate);
    return LOCK_BUSY;
}

// ---- uninstall and verify -------------------------------------------------------------------------------------------

uint64_t sim_uninstall_frees(Arena *a, const SimStore *s, Str id) {
    uint64_t bytes, exclusive;
    tree_sizes(a, sim_env_dir(a, s, id), &bytes, &exclusive);
    return exclusive;
}

bool sim_uninstall(Arena *a, const SimStore *s, const Simulator *e, uint64_t *freed, Err *err) {
    int fd;
    LockResult locked = sim_lock(a, s, e->id, true, &fd, err);
    if (locked == LOCK_BUSY)
        return err_busy(a, err, e->id,
                        S("in use by a run or an install; cancel it first (`cancel_simulation` for a run) or wait for "
                          "it to end"));
    if (locked != LOCK_TAKEN) return false;
    Str env = sim_env_dir(a, s, e->id);
    Err why = {};
    bool ok = file_exists(env) || dir_exists(env) || err_not_installed(a, err, e->id, e->approx_size_mb);
    if (ok) {
        *freed = sim_uninstall_frees(a, s, e->id);
        ok = remove_tree(a, env, &why) || err_io_at(a, err, env, why.kind);
    }
    if (ok) unlink(str_c(a, sim_progress_path(a, s, e->id)));
    close(fd);
    return ok;
}

static bool check_installed(Arena *a, const SimStore *s, const Simulator *e, Str *output, Err *err) {
    SimStatus status;
    sim_status(a, s, e, &status);
    switch (status.status) {
    case SIM_STATE_INSTALLED:
    case SIM_STATE_OUTDATED: return sim_run_check(a, sim_env_dir(a, s, e->id), e, nullptr, output, err);
    case SIM_STATE_NOT_INSTALLED: return err_not_installed(a, err, e->id, e->approx_size_mb);
    case SIM_STATE_BROKEN: return err_broken(a, err, e->id, status.broken.reason);
    case SIM_STATE_INSTALLING: break;
    }
    return err_busy(a, err, e->id, S("being installed; verify it once the install has finished"));
}

bool sim_verify(Arena *a, const SimStore *s, const Simulator *e, Str *check_output, Err *err) {
    int fd;
    LockResult locked = sim_lock(a, s, e->id, false, &fd, err);
    if (locked == LOCK_BUSY)
        return err_busy(a, err, e->id, S("being installed or uninstalled; wait for that to finish before verifying"));
    if (locked != LOCK_TAKEN) return false;
    bool ok = check_installed(a, s, e, check_output, err);
    close(fd);
    return ok;
}

// ---- cleaning the cache ---------------------------------------------------------------------------------------------

typedef LIST(int) Locks;

static void release(const Locks *held) { list_for(int, fd, held) close(*fd); }

static bool busy_with(Arena *a, const SimStore *s, Str id, Err *err) {
    if (file_exists(sim_progress_path(a, s, id)))
        return err_busy(a, err, id,
                        S("being installed, so the cache cannot be cleaned yet; wait for the install to finish"));
    return err_busy(a, err, id,
                    S("being used by a run or an install, so the cache cannot be cleaned yet; wait for it to end or "
                      "cancel the run with `cancel_simulation`"));
}

// Takes the lock of every engine that has one. False when one of them is in use.
static bool lock_all(Arena *a, const SimStore *s, Locks *held, Err *err) {
    StrList names;
    Str dir = path_join(a, s->root, S("locks"));
    Err why = {};
    if (!list_dir(a, dir, &names, &why)) return err_io_at(a, err, dir, why.kind);
    list_for(Str, name, &names) {
        if (!str_ends(*name, S(".lock"))) continue;
        Str id = str_sub(*name, 0, name->len - 5);
        int fd;
        LockResult locked = sim_lock(a, s, id, true, &fd, err);
        if (locked == LOCK_BUSY) return busy_with(a, s, id, err);
        if (locked != LOCK_TAKEN) return false;
        list_push(a, held, fd);
    }
    return true;
}

// The bytes whose every link is in the cache: what an environment also links to stays on disk.
static uint64_t cache_bytes_of(Arena *a, Str dir) {
    uint64_t bytes, exclusive;
    tree_sizes(a, dir, &bytes, &exclusive);
    return exclusive;
}

bool sim_gc(Arena *a, const SimStore *s, uint64_t *freed, Err *err) {
    if (!sim_store_prepare(a, s, err)) return false;
    int gate;
    Locks held = {};
    LockResult locked = cache_gate(a, s, true, nullptr, &gate, err);
    if (locked == LOCK_FAILED) return false;
    // With the gate busy an install is running; its engine's lock says which.
    bool ok = lock_all(a, s, &held, err);
    if (ok && locked == LOCK_BUSY)
        ok = fail(a, err, SIM_BUSY,
                  "An install is running, so the cache cannot be cleaned yet; wait for the install to finish.");
    Str dirs[] = {sim_pkgs_dir(a, s), sim_repodata_dir(a, s)};
    uint64_t total = 0;
    for (size_t i = 0; ok && i < COUNT_OF(dirs); i++) total += cache_bytes_of(a, dirs[i]);
    for (size_t i = 0; ok && i < COUNT_OF(dirs); i++) {
        Err why = {};
        ok = remove_tree(a, dirs[i], &why) || err_io_at(a, err, dirs[i], why.kind);
    }
    ok = ok && sim_store_prepare(a, s, err);
    if (ok) *freed = total;
    release(&held);
    if (gate >= 0) close(gate);
    return ok;
}
