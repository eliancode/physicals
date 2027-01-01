#include "test.h"

#include <poll.h>
#include <signal.h>
#include <stdatomic.h>

static bool readable(int fd) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return poll(&p, 1, 0) == 1;
}

typedef struct Shared {
    Mutex m;
    Cond c;
    int value;
    bool blocked_int, blocked_term, blocked_pipe;
    char name[16];
} Shared;

static void worker(void *p) {
    Shared *s = p;
    lock(&s->m);
#ifdef _WIN32 // has no signals to block
    s->blocked_int = s->blocked_term = s->blocked_pipe = true;
#else
    sigset_t mask;
    pthread_sigmask(SIG_SETMASK, nullptr, &mask);
    s->blocked_int = sigismember(&mask, SIGINT);
    s->blocked_term = sigismember(&mask, SIGTERM);
    s->blocked_pipe = sigismember(&mask, SIGPIPE);
#endif
    pthread_getname_np(pthread_self(), s->name, sizeof s->name);
    s->value = 1;
    cond_wake(&s->c);
    unlock(&s->m);
}

TEST(threads) {
    Shared s = {};
    mutex_init(&s.m);
    cond_init(&s.c);
    lock(&s.m);
    int64_t before = mono_ms();
    CHECK(!cond_wait_ms(&s.c, &s.m, 30));
    CHECK(mono_ms() - before >= 29);
    Thread *t = thread_start("a-very-long-thread-name", worker, &s);
    while (!s.value) CHECK(cond_wait_ms(&s.c, &s.m, 5000));
    unlock(&s.m);
    thread_join(t);
    CHECK(s.blocked_int && s.blocked_term && s.blocked_pipe);
    CHECK(str_starts(S("a-very-long-thread-name"), str_from(s.name)) && strlen(s.name) == 15);
#ifndef _WIN32
    sigset_t mask;
    pthread_sigmask(SIG_SETMASK, nullptr, &mask);
    CHECK(!sigismember(&mask, SIGINT));
#endif
}

static void fire_later(void *p) {
    sleep_ms(20);
    cancel_fire(p);
    cancel_unref(p);
}

TEST(cancel) {
    CHECK(!cancel_fired(nullptr));
    CHECK_INT(cancel_fd(nullptr), -1);
    cancel_fire(nullptr);
    cancel_unref(cancel_ref(nullptr));
    CHECK(!cancel_wait(nullptr, 5));

    Cancel *c = cancel_new();
    CHECK(!cancel_wait(c, 0));
    CHECK(!cancel_wait(c, 10));
    CHECK(!readable(cancel_fd(c)));
    Thread *t = thread_start("fire", fire_later, cancel_ref(c));
    CHECK(cancel_wait(c, -1));
    thread_join(t);
    cancel_fire(c);
    CHECK(cancel_fired(c));
    CHECK(cancel_wait(c, -1));
    CHECK(readable(cancel_fd(c)));
    cancel_unref(c);
}

static atomic_int freed;
static void count_free(void *p) { atomic_fetch_add(&freed, 1); }

static Msg *number(int n) {
    Arena *a = arena_new();
    arena_defer(a, count_free, nullptr);
    int *p = NEW(a, int);
    *p = n;
    return msg_new(a, p);
}

static int take(Sub *s) {
    Msg *m;
    if (sub_recv(s, 0, &m, nullptr) != SUB_OK) return -1;
    int n = *(const int *)msg_data(m);
    msg_unref(m);
    return n;
}

TEST(broadcast) {
    atomic_store(&freed, 0);
    Topic *t = topic_new(3);
    topic_send(t, number(0)); // nobody listens
    CHECK_INT(atomic_load(&freed), 1);
    Sub *a = topic_subscribe(t), *b = topic_subscribe(t);
    Msg *m;
    uint64_t missed = 9;
    CHECK_INT(sub_recv(a, 0, &m, &missed), SUB_TIMEOUT);
    CHECK_INT(sub_recv(a, 10, &m, &missed), SUB_TIMEOUT);
    CHECK(!readable(sub_fd(a)));
    topic_send(t, number(1));
    CHECK(readable(sub_fd(a)));
    CHECK_INT(take(a), 1);
    CHECK(!readable(sub_fd(a)));
    for (int i = 2; i <= 6; i++) topic_send(t, number(i));
    // b holds 4 5 6 and lost 1 2 3.
    CHECK_INT(sub_recv(b, 0, &m, &missed), SUB_LAGGED);
    CHECK_INT(missed, 3);
    CHECK(!m);
    CHECK(readable(sub_fd(b)));
    CHECK_INT(take(b), 4);
    topic_free(t);
    CHECK_INT(take(b), 5);
    CHECK_INT(take(b), 6);
    CHECK_INT(sub_recv(b, -1, &m, &missed), SUB_CLOSED);
    CHECK(readable(sub_fd(b)));
    sub_free(b);
    sub_free(a); // with messages still waiting
    CHECK_INT(atomic_load(&freed), 7);
}

enum { SENDERS = 4, EACH = 2000, READERS = 4 };

typedef struct Load {
    Topic *topic;
    Sub *sub;
    uint64_t seen, missed;
} Load;

static void send_many(void *p) {
    for (int i = 0; i < EACH; i++) topic_send(((Load *)p)->topic, number(i));
}

static void receive_all(void *p) {
    Load *l = p;
    for (;;) {
        Msg *m;
        uint64_t missed;
        SubResult r = sub_recv(l->sub, -1, &m, &missed);
        if (r == SUB_CLOSED) break;
        if (r == SUB_LAGGED) l->missed += missed;
        if (r == SUB_OK) {
            l->seen++;
            msg_unref(m);
        }
    }
    sub_free(l->sub);
}

TEST(broadcast_between_threads) {
    atomic_store(&freed, 0);
    Topic *t = topic_new(16);
    Load readers[READERS] = {}, sender = {.topic = t};
    Thread *r[READERS], *s[SENDERS];
    for (int i = 0; i < READERS; i++) {
        readers[i].sub = topic_subscribe(t);
        r[i] = thread_start("reader", receive_all, &readers[i]);
    }
    for (int i = 0; i < SENDERS; i++) s[i] = thread_start("sender", send_many, &sender);
    for (int i = 0; i < SENDERS; i++) thread_join(s[i]);
    topic_free(t);
    for (int i = 0; i < READERS; i++) {
        thread_join(r[i]);
        CHECK_INT(readers[i].seen + readers[i].missed, SENDERS * EACH);
    }
    CHECK_INT(atomic_load(&freed), SENDERS * EACH);
}

TEST_MAIN
