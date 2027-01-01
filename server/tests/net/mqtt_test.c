// The MQTT client against a scripted broker on 127.0.0.1, the CC2 goldens and the CC2 fake printer.
#include "base/hash.h"
#include "net/net.h"
#include "test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

// ---- the broker -----------------------------------------------------------------------------------------------------

typedef struct Script {
    Str greeting;         // the answer to CONNECT; none: a plain CONNACK
    size_t greeting_step; // 0: in one piece, else so many bytes at a time
    bool silent, hang_up, no_suback, no_puback, no_pingresp;
    uint8_t suback_code;
} Script;

typedef struct Broker {
    Script script;
    int listener, fd;
    uint16_t port;
    Thread *thread;
    Mutex lock;
    Buf got; // every byte the client sent, under `lock`
} Broker;

static void send_bytes(int fd, Str data, size_t step) {
    for (size_t at = 0; at < data.len;) {
        size_t n = step ? MIN(step, data.len - at) : data.len - at;
        ssize_t sent = send(fd, data.ptr + at, n, MSG_NOSIGNAL);
        if (sent <= 0) return;
        at += (size_t)sent;
        if (step) sleep_ms(1);
    }
}

static void broker_send(Broker *b, Str data, size_t step) {
    lock(&b->lock);
    send_bytes(b->fd, data, step);
    unlock(&b->lock);
}

// The length of the whole packet at the start of `p`, or 0 when it is not all there.
static size_t whole(const uint8_t *p, size_t len, size_t *body_at) {
    size_t length = 0, at = 1;
    for (int shift = 0; shift <= 21; shift += 7) {
        if (at >= len) return 0;
        length |= (size_t)(p[at] & 0x7F) << shift;
        if (!(p[at++] & 0x80)) break;
    }
    *body_at = at;
    return len - at >= length ? at + length : 0;
}

static void answer(Broker *b, const uint8_t *p, size_t body_at) {
    const uint8_t *body = p + body_at;
    if (p[0] == 0x10) {
        if (b->script.silent) return;
        send_bytes(b->fd, b->script.greeting.ptr ? b->script.greeting : S("\x20\x02\x00\x00"), b->script.greeting_step);
        if (b->script.hang_up) shutdown(b->fd, SHUT_RDWR);
    } else if (p[0] == 0x82 && !b->script.no_suback) {
        char ack[5] = {(char)0x90, 3, (char)body[0], (char)body[1], (char)b->script.suback_code};
        send_bytes(b->fd, (Str){ack, 5}, 0);
    } else if (p[0] == 0x32 && !b->script.no_puback) {
        size_t at = 2 + ((size_t)body[0] << 8 | body[1]);
        char ack[4] = {0x40, 2, (char)body[at], (char)body[at + 1]};
        send_bytes(b->fd, (Str){ack, 4}, 0);
    } else if (p[0] == 0xC0 && !b->script.no_pingresp) {
        send_bytes(b->fd, S("\xD0\x00"), 0);
    }
}

static void serve(void *arg) {
    Broker *b = arg;
    int fd = accept(b->listener, nullptr, nullptr);
    if (fd < 0) return;
    lock(&b->lock);
    b->fd = fd;
    unlock(&b->lock);
    char chunk[4096];
    size_t handled = 0;
    for (;;) {
        ssize_t n = recv(fd, chunk, sizeof chunk, 0);
        if (n <= 0) break;
        lock(&b->lock);
        buf_add(&b->got, chunk, (size_t)n);
        size_t used, body_at;
        while ((used = whole((const uint8_t *)b->got.ptr + handled, b->got.len - handled, &body_at))) {
            answer(b, (const uint8_t *)b->got.ptr + handled, body_at);
            handled += used;
        }
        unlock(&b->lock);
    }
}

static int listen_local(uint16_t *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof at;
    if (fd < 0 || bind(fd, (struct sockaddr *)&at, len) != 0 || listen(fd, 4) != 0 ||
        getsockname(fd, (struct sockaddr *)&at, &len) != 0)
        die("cannot listen");
    *port = ntohs(at.sin_port);
    return fd;
}

static Broker *broker_start(Script script) {
    Broker *b = xmalloc(sizeof *b);
    b->script = script;
    b->fd = -1;
    mutex_init(&b->lock);
    b->listener = listen_local(&b->port);
    b->thread = thread_start("broker", serve, b);
    return b;
}

static void broker_hang_up(Broker *b) {
    lock(&b->lock);
    shutdown(b->fd, SHUT_RDWR);
    unlock(&b->lock);
}

static void broker_stop(Broker *b) {
    shutdown(b->listener, SHUT_RDWR);
    broker_hang_up(b);
    thread_join(b->thread);
    close(b->listener);
    if (b->fd >= 0) close(b->fd);
    buf_free(&b->got);
    free(b);
}

// Waits until the client has sent at least `n` bytes and gives a copy of all of them.
static Str broker_got(Broker *b, Arena *a, size_t n) {
    int64_t deadline = mono_ms() + 5000;
    for (;;) {
        lock(&b->lock);
        if (b->got.len >= n || mono_ms() > deadline) break;
        unlock(&b->lock);
        sleep_ms(2);
    }
    Str all = str_dup(a, buf_view(&b->got));
    unlock(&b->lock);
    return all;
}

// ---- what the client reports ----------------------------------------------------------------------------------------

typedef struct Seen {
    Mutex lock;
    Buf messages; // "topic=payload;" under `lock`, as is the rest
    size_t count, bytes;
    int lost;
    char reason[256];
    Mqtt *reply_with; // publish from inside the callback, to see it refused
    int reply_kind;
} Seen;

static void on_message(void *ctx, Str topic, Str payload) {
    Seen *s = ctx;
    lock(&s->lock);
    s->count++;
    s->bytes += payload.len;
    if (s->messages.len < 4000 && payload.len < 1000)
        buf_fmt(&s->messages, "%.*s=%.*s;", STR_ARG(topic), STR_ARG(payload));
    Mqtt *m = s->reply_with;
    unlock(&s->lock);
    if (m) {
        Arena *a = arena_new();
        Err err = {};
        bool ok = mqtt_publish(m, a, S("t"), S("p"), 1, 5000, &err);
        lock(&s->lock);
        s->reply_kind = ok ? -1 : err.kind;
        unlock(&s->lock);
        arena_free(a);
    }
}

static void on_lost(void *ctx, Str reason) {
    Seen *s = ctx;
    lock(&s->lock);
    s->lost++;
    snprintf(s->reason, sizeof s->reason, "%.*s", STR_ARG(reason));
    unlock(&s->lock);
}

static size_t seen_count(Seen *s, size_t want) {
    int64_t deadline = mono_ms() + 5000;
    for (;;) {
        lock(&s->lock);
        size_t n = s->count;
        unlock(&s->lock);
        if (n >= want || mono_ms() > deadline) return n;
        sleep_ms(2);
    }
}

static int seen_lost(Seen *s, int64_t wait_ms) {
    int64_t deadline = mono_ms() + wait_ms;
    for (;;) {
        lock(&s->lock);
        int n = s->lost;
        unlock(&s->lock);
        if (n || mono_ms() > deadline) return n;
        sleep_ms(2);
    }
}

static MqttOptions options(uint16_t port, Seen *seen) {
    return (MqttOptions){.host = S("127.0.0.1"),
                         .port = port,
                         .client_id = S("0cli012345"),
                         .username = S("elegoo"),
                         .password = S("SECRET-7731"),
                         .keep_alive_s = 30,
                         .timeout_ms = 3000,
                         .on_message = on_message,
                         .on_lost = on_lost,
                         .ctx = seen};
}

typedef struct Link {
    Arena *a;
    Broker *b;
    Mqtt *m;
    Seen seen;
} Link;

static bool link_open(Link *l, Script script, uint16_t keep_alive_s, size_t max_packet) {
    *l = (Link){.a = arena_new(), .b = broker_start(script)};
    mutex_init(&l->seen.lock);
    MqttOptions o = options(l->b->port, &l->seen);
    o.keep_alive_s = keep_alive_s;
    o.max_packet = max_packet;
    Err err = {};
    l->m = mqtt_connect(l->a, &o, nullptr, &err);
    if (!l->m) fprintf(stderr, "connect: %.*s\n", STR_ARG(err.msg));
    return l->m;
}

static void link_close(Link *l) {
    mqtt_close(l->m);
    broker_stop(l->b);
    buf_free(&l->seen.messages);
    arena_free(l->a);
}

// A PUBLISH as a broker sends it.
static Str delivery(Arena *a, int qos, unsigned id, Str topic, Str payload) {
    Buf b = {};
    size_t left = 2 + topic.len + (qos ? 2 : 0) + payload.len;
    buf_char(&b, (char)(0x30 | qos << 1));
    do {
        uint8_t byte = left % 128;
        left /= 128;
        buf_char(&b, (char)(left ? byte | 0x80 : byte));
    } while (left);
    buf_char(&b, (char)(topic.len >> 8));
    buf_char(&b, (char)topic.len);
    buf_str(&b, topic);
    if (qos) {
        buf_char(&b, (char)(id >> 8));
        buf_char(&b, (char)id);
    }
    buf_str(&b, payload);
    return buf_take(&b, a);
}

// ---- bytes on the wire ----------------------------------------------------------------------------------------------

// The client's MQTT bytes of one connection of a transcript.
static Str recorded(Arena *a, const char *path) {
    Json doc;
    Err err = {};
    if (!json_parse(a, golden_read(a, path), &doc, &err)) die("golden: %.*s", STR_ARG(err.msg));
    const Json *frames = json_get(&doc, "frames");
    Buf out = {};
    for (size_t i = 0; i < json_len(frames); i++) {
        const Json *f = json_at(frames, i);
        int64_t conn = -1;
        json_i64(json_get(f, "conn"), &conn);
        Str bytes;
        if (conn == 0 && str_eq(json_str(json_get(f, "channel")), S("mqtt")) &&
            str_eq(json_str(json_get(f, "dir")), S("c2s")) && hex_decode(a, json_str(json_get(f, "hex")), &bytes))
            buf_str(&out, bytes);
    }
    return buf_take(&out, a);
}

// Makes the calls that the recorded driver made, with the recorded ids and texts.
TEST(sends_the_recorded_bytes) {
    Arena *a = arena_new();
    Str want = recorded(a, "cc2/transcripts/connect_and_register.json");
    REQUIRE(want.len > 100);
    const uint8_t *p = (const uint8_t *)want.ptr;
    Broker *b = broker_start((Script){});
    Seen seen = {};
    mutex_init(&seen.lock);
    Mqtt *m = nullptr;
    int calls = 0;
    for (size_t at = 0; at < want.len;) {
        size_t body_at, used = whole(p + at, want.len - at, &body_at);
        REQUIRE(used);
        const char *body = want.ptr + at + body_at;
        size_t body_len = used - body_at;
        Err err = {};
        if (p[at] == 0x10) {
            MqttOptions o = options(b->port, &seen);
            o.client_id = (Str){body + 12, (size_t)(uint8_t)body[11]};
            m = mqtt_connect(a, &o, nullptr, &err);
            REQUIRE(m);
        } else if (p[at] == 0x82) {
            Str topic = {body + 4, (size_t)(uint8_t)body[3]};
            CHECK(mqtt_subscribe(m, a, topic, 1, 3000, &err));
            calls++;
        } else if (p[at] == 0x32) {
            size_t topic_len = (size_t)(uint8_t)body[1];
            Str topic = {body + 2, topic_len}, payload = {body + topic_len + 4, body_len - topic_len - 4};
            CHECK(mqtt_publish(m, a, topic, payload, 1, 3000, &err));
            calls++;
        }
        at += used;
    }
    CHECK(calls >= 4);
    CHECK_STR(broker_got(b, a, want.len), want);
    mqtt_close(m);
    Str all = broker_got(b, a, want.len + 2);
    CHECK_STR(str_from_pos(all, want.len), S("\xE0\x00"));
    CHECK_INT(seen.lost, 0);
    broker_stop(b);
    arena_free(a);
}

TEST(pings_at_every_interval_like_the_recording) {
    Str ping = S("\xC0\x00");
    Arena *g = arena_new();
    CHECK(str_has(recorded(g, "cc2/transcripts/keepalive.json"), ping));
    arena_free(g);
    Link l;
    REQUIRE(link_open(&l, (Script){}, 1, 0));
    size_t before = broker_got(l.b, l.a, 1).len;
    // Other traffic does not put the ping off.
    for (int i = 0; i < 9; i++) {
        CHECK(mqtt_publish(l.m, l.a, S("t"), S("x"), 0, 1000, nullptr));
        sleep_ms(280);
    }
    Str sent = str_from_pos(broker_got(l.b, l.a, 1), before);
    int pings = 0;
    for (ptrdiff_t at; (at = str_find(sent, ping)) >= 0; sent = str_from_pos(sent, (size_t)at + 2)) pings++;
    CHECK_INT(pings, 2);
    CHECK_INT(seen_lost(&l.seen, 0), 0);
    link_close(&l);
}

TEST(an_unanswered_ping_loses_the_connection) {
    Link l;
    REQUIRE(link_open(&l, (Script){.no_pingresp = true}, 1, 0));
    int64_t start = mono_ms();
    CHECK_INT(seen_lost(&l.seen, 4000), 1);
    int64_t took = mono_ms() - start;
    CHECK(took >= 1800 && took < 3500);
    CHECK_STR(str_from(l.seen.reason), S("the broker did not answer a ping"));
    Err err = {};
    CHECK(!mqtt_publish(l.m, l.a, S("t"), S("x"), 1, 3000, &err));
    CHECK_INT(err.kind, NET_CLOSED);
    CHECK(str_has(err.msg, S("did not answer a ping")));
    link_close(&l);
}

// ---- logins ---------------------------------------------------------------------------------------------------------

static void expect_no_login(Script script, int kind, const char *message, int64_t timeout_ms, int line) {
    Arena *a = arena_new();
    Broker *b = broker_start(script);
    MqttOptions o = options(b->port, nullptr);
    o.timeout_ms = timeout_ms;
    Err err = {};
    Mqtt *m = mqtt_connect(a, &o, nullptr, &err);
    test_checks++;
    if (m || err.kind != kind || !str_has(err.msg, str_from(message)))
        CHECK_FAILED("line %d: kind %d, `%.*s`", line, err.kind, STR_ARG(err.msg));
    mqtt_close(m);
    broker_stop(b);
    arena_free(a);
}
#define NO_LOGIN(kind, message, ...) expect_no_login((Script){__VA_ARGS__}, kind, message, 2000, __LINE__)

TEST(every_refusal_has_its_message) {
    NO_LOGIN(NET_REFUSED, "unacceptable protocol version", .greeting = S("\x20\x02\x00\x01"));
    NO_LOGIN(NET_REFUSED, "client identifier rejected", .greeting = S("\x20\x02\x00\x02"));
    NO_LOGIN(NET_REFUSED, "server unavailable", .greeting = S("\x20\x02\x00\x03"));
    NO_LOGIN(NET_REFUSED, "bad user name or password", .greeting = S("\x20\x02\x00\x04"), .hang_up = true);
    NO_LOGIN(NET_REFUSED, "not authorized", .greeting = S("\x20\x02\x00\x05"), .greeting_step = 1);
    NO_LOGIN(NET_PROTOCOL, "invalid CONNACK return code: 6", .greeting = S("\x20\x02\x00\x06"));
    NO_LOGIN(NET_PROTOCOL, "CONNACK", .greeting = S("HTTP/1.1 400\r\n\r\n"));
    NO_LOGIN(NET_PROTOCOL, "CONNACK", .greeting = S("\x20\x7F\x00\x00"));
    NO_LOGIN(NET_CLOSED, "without answering", .greeting = S(""), .hang_up = true);
    NO_LOGIN(NET_CLOSED, "without answering", .greeting = S("\x20\x02\x00"), .hang_up = true);
    expect_no_login((Script){.silent = true}, NET_TIMEOUT, "", 200, __LINE__);
}

static void fire_later(void *arg) {
    sleep_ms(100);
    cancel_fire(arg);
}

TEST(connecting_can_be_cancelled_and_nothing_listening_is_not_a_refusal) {
    Arena *a = arena_new();
    Broker *b = broker_start((Script){.silent = true});
    MqttOptions o = options(b->port, nullptr);
    o.timeout_ms = 5000;
    Cancel *cancel = cancel_new();
    Thread *t = thread_start("cancel", fire_later, cancel);
    Err err = {};
    int64_t start = mono_ms();
    CHECK(!mqtt_connect(a, &o, cancel, &err));
    CHECK_INT(err.kind, NET_CANCELLED);
    CHECK(mono_ms() - start < 2000);
    thread_join(t);
    cancel_unref(cancel);
    broker_stop(b);

    uint16_t port;
    close(listen_local(&port));
    o = options(port, nullptr);
    CHECK(!mqtt_connect(a, &o, nullptr, &err));
    CHECK_INT(err.kind, NET_UNREACHABLE);
    CHECK(err.msg.len > 0);
    arena_free(a);
}

// ---- deliveries -----------------------------------------------------------------------------------------------------

TEST(delivers_split_and_joined_packets_and_acknowledges_them) {
    Arena *a = arena_new();
    Buf greeting = {};
    buf_str(&greeting, S("\x20\x02\x00\x00"));
    buf_str(&greeting, delivery(a, 1, 0x1234, S("early"), S("with the CONNACK")));
    Link l;
    REQUIRE(link_open(&l, (Script){.greeting = buf_view(&greeting)}, 30, 0));
    CHECK_INT(seen_count(&l.seen, 1), 1);
    size_t at = broker_got(l.b, a, 1).len;

    broker_send(l.b, delivery(a, 1, 7, S("split"), S("one byte at a time")), 1);
    Buf joined = {};
    for (int i = 0; i < 5; i++) buf_str(&joined, delivery(a, 0, 0, S("joined"), str_fmt(a, "%d", i)));
    broker_send(l.b, buf_view(&joined), 0);
    CHECK_INT(seen_count(&l.seen, 7), 7);
    lock(&l.seen.lock);
    CHECK_STR(buf_view(&l.seen.messages),
              S("early=with the CONNACK;split=one byte at a time;joined=0;joined=1;joined=2;joined=3;joined=4;"));
    l.seen.bytes = 0;
    unlock(&l.seen.lock);
    Str acks = str_from_pos(broker_got(l.b, a, at + 4), at);
    CHECK(str_has(acks, S("\x40\x02\x00\x07")));
    CHECK(str_has(broker_got(l.b, a, at), S("\x40\x02\x12\x34")));

    // A reply larger than any one read, and larger than the 10 kB the Rust library started with.
    char *big = arena_alloc(a, 900000);
    memset(big, 'b', 900000);
    broker_send(l.b, delivery(a, 0, 0, S("big"), (Str){big, 900000}), 0);
    CHECK_INT(seen_count(&l.seen, 8), 8);
    lock(&l.seen.lock);
    CHECK_INT(l.seen.bytes, 900000);
    unlock(&l.seen.lock);
    link_close(&l);
    buf_free(&greeting);
    buf_free(&joined);
    arena_free(a);
}

static void expect_lost(Str bytes, size_t max_packet, const char *reason, int line) {
    Link l;
    if (!link_open(&l, (Script){}, 30, max_packet)) {
        CHECK_FAILED("line %d: no connection", line);
        return;
    }
    broker_got(l.b, l.a, 1);
    broker_send(l.b, bytes, 0);
    int lost = seen_lost(&l.seen, 3000);
    sleep_ms(20);
    lock(&l.seen.lock);
    test_checks++;
    if (lost != 1 || l.seen.lost != 1 || !strstr(l.seen.reason, reason) || l.seen.count)
        CHECK_FAILED("line %d: lost %d times, `%s`, %zu messages", line, l.seen.lost, l.seen.reason, l.seen.count);
    unlock(&l.seen.lock);
    link_close(&l);
}
#define LOST(bytes, max, reason) expect_lost(S(bytes), max, reason, __LINE__)

TEST(hostile_packets_end_the_connection) {
    LOST("\x30\xFF\xFF\xFF\xFF\x01", 0, "malformed packet length");
    LOST("\x30\xFF\xFF\xFF\x7F", 0, "over the size limit");
    LOST("\x30\x65", 100, "over the size limit");
    LOST("\x30\x04\x00\x09t!", 0, "malformed message");
    LOST("\x30\x01\x00", 0, "malformed message");
    LOST("\x36\x05\x00\x01t\x00\x01", 0, "malformed message"); // QoS 3
    LOST("\x34\x05\x00\x01t\x00\x01", 0, "malformed message"); // QoS 2, never asked for
    LOST("\x32\x04\x00\x01t\x00", 0, "malformed message");     // half a packet id
    LOST("\x32\x05\x00\x01t\x00\x00", 0, "malformed message"); // packet id 0
    LOST("\x40\x01\x00", 0, "unexpected packet");
    LOST("\x90\x02\x00\x01", 0, "unexpected packet");
    LOST("\xD0\x01\x00", 0, "unexpected packet");
    LOST("\x20\x02\x00\x00", 0, "unexpected packet");
}

TEST(late_and_unknown_acks_are_ignored) {
    Link l;
    REQUIRE(link_open(&l, (Script){}, 30, 0));
    broker_got(l.b, l.a, 1);
    broker_send(l.b, S("\x40\x02\x00\x05\x40\x02\xFF\xFF\x90\x03\x00\x00\x00"), 0);
    broker_send(l.b, delivery(l.a, 0, 0, S("t"), S("still here")), 0);
    CHECK_INT(seen_count(&l.seen, 1), 1);
    CHECK_INT(seen_lost(&l.seen, 0), 0);
    link_close(&l);
}

TEST(a_callback_cannot_wait_for_an_answer) {
    Link l;
    REQUIRE(link_open(&l, (Script){}, 30, 0));
    broker_got(l.b, l.a, 1);
    lock(&l.seen.lock);
    l.seen.reply_with = l.m;
    l.seen.reply_kind = -2;
    unlock(&l.seen.lock);
    int64_t start = mono_ms();
    broker_send(l.b, delivery(l.a, 0, 0, S("t"), S("x")), 0);
    seen_count(&l.seen, 1);
    CHECK(mqtt_publish(l.m, l.a, S("after"), S("y"), 1, 3000, nullptr));
    CHECK(mono_ms() - start < 2000);
    lock(&l.seen.lock);
    CHECK_INT(l.seen.reply_kind, NET_OTHER);
    unlock(&l.seen.lock);
    link_close(&l);
}

// ---- requests -------------------------------------------------------------------------------------------------------

TEST(packet_ids_run_to_100_and_start_again) {
    Link l;
    REQUIRE(link_open(&l, (Script){}, 30, 0));
    size_t at = broker_got(l.b, l.a, 1).len;
    CHECK(mqtt_subscribe(l.m, l.a, S("s"), 1, 3000, nullptr));
    for (int i = 0; i < 101; i++) CHECK(mqtt_publish(l.m, l.a, S("t"), S(""), 1, 3000, nullptr));
    Str sent = str_from_pos(broker_got(l.b, l.a, at), at);
    REQUIRE(sent.len == 8 + 101 * 7);
    CHECK_INT((uint8_t)sent.ptr[3], 1);
    for (int i = 0; i < 101; i++) CHECK_INT((uint8_t)sent.ptr[8 + i * 7 + 6], (i + 1) % 100 + 1);
    link_close(&l);
}

TEST(refusals_timeouts_and_limits) {
    Link l;
    REQUIRE(link_open(&l, (Script){.suback_code = 0x80, .no_puback = true}, 30, 200));
    Err err = {};
    CHECK(!mqtt_subscribe(l.m, l.a, S("s"), 1, 3000, &err));
    CHECK_INT(err.kind, NET_REFUSED);
    int64_t start = mono_ms();
    CHECK(!mqtt_publish(l.m, l.a, S("t"), S("x"), 1, 150, &err));
    CHECK_INT(err.kind, NET_TIMEOUT);
    CHECK(mono_ms() - start >= 140 && mono_ms() - start < 2000);
    char big[300] = {};
    CHECK(!mqtt_publish(l.m, l.a, S("t"), (Str){big, sizeof big}, 1, 150, &err));
    CHECK_INT(err.kind, NET_TOO_BIG);
    CHECK(!mqtt_publish(l.m, l.a, S("t"), S("x"), 2, 150, &err));
    CHECK(!mqtt_subscribe(l.m, l.a, S("s"), 2, 150, &err));
    CHECK(mqtt_publish(l.m, l.a, S("t"), S("x"), 0, 150, &err));
    CHECK_INT(seen_lost(&l.seen, 0), 0);
    link_close(&l);
}

typedef struct Publisher {
    Mqtt *m;
    int rounds;
    int64_t timeout_ms;
    int sent, closed, other; // read after the thread has ended
} Publisher;

static void publish_many(void *arg) {
    Publisher *p = arg;
    Arena *a = arena_new();
    for (int i = 0; i < p->rounds; i++) {
        Err err = {};
        if (mqtt_publish(p->m, a, S("t"), S("payload"), 1, p->timeout_ms, &err))
            p->sent++;
        else if (err.kind == NET_CLOSED)
            p->closed++;
        else
            p->other++;
        if (err.kind == NET_CLOSED) break;
    }
    arena_free(a);
}

// Starts `n` publishers that wait on a broker which never answers, then ends the connection one way or the other.
static void end_under_waiters(int n, bool close_it) {
    Link l;
    REQUIRE(link_open(&l, (Script){.no_puback = true}, 30, 0));
    Publisher p[120];
    Thread *t[120];
    for (int i = 0; i < n; i++) {
        p[i] = (Publisher){.m = l.m, .rounds = 1, .timeout_ms = 20000};
        t[i] = thread_start("publish", publish_many, &p[i]);
    }
    size_t connect_len = 2 + 10 + 12 + 8 + 13;
    broker_got(l.b, l.a, connect_len + (size_t)MIN(n, 100) * 14);
    sleep_ms(100);
    int64_t start = mono_ms();
    if (close_it) {
        mqtt_close(l.m);
        l.m = nullptr;
    } else {
        broker_hang_up(l.b);
    }
    int closed = 0;
    for (int i = 0; i < n; i++) {
        thread_join(t[i]);
        closed += p[i].closed;
    }
    CHECK_INT(closed, n);
    CHECK(mono_ms() - start < 3000);
    CHECK_INT(seen_lost(&l.seen, close_it ? 0 : 3000), close_it ? 0 : 1);
    link_close(&l);
}

TEST(losing_the_connection_releases_every_waiter) { end_under_waiters(120, false); }
TEST(closing_releases_every_waiter_and_is_not_a_loss) { end_under_waiters(8, true); }

TEST(many_threads_publish_while_messages_arrive) {
    Link l;
    REQUIRE(link_open(&l, (Script){}, 1, 0));
    broker_got(l.b, l.a, 1);
    Publisher p[8];
    Thread *t[8];
    for (int i = 0; i < 8; i++) {
        p[i] = (Publisher){.m = l.m, .rounds = 100, .timeout_ms = 5000};
        t[i] = thread_start("publish", publish_many, &p[i]);
    }
    for (int i = 0; i < 100; i++) broker_send(l.b, delivery(l.a, 1, (unsigned)i + 1, S("in"), S("y")), 0);
    for (int i = 0; i < 8; i++) {
        thread_join(t[i]);
        CHECK_INT(p[i].sent, 100);
    }
    CHECK_INT(seen_count(&l.seen, 100), 100);
    CHECK_INT(seen_lost(&l.seen, 0), 0);
    link_close(&l);
}

// ---- mutated and truncated streams ----------------------------------------------------------------------------------

static uint32_t next_random(uint32_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

TEST(mutated_streams_do_no_harm) {
    Arena *a = arena_new();
    Buf valid = {};
    buf_str(&valid, S("\x20\x02\x00\x00\x90\x03\x00\x01\x01\x40\x02\x00\x02"));
    buf_str(&valid, delivery(a, 1, 9, S("elegoo/F012AB/x/api_response"), S("{\"id\":1,\"result\":{}}")));
    buf_str(&valid, delivery(a, 0, 0, S("t"),
                             S("0123456789012345678901234567890123456789012345678901234567890123456789"
                               "0123456789012345678901234567890123456789012345678901234567890123456789")));
    buf_str(&valid, S("\xD0\x00"));
    uint32_t seed = 2463534242u;
    int connected = 0;
    for (int round = 0; round < 600; round++) {
        char bytes[512];
        size_t len = valid.len;
        REQUIRE(len <= sizeof bytes);
        memcpy(bytes, valid.ptr, len);
        if (round % 3 == 0) len = next_random(&seed) % len;
        for (uint32_t i = 0, n = 1 + next_random(&seed) % 4; i < n && len; i++) {
            size_t at = next_random(&seed) % len;
            bytes[at] = (char)next_random(&seed);
        }
        Broker *b =
            broker_start((Script){.greeting = {bytes, len}, .greeting_step = round % 50 == 1 ? 3 : 0, .hang_up = true});
        Seen seen = {};
        mutex_init(&seen.lock);
        MqttOptions o = options(b->port, &seen);
        o.max_packet = 4096;
        Arena *round_arena = arena_new();
        Mqtt *m = mqtt_connect(round_arena, &o, nullptr, nullptr);
        if (m) {
            connected++;
            // The broker hangs up after the stream, so every accepted one ends in a loss.
            if (seen_lost(&seen, 3000) != 1) CHECK_FAILED("round %d: not reported as lost", round);
            mqtt_close(m);
        }
        broker_stop(b);
        buf_free(&seen.messages);
        arena_free(round_arena);
    }
    CHECK(connected > 100);
    buf_free(&valid);
    arena_free(a);
}

// ---- the CC2 fake printer -------------------------------------------------------------------------------------------

static bool say(Proc *p, const char *line) {
    size_t n = strlen(line);
    return write(p->in, line, n) == (ssize_t)n;
}

static Str hear(Proc *p, char *buf, size_t size) {
    size_t n = 0;
    while (n + 1 < size && read(p->out, buf + n, 1) == 1 && buf[n] != '\n') n++;
    return (Str){buf, n};
}

TEST(talks_to_the_fake_printer) {
    Arena *a = arena_new();
    ProcSpec spec = {.in = FD_PIPE, .out = FD_PIPE, .err = FD_INHERIT, .die_with_parent = true};
    const char *argv[] = {"python3", "-I", "tests/golden/cc2/fake_printer.py", "--response-qos", "1"};
    for (size_t i = 0; i < COUNT_OF(argv); i++) list_push(a, &spec.argv, str_from(argv[i]));
    Proc fake = {};
    Err err = {};
    REQUIRE(proc_start(a, &spec, &fake, &err));
    char line[512];
    Json ports;
    REQUIRE(json_parse(a, hear(&fake, line, sizeof line), &ports, &err));
    int64_t port = 0;
    REQUIRE(json_i64(json_get(&ports, "mqtt"), &port));

    Seen seen = {};
    mutex_init(&seen.lock);
    MqttOptions o = options((uint16_t)port, &seen);
    o.password = S("wrong");
    CHECK(!mqtt_connect(a, &o, nullptr, &err));
    CHECK_INT(err.kind, NET_REFUSED);
    CHECK_STR(err.msg, S("bad user name or password"));

    o = options((uint16_t)port, &seen);
    Mqtt *m = mqtt_connect(a, &o, nullptr, &err);
    REQUIRE(m);
    CHECK(mqtt_subscribe(m, a, S("elegoo/F012AB/req1/register_response"), 1, 3000, &err));
    CHECK(mqtt_publish(m, a, S("elegoo/F012AB/api_register"),
                       S("{\"client_id\":\"0cli012345\",\"request_id\":\"req1\"}"), 1, 3000, &err));
    CHECK_INT(seen_count(&seen, 1), 1);
    lock(&seen.lock);
    CHECK_STR(buf_view(&seen.messages),
              S("elegoo/F012AB/req1/register_response={\"client_id\":\"0cli012345\",\"error\":\"ok\"};"));
    unlock(&seen.lock);
    CHECK(say(&fake, "{\"cmd\":\"kill_mqtt\"}\n"));
    CHECK_INT(seen_lost(&seen, 3000), 1);
    mqtt_close(m);
    buf_free(&seen.messages);
    proc_close(&fake);
    arena_free(a);
}

TEST_MAIN
