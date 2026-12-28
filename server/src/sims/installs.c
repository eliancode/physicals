// The installs this server started. Each runs on a thread of its own and goes on after the call that started it, so
// a later call attaches to it. The latest job of each engine is kept until another one replaces it.
#include "sims/internal.h"

typedef struct Job {
    size_t refs;  // the list's and every waiter's; guarded by the mutex of SimInstalls
    Arena *arena; // the thread's while it runs, read-only once it has ended
    SimStore store;
    Simulator entry;
    bool force;
    Thread *thread;
    Cancel *cancel;
    int64_t started;    // mono_ms
    SimReceipt receipt; // written by the thread before `ended`
    Err error;
    Mutex mutex; // guards the fields below
    Cond changed;
    bool ended, ok, has_progress;
    SimProgress progress; // its times point into the two buffers
    char started_at[48], updated_at[48];
    int64_t took_ms;
} Job;

struct SimInstalls {
    Mutex mutex; // guards the list and the reference counts
    LIST(Job *) jobs;
    Arena *arena; // of the list
};

SimInstalls *sim_installs_new(void) {
    SimInstalls *i = xmalloc(sizeof *i);
    mutex_init(&i->mutex);
    i->arena = arena_new();
    return i;
}

static Str copy_time(char *to, size_t size, Str from) {
    size_t n = MIN(from.len, size - 1);
    if (n) memcpy(to, from.ptr, n);
    to[n] = 0;
    return (Str){to, n};
}

static void on_progress(void *ctx, const SimProgress *p) {
    Job *job = ctx;
    lock(&job->mutex);
    job->progress = *p;
    job->progress.started_at = copy_time(job->started_at, sizeof job->started_at, p->started_at);
    job->progress.updated_at = copy_time(job->updated_at, sizeof job->updated_at, p->updated_at);
    job->has_progress = true;
    unlock(&job->mutex);
}

static void run(void *arg) {
    Job *job = arg;
    bool ok = sim_install(job->arena, &job->store, &job->entry, job->force, on_progress, job, job->cancel,
                          &job->receipt, &job->error);
    lock(&job->mutex);
    job->ok = ok;
    job->took_ms = mono_ms() - job->started;
    job->ended = true;
    cond_wake(&job->changed);
    unlock(&job->mutex);
}

static Job *start(const SimStore *s, const Simulator *e, bool force) {
    Job *job = xmalloc(sizeof *job);
    job->refs = 1;
    job->arena = arena_new();
    job->store.root = str_dup(job->arena, s->root);
    type_copy(job->arena, &T_SIMULATOR, &job->entry, e);
    job->force = force;
    job->cancel = cancel_new();
    job->started = mono_ms();
    mutex_init(&job->mutex);
    cond_init(&job->changed);
    job->thread = thread_start("sim-install", run, job);
    return job;
}

// Called without the lock, by whoever let go of the last reference.
static void destroy(Job *job) {
    thread_join(job->thread);
    pthread_cond_destroy(&job->changed);
    pthread_mutex_destroy(&job->mutex);
    cancel_unref(job->cancel);
    arena_free(job->arena);
    free(job);
}

static void release(SimInstalls *i, Job *job) {
    lock(&i->mutex);
    bool last = --job->refs == 0;
    unlock(&i->mutex);
    if (last) destroy(job);
}

static bool ended(Job *job) {
    lock(&job->mutex);
    bool is = job->ended;
    unlock(&job->mutex);
    return is;
}

// The job's state, copied into `a`. The job's mutex is held.
static void snapshot(Arena *a, const Job *job, SimJob *out) {
    *out =
        (SimJob){.ended = job->ended, .ok = job->ok, .took_ms = job->ended ? job->took_ms : mono_ms() - job->started};
    if (job->has_progress) {
        SimProgress *p = NEW(a, SimProgress);
        type_copy(a, &T_SIM_PROGRESS, p, &job->progress);
        out->progress = p;
    }
    if (job->ended && job->ok) type_copy(a, &T_SIM_RECEIPT, &out->receipt, &job->receipt);
    if (job->ended && !job->ok) out->error = (Err){job->error.kind, str_dup(a, job->error.msg)};
}

void sim_installs_run(SimInstalls *i, Arena *a, const SimStore *s, const Simulator *e, bool force, int64_t wait_ms,
                      Cancel *cancel, SimJob *out) {
    Job *job = nullptr, *old = nullptr;
    lock(&i->mutex);
    size_t at = 0;
    while (at < i->jobs.len && !str_eq(i->jobs.items[at]->entry.id, e->id)) at++;
    if (at < i->jobs.len && !ended(i->jobs.items[at])) {
        job = i->jobs.items[at];
    } else {
        job = start(s, e, force);
        if (at < i->jobs.len) {
            old = i->jobs.items[at];
            i->jobs.items[at] = job;
        } else {
            list_push(i->arena, &i->jobs, job);
        }
    }
    job->refs++;
    unlock(&i->mutex);
    if (old) release(i, old);
    int64_t deadline = wait_ms < 0 || wait_ms > INT64_MAX / 2 ? INT64_MAX : mono_ms() + wait_ms;
    lock(&job->mutex);
    // A cancelled caller only stops waiting; the install goes on.
    while (!job->ended && !cancel_fired(cancel)) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) break;
        cond_wait_ms(&job->changed, &job->mutex, MIN(left, (int64_t)50));
    }
    snapshot(a, job, out);
    unlock(&job->mutex);
    release(i, job);
}

bool sim_installs_peek(SimInstalls *i, Arena *a, Str id, SimJob *out) {
    Job *job = nullptr;
    lock(&i->mutex);
    list_for(Job *, j, &i->jobs) if (str_eq((*j)->entry.id, id)) job = *j;
    if (job) job->refs++;
    unlock(&i->mutex);
    if (!job) return false;
    lock(&job->mutex);
    snapshot(a, job, out);
    unlock(&job->mutex);
    release(i, job);
    return true;
}

// Nothing else may use `i` any more.
void sim_installs_free(SimInstalls *i) {
    if (!i) return;
    list_for(Job *, job, &i->jobs) cancel_fire((*job)->cancel);
    list_for(Job *, job, &i->jobs) release(i, *job);
    pthread_mutex_destroy(&i->mutex);
    arena_free(i->arena);
    free(i);
}
