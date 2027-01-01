// udp_ask against a responder on 127.0.0.1. Nothing here broadcasts.
#include "net/net.h"
#include "test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __APPLE__
#define BIG 9000 // it sends nothing larger than net.inet.udp.maxdgram, 9216
#else
#define BIG 60000
#endif
#define QUESTION "{\"id\":0,\"method\":7000}" // tests/golden/cc2/tables/discovery.json

typedef struct Responder {
    int fd;
    uint16_t port;
    Thread *thread;
    Str replies[4];
    size_t reply_count;
    char asked[512];
    ssize_t asked_len;
} Responder;

static void respond(void *arg) {
    Responder *r = arg;
    struct sockaddr_in peer;
    socklen_t len = sizeof peer;
    r->asked_len = recvfrom(r->fd, r->asked, sizeof r->asked, 0, (struct sockaddr *)&peer, &len);
    if (r->asked_len < 0) return;
    for (size_t i = 0; i < r->reply_count; i++)
        sendto(r->fd, r->replies[i].ptr, r->replies[i].len, 0, (struct sockaddr *)&peer, len);
}

static bool responder_start(Responder *r) {
    r->fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof at;
    struct timeval limit = {.tv_sec = 5};
    if (r->fd < 0 || bind(r->fd, (struct sockaddr *)&at, len) != 0 ||
        getsockname(r->fd, (struct sockaddr *)&at, &len) != 0 ||
        setsockopt(r->fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit) != 0)
        return false;
    r->port = ntohs(at.sin_port);
    r->thread = thread_start("responder", respond, r);
    return true;
}

static void responder_stop(Responder *r) {
    thread_join(r->thread);
    close(r->fd);
}

typedef struct Replies {
    size_t count, stop_after;
    size_t lengths[8];
    char first[64], from[64];
} Replies;

static bool collect(void *ctx, Str from_ip, Str data) {
    Replies *r = ctx;
    if (r->count < COUNT_OF(r->lengths)) r->lengths[r->count] = data.len;
    if (r->count == 0) {
        snprintf(r->first, sizeof r->first, "%.*s", (int)MIN(data.len, 60), data.ptr);
        snprintf(r->from, sizeof r->from, "%.*s", STR_ARG(from_ip));
    }
    return ++r->count != r->stop_after;
}

TEST(asks_and_collects_until_the_time_is_over) {
    Arena *a = arena_new();
    char *big = arena_alloc(a, BIG);
    memset(big, 'x', BIG);
    Responder r = {.replies = {S("{\"result\":{}}"), {"", 0}, {big, BIG}}, .reply_count = 3};
    REQUIRE(responder_start(&r));
    Replies got = {};
    Err err = {};
    int64_t start = mono_ms();
    CHECK(udp_ask(a, S("127.0.0.1"), r.port, S(QUESTION), true, 300, collect, &got, &err));
    CHECK(mono_ms() - start >= 290);
    CHECK_INT(got.count, 3);
    CHECK_INT(got.lengths[0], 13);
    CHECK_INT(got.lengths[1], 0);
    CHECK_INT(got.lengths[2], BIG);
    CHECK_STR(str_from(got.first), S("{\"result\":{}}"));
    CHECK_STR(str_from(got.from), S("127.0.0.1"));
    responder_stop(&r);
    CHECK_STR(((Str){r.asked, (size_t)MAX(r.asked_len, 0)}), S(QUESTION));
    arena_free(a);
}

TEST(the_callback_ends_the_wait) {
    Arena *a = arena_new();
    Responder r = {.replies = {S("one"), S("two")}, .reply_count = 2};
    REQUIRE(responder_start(&r));
    Replies got = {.stop_after = 1};
    int64_t start = mono_ms();
    CHECK(udp_ask(a, S("127.0.0.1"), r.port, S(QUESTION), false, 5000, collect, &got, nullptr));
    CHECK(mono_ms() - start < 2000);
    CHECK_INT(got.count, 1);
    responder_stop(&r);
    arena_free(a);
}

TEST(silence_is_not_an_error) {
    Arena *a = arena_new();
    Responder r = {};
    REQUIRE(responder_start(&r));
    Replies got = {};
    CHECK(udp_ask(a, S("127.0.0.1"), r.port, S(QUESTION), false, 100, collect, &got, nullptr));
    CHECK_INT(got.count, 0);
    responder_stop(&r);
    arena_free(a);
}

TEST(a_host_that_cannot_be_resolved) {
    Arena *a = arena_new();
    Err err = {};
    Replies got = {};
    CHECK(!udp_ask(a, S("no-such-host.invalid"), 9, S("x"), false, 100, collect, &got, &err));
    CHECK_INT(err.kind, NET_NAME);
    CHECK(str_has(err.msg, S("cannot resolve no-such-host.invalid")));
    CHECK(!udp_ask(a, S("127.0.0.1\0x"), 9, S("x"), false, 100, collect, &got, &err));
    CHECK_INT(err.kind, NET_NAME);
    // Larger than a datagram can be: the send fails.
    char *huge = arena_alloc(a, 70000);
    CHECK(!udp_ask(a, S("127.0.0.1"), 9, (Str){huge, 70000}, false, 100, collect, &got, &err));
    CHECK(str_has(err.msg, S("cannot send over UDP")));
    arena_free(a);
}

TEST_MAIN
