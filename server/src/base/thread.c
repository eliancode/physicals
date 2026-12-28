// Threads, cancellation and broadcast.
#include "base/os.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

// ---- mutexes and conditions -----------------------------------------------------------------------------------------

void mutex_init(Mutex *m) {
    int e = pthread_mutex_init(m, nullptr);
    if (e) die("cannot make a mutex: %s", strerror(e));
}

void cond_init(Cond *c) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    int e = pthread_cond_init(c, &attr);
    pthread_condattr_destroy(&attr);
    if (e) die("cannot make a condition: %s", strerror(e));
}

// The monotonic time `ms` from now. Capped at some thirty years, so that adding cannot overflow.
static struct timespec deadline_after(int64_t ms) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    ms = MIN(ms, (int64_t)1000 * 1000 * 1000 * 1000);
    t.tv_sec += ms / 1000;
    t.tv_nsec += ms % 1000 * 1000000;
    if (t.tv_nsec >= 1000000000) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    return t;
}

bool cond_wait_ms(Cond *c, Mutex *m, int64_t ms) {
    if (ms < 0) {
        pthread_cond_wait(c, m);
        return true;
    }
    struct timespec until = deadline_after(ms);
    return pthread_cond_timedwait(c, m, &until) != ETIMEDOUT;
}

// ---- threads --------------------------------------------------------------------------------------------------------

struct Thread {
    pthread_t id;
};

typedef struct Start {
    void (*fn)(void *);
    void *arg;
    char name[16]; // the kernel's limit
} Start;

static void *run_thread(void *p) {
    Start start = *(Start *)p;
    free(p);
    pthread_setname_np(pthread_self(), start.name);
    start.fn(start.arg);
    return nullptr;
}

Thread *thread_start(const char *name, void (*fn)(void *), void *arg) {
    Thread *t = xmalloc(sizeof *t);
    Start *start = xmalloc(sizeof *start);
    start->fn = fn;
    start->arg = arg;
    snprintf(start->name, sizeof start->name, "%s", name);
    // The new thread inherits the mask. Faults stay unblocked, so that their handlers still run.
    sigset_t all, old;
    sigfillset(&all);
    static const int faults[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGSYS};
    for (size_t i = 0; i < COUNT_OF(faults); i++) sigdelset(&all, faults[i]);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int e = pthread_create(&t->id, nullptr, run_thread, start);
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    if (e) die("cannot start the thread `%s`: %s", name, strerror(e));
    return t;
}

void thread_join(Thread *t) {
    if (!t) return;
    pthread_join(t->id, nullptr);
    free(t);
}

void thread_detach(Thread *t) {
    if (!t) return;
    pthread_detach(t->id);
    free(t);
}

// ---- event descriptors ----------------------------------------------------------------------------------------------

static int event_new(void) {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) die("cannot make an eventfd: %s", strerror(errno));
    return fd;
}

static void event_set(int fd) {
    uint64_t one = 1;
    while (write(fd, &one, sizeof one) < 0 && errno == EINTR) {}
}

static void event_clear(int fd) {
    uint64_t count;
    // Nonblocking, so it is safe under the topic's mutex.
    // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection)
    while (read(fd, &count, sizeof count) < 0 && errno == EINTR) {}
}

// ---- cancellation ---------------------------------------------------------------------------------------------------

struct Cancel {
    atomic_int refs;
    atomic_bool fired;
    int fd; // written once, never read: stays readable
};

Cancel *cancel_new(void) {
    Cancel *c = xmalloc(sizeof *c);
    atomic_init(&c->refs, 1);
    atomic_init(&c->fired, false);
    c->fd = event_new();
    return c;
}

Cancel *cancel_ref(Cancel *c) {
    if (c) atomic_fetch_add(&c->refs, 1);
    return c;
}

void cancel_unref(Cancel *c) {
    if (!c || atomic_fetch_sub(&c->refs, 1) != 1) return;
    close(c->fd);
    free(c);
}

void cancel_fire(Cancel *c) {
    if (c && !atomic_exchange(&c->fired, true)) event_set(c->fd);
}

bool cancel_fired(const Cancel *c) { return c && atomic_load(&c->fired); }

int cancel_fd(const Cancel *c) { return c ? c->fd : -1; }

bool cancel_wait(Cancel *c, int64_t ms) {
    int64_t end = ms < 0 ? -1 : mono_ms() + MIN(ms, INT64_MAX / 2);
    for (;;) {
        if (cancel_fired(c)) return true;
        int64_t left = end < 0 ? -1 : MAX(end - mono_ms(), 0);
        struct pollfd p = {.fd = cancel_fd(c), .events = POLLIN}; // poll ignores a descriptor of -1
        int n = poll(&p, 1, (int)MIN(left, INT32_MAX));
        if (n == 0 && end >= 0 && mono_ms() >= end) return cancel_fired(c);
    }
}

// ---- messages -------------------------------------------------------------------------------------------------------

struct Msg {
    atomic_size_t refs;
    Arena *owned;
    const void *data;
};

Msg *msg_new(Arena *owned, const void *data) {
    Msg *m = xmalloc(sizeof *m);
    atomic_init(&m->refs, 1);
    m->owned = owned;
    m->data = data;
    return m;
}

const void *msg_data(const Msg *m) { return m->data; }

Msg *msg_ref(Msg *m) {
    atomic_fetch_add(&m->refs, 1);
    return m;
}

void msg_unref(Msg *m) {
    if (!m || atomic_fetch_sub(&m->refs, 1) != 1) return;
    arena_free(m->owned);
    free(m);
}

// ---- broadcast ------------------------------------------------------------------------------------------------------

// One mutex per topic guards the topic and all of its subscribers. Nothing waits while holding it, so a slow
// subscriber never holds up a sender.
struct Topic {
    Mutex mutex;
    size_t capacity;
    Sub *subs;
    size_t refs; // the owner and each subscriber
    bool closed;
};

struct Sub {
    Topic *topic;
    Sub *prev, *next;
    Cond cond;
    int fd;     // readable while something is pending
    Msg **ring; // `capacity` slots
    size_t head, count;
    uint64_t missed; // dropped since the last report
};

Topic *topic_new(size_t capacity) {
    Topic *t = xmalloc(sizeof *t);
    mutex_init(&t->mutex);
    t->capacity = MAX(capacity, 1);
    t->refs = 1;
    return t;
}

// Releases one reference; the mutex is held and is unlocked here.
static void topic_release(Topic *t) {
    bool last = --t->refs == 0;
    unlock(&t->mutex);
    if (last) {
        pthread_mutex_destroy(&t->mutex);
        free(t);
    }
}

void topic_send(Topic *t, Msg *m) {
    lock(&t->mutex);
    for (Sub *s = t->subs; s; s = s->next) {
        if (s->count == t->capacity) {
            msg_unref(s->ring[s->head]);
            s->head = (s->head + 1) % t->capacity;
            s->count--;
            s->missed++;
        }
        s->ring[(s->head + s->count) % t->capacity] = msg_ref(m);
        if (s->count++ == 0) {
            event_set(s->fd);
            cond_wake(&s->cond);
        }
    }
    unlock(&t->mutex);
    msg_unref(m);
}

void topic_free(Topic *t) {
    if (!t) return;
    lock(&t->mutex);
    t->closed = true;
    for (Sub *s = t->subs; s; s = s->next) {
        event_set(s->fd);
        cond_wake(&s->cond);
    }
    topic_release(t);
}

Sub *topic_subscribe(Topic *t) {
    Sub *s = xmalloc(sizeof *s);
    s->topic = t;
    s->fd = event_new();
    s->ring = xmalloc(t->capacity * sizeof *s->ring);
    cond_init(&s->cond);
    lock(&t->mutex);
    s->next = t->subs;
    if (t->subs) t->subs->prev = s;
    t->subs = s;
    t->refs++;
    unlock(&t->mutex);
    return s;
}

void sub_free(Sub *s) {
    if (!s) return;
    Topic *t = s->topic;
    lock(&t->mutex);
    if (s->prev)
        s->prev->next = s->next;
    else
        t->subs = s->next;
    if (s->next) s->next->prev = s->prev;
    for (size_t i = 0; i < s->count; i++) msg_unref(s->ring[(s->head + i) % t->capacity]);
    topic_release(t);
    pthread_cond_destroy(&s->cond);
    close(s->fd);
    free(s->ring);
    free(s);
}

int sub_fd(Sub *s) { return s->fd; }

SubResult sub_recv(Sub *s, int64_t timeout_ms, Msg **out, uint64_t *missed) {
    Topic *t = s->topic;
    *out = nullptr;
    if (missed) *missed = 0;
    int64_t end = timeout_ms < 0 ? -1 : mono_ms() + MIN(timeout_ms, INT64_MAX / 2);
    lock(&t->mutex);
    SubResult result = SUB_TIMEOUT;
    for (;;) {
        if (s->missed) {
            if (missed) *missed = s->missed;
            s->missed = 0;
            result = SUB_LAGGED;
        } else if (s->count) {
            *out = s->ring[s->head];
            s->head = (s->head + 1) % t->capacity;
            s->count--;
            result = SUB_OK;
        } else if (t->closed) {
            result = SUB_CLOSED;
        } else {
            int64_t left = end < 0 ? -1 : end - mono_ms();
            if (end >= 0 && left <= 0) break;
            cond_wait_ms(&s->cond, &t->mutex, left);
            continue;
        }
        break;
    }
    if (!s->count && !s->missed && !t->closed) event_clear(s->fd);
    unlock(&t->mutex);
    return result;
}
