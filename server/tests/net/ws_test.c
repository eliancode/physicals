// WebSocket: our server with our client, with frames written by hand, and mutated frame streams.
#include "net/internal.h"
#include "test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

static atomic_int last_kind, last_code, ended;

// Echoes text, counts binary, and reports how it ended.
static void socket_route(void *ctx, HttpReq *req, HttpRes *res) {
    Ws *ws = ws_accept(req, res);
    if (!ws) return;
    Arena *a = arena_new();
    for (;;) {
        arena_reset(a);
        Str data;
        int code;
        WsKind kind = ws_recv(ws, a, &data, &code, 10000, cancel_fd(req->shutdown));
        if (kind == WS_TEXT && !str_eq(data, S("bye"))) {
            ws_send_text(ws, data);
        } else if (kind == WS_BINARY) {
            ws_send_text(ws, str_fmt(a, "binary %zu", data.len));
        } else {
            atomic_store(&last_kind, (int)kind);
            atomic_store(&last_code, code);
            if (kind == WS_TIMEOUT)
                ws_close(ws, 1001, S("server shutting down"));
            else
                ws_close(ws, 1000, S("done"));
            break;
        }
    }
    arena_free(a);
    atomic_fetch_add(&ended, 1);
}

typedef struct Server {
    Arena *a;
    Cancel *shutdown;
    HttpServer *http;
    uint16_t port;
    Str url;
} Server;

static Server start(void) {
    Server s = {.a = arena_new(), .shutdown = cancel_new()};
    Router *r = router_new(s.a);
    router_add(r, "GET", "/ws", socket_route, nullptr, 0);
    Err err = {};
    int fd = tcp_listen(s.a, S("127.0.0.1"), 0, &err);
    if (fd < 0) die("listen: %.*s", STR_ARG(err.msg));
    s.port = socket_port(fd);
    s.url = str_fmt(s.a, "ws://127.0.0.1:%u/ws", s.port);
    s.http = http_serve(fd, r, 0, s.shutdown);
    return s;
}

static void stop(Server *s) {
    cancel_fire(s->shutdown);
    http_server_join(s->http, 5000);
    cancel_unref(s->shutdown);
    arena_free(s->a);
}

static void wait_ended(int count) {
    for (int i = 0; i < 1000 && atomic_load(&ended) < count; i++) sleep_ms(5);
    CHECK_INT(atomic_load(&ended), count);
}

static Str receive(Arena *a, int fd, int quiet_ms, bool *closed) {
    struct timeval limit = {.tv_sec = quiet_ms / 1000, .tv_usec = (quiet_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    Buf b = {};
    char chunk[65536];
    ssize_t n;
    while ((n = recv(fd, chunk, sizeof chunk, 0)) > 0) buf_add(&b, chunk, (size_t)n);
    if (closed) *closed = n == 0;
    return buf_take(&b, a);
}

static void send_all(int fd, Str data) {
    for (size_t at = 0; at < data.len;) {
        ssize_t n = send(fd, data.ptr + at, data.len - at, MSG_NOSIGNAL);
        if (n <= 0) return;
        at += (size_t)n;
    }
}

#define SAMPLE_KEY "dGhlIHNhbXBsZSBub25jZQ==" // of RFC 6455

// A connection after the handshake, for frames written by hand.
static int open_raw(Arena *a, uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fd < 0 || connect(fd, (struct sockaddr *)&at, sizeof at) != 0) die("cannot connect");
    send_all(
        fd,
        S("GET /ws HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " SAMPLE_KEY
          "\r\n\r\n"));
    Buf b = {};
    char byte;
    while (str_find(buf_view(&b), S("\r\n\r\n")) < 0 && recv(fd, &byte, 1, 0) == 1) buf_char(&b, byte);
    CHECK(str_starts(buf_view(&b), S("HTTP/1.1 101 ")));
    buf_free(&b);
    return fd;
}

// A client's frame. `first` is the whole first byte.
static void frame(Buf *b, int first, Str payload) {
    static const uint8_t mask[4] = {0x11, 0x22, 0x33, 0x44};
    buf_char(b, (char)first);
    if (payload.len < 126) {
        buf_char(b, (char)(0x80 | payload.len));
    } else if (payload.len <= 0xffff) {
        buf_char(b, (char)(0x80 | 126));
        buf_char(b, (char)(payload.len >> 8));
        buf_char(b, (char)payload.len);
    } else {
        buf_char(b, (char)(0x80 | 127));
        for (int i = 7; i >= 0; i--) buf_char(b, (char)((uint64_t)payload.len >> (8 * i)));
    }
    buf_add(b, mask, 4);
    for (size_t i = 0; i < payload.len; i++) buf_char(b, (char)(payload.ptr[i] ^ mask[i & 3]));
}

enum { FIN = 0x80, CONT = 0, TEXT = 1, BINARY = 2, CLOSE = 8, PING = 9, PONG = 10 };

TEST(upgrades_as_before) {
    Server s = start();
    Arena *a = arena_new();
    static const struct {
        const char *request;
        int status;
    } cases[] = {
        {"GET /ws HTTP/1.1\r\nConnection: keep-alive, Upgrade\r\nUpgrade: WebSocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: abc\r\n",
         101},
        {"HEAD /ws HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: abc\r\n",
         405},
        {"GET /ws HTTP/1.0\r\nConnection: upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: abc\r\n",
         426},
        {"GET /ws HTTP/1.1\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: abc\r\n", 400},
        {"GET /ws HTTP/1.1\r\nConnection: upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: abc\r\n", 400},
        {"GET /ws HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: h2c\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: abc\r\n",
         400},
        {"GET /ws HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 8\r\nSec-WebSocket-Key: abc\r\n",
         400},
        {"GET /ws HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n", 400},
        {"GET /ws HTTP/1.1\r\n", 400},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].request;
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        struct sockaddr_in at = {
            .sin_family = AF_INET, .sin_port = htons(s.port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        REQUIRE(connect(fd, (struct sockaddr *)&at, sizeof at) == 0);
        send_all(fd, str_fmt(a, "%s\r\n", cases[i].request));
        Str got = receive(a, fd, 300, nullptr);
        CHECK(str_has(got, str_fmt(a, " %d ", cases[i].status)));
        close(fd);
    }
    test_context = "the answer";
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in at = {
        .sin_family = AF_INET, .sin_port = htons(s.port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    REQUIRE(connect(fd, (struct sockaddr *)&at, sizeof at) == 0);
    send_all(
        fd,
        S("GET /ws HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " SAMPLE_KEY
          "\r\n\r\n"));
    Str got = receive(a, fd, 300, nullptr);
    CHECK(str_starts(
        got,
        S("HTTP/1.1 101 Switching Protocols\r\nconnection: upgrade\r\nupgrade: websocket\r\nsec-websocket-accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\ndate: ")));
    CHECK(str_ends(got, S(" GMT\r\n\r\n")));
    close(fd);
    // ws_wanted on its own.
    HttpReq req = {.a = a};
    CHECK(!ws_wanted(&req));
    header_set(a, &req.headers, "connection", S("Upgrade"));
    header_set(a, &req.headers, "upgrade", S("websocket"));
    CHECK(ws_wanted(&req));
    arena_free(a);
    stop(&s);
}

TEST(echoes_messages_of_every_size) {
    atomic_store(&ended, 0);
    Server s = start();
    Arena *a = arena_new();
    Err err = {};
    Ws *ws = ws_dial(a, s.url, 5000, &err);
    REQUIRE(ws);
    static const size_t sizes[] = {0, 1, 125, 126, 127, 65535, 65536, 300000, 16 << 20};
    Str data;
    int code;
    for (size_t i = 0; i < COUNT_OF(sizes); i++) {
        arena_reset(a);
        char *text = arena_alloc(a, sizes[i] + 1);
        memset(text, 'x', sizes[i]);
        Str sent = {text, sizes[i]};
        REQUIRE(ws_send_text(ws, sent));
        CHECK_INT(ws_recv(ws, a, &data, &code, 20000, -1), WS_TEXT);
        CHECK(str_eq(data, sent));
    }
    CHECK_INT(ws_recv(ws, a, &data, &code, 0, -1), WS_TIMEOUT);
    int64_t began = mono_ms();
    CHECK_INT(ws_recv(ws, a, &data, &code, 100, -1), WS_TIMEOUT);
    CHECK(mono_ms() - began >= 90);
    // The server closes: its code and reason arrive, and the answer reaches it.
    CHECK(ws_send_text(ws, S("bye")));
    CHECK_INT(ws_recv(ws, a, &data, &code, 5000, -1), WS_CLOSE);
    CHECK_INT(code, 1000);
    CHECK_STR(data, S("done"));
    CHECK_INT(ws_recv(ws, a, &data, &code, 100, -1), WS_GONE);
    ws_close(ws, 1000, S(""));
    wait_ended(1);
    CHECK_INT(atomic_load(&last_kind), WS_TEXT);
    arena_free(a);
    stop(&s);
}

TEST(a_client_close_reaches_the_server) {
    atomic_store(&ended, 0);
    Server s = start();
    Arena *a = arena_new();
    Err err = {};
    Ws *ws = ws_dial(a, s.url, 5000, &err);
    REQUIRE(ws);
    int64_t began = mono_ms();
    ws_close(ws, 4001, S("why"));
    CHECK(mono_ms() - began < 900);
    wait_ended(1);
    CHECK_INT(atomic_load(&last_kind), WS_CLOSE);
    CHECK_INT(atomic_load(&last_code), 4001);
    // As the Rust server: the connection ends without a close frame of its own.
    int fd = open_raw(a, s.port);
    Buf b = {};
    frame(&b, FIN | CLOSE,
          S("\x03\xe8"
            "bye"));
    send_all(fd, buf_view(&b));
    bool closed;
    CHECK_INT(receive(a, fd, 3000, &closed).len, 0);
    CHECK(closed);
    close(fd);
    wait_ended(2);
    CHECK_INT(atomic_load(&last_code), 1000);
    fd = open_raw(a, s.port);
    b.len = 0;
    frame(&b, FIN | CLOSE, S(""));
    send_all(fd, buf_view(&b));
    receive(a, fd, 3000, &closed);
    wait_ended(3);
    CHECK_INT(atomic_load(&last_code), 1005);
    close(fd);
    // Gone without a word.
    fd = open_raw(a, s.port);
    close(fd);
    wait_ended(4);
    CHECK_INT(atomic_load(&last_kind), WS_GONE);
    CHECK_INT(atomic_load(&last_code), 1006);
    buf_free(&b);
    arena_free(a);
    stop(&s);
}

TEST(joins_fragments_and_answers_pings_between_them) {
    Server s = start();
    Arena *a = arena_new();
    int fd = open_raw(a, s.port);
    Buf b = {};
    frame(&b, TEXT, S("h\xc3")); // a character split over two frames
    frame(&b, FIN | PING, S("p"));
    frame(&b, CONT, S("\xa9"));
    frame(&b, FIN | PONG, S("unasked"));
    frame(&b, FIN | CONT, S("!"));
    frame(&b, FIN | PING, S(""));
    frame(&b, BINARY, S("12"));
    frame(&b, FIN | CONT, S("345"));
    // One byte at a time.
    for (size_t i = 0; i < b.len; i++) {
        send_all(fd, str_sub(buf_view(&b), i, i + 1));
        if (i % 4 == 0) sleep_ms(1);
    }
    CHECK_STR(receive(a, fd, 500, nullptr), S("\x8a\x01p\x81\x04h\xc3\xa9!\x8a\x00\x81\x08"
                                              "binary 5"));
    close(fd);
    buf_free(&b);
    arena_free(a);
    stop(&s);
}

TEST(refuses_broken_frames_with_their_code) {
    Server s = start();
    Arena *a = arena_new();
    static const struct {
        const char *name;
        int first;
        const char *payload;
        size_t len;
        int code;
    } cases[] = {
#define F(name, first, payload, code) {name, first, payload, sizeof payload - 1, code}
        F("bad utf-8", FIN | TEXT, "\xff", 1007),
        F("surrogate", FIN | TEXT, "\xed\xa0\x80", 1007),
        F("half a character", FIN | TEXT, "\xc3", 1007),
        F("reserved bit", FIN | 0x40 | TEXT, "x", 1002),
        F("opcode 3", FIN | 3, "x", 1002),
        F("opcode 11", FIN | 11, "", 1002),
        F("continuation of nothing", FIN | CONT, "x", 1002),
        F("fragmented ping", PING, "x", 1002),
        F("fragmented close", CLOSE, "", 1002),
        F("close of one byte", FIN | CLOSE, "a", 1002),
        F("close 999", FIN | CLOSE, "\x03\xe7", 1002),
        F("close 1004", FIN | CLOSE, "\x03\xec", 1002),
        F("close 1005", FIN | CLOSE, "\x03\xed", 1002),
        F("close 1006", FIN | CLOSE, "\x03\xee", 1002),
        F("close 2999", FIN | CLOSE, "\x0b\xb7", 1002),
        F("close reason", FIN | CLOSE, "\x03\xe8\xff", 1007),
#undef F
    };
    Buf b = {};
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].name;
        int fd = open_raw(a, s.port);
        b.len = 0;
        frame(&b, cases[i].first, (Str){cases[i].payload, cases[i].len});
        frame(&b, FIN | TEXT, S("after")); // never answered
        send_all(fd, buf_view(&b));
        bool closed;
        Str got = receive(a, fd, 3000, &closed);
        CHECK(closed);
        char want[4] = {(char)0x88, 2, (char)(cases[i].code >> 8), (char)cases[i].code};
        CHECK_STR(got, ((Str){want, 4}));
        close(fd);
    }
    static const struct {
        const char *name, *bytes;
        size_t len;
        int code;
    } raw[] = {
#define F(name, bytes, code) {name, bytes, sizeof bytes - 1, code}
        F("not masked", "\x81\x01x", 1002),
        F("16 MiB and one", "\x82\xff\x00\x00\x00\x00\x01\x00\x00\x01\x00\x00\x00\x00", 1009),
        F("2^63", "\x82\xff\x80\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00", 1009),
        F("2^64 - 1", "\x81\xff\xff\xff\xff\xff\xff\xff\xff\xff\x00\x00\x00\x00", 1009),
        F("long ping", "\x89\xfe\x00\x7e\x00\x00\x00\x00", 1002),
        F("text inside a message", "\x01\x80\x00\x00\x00\x00\x81\x80\x00\x00\x00\x00", 1002),
#undef F
    };
    for (size_t i = 0; i < COUNT_OF(raw); i++) {
        test_context = raw[i].name;
        int fd = open_raw(a, s.port);
        send_all(fd, (Str){raw[i].bytes, raw[i].len});
        Str got = receive(a, fd, 3000, nullptr);
        char want[4] = {(char)0x88, 2, (char)(raw[i].code >> 8), (char)raw[i].code};
        CHECK_STR(got, ((Str){want, 4}));
        close(fd);
    }
    // Fragments that add up to more than a message may be.
    test_context = "fragments too big";
    int fd = open_raw(a, s.port);
    char *part = arena_alloc(a, 9 << 20);
    b.len = 0;
    frame(&b, BINARY, (Str){part, 9 << 20});
    frame(&b, FIN | CONT, (Str){part, 9 << 20});
    send_all(fd, buf_view(&b));
    CHECK_STR(receive(a, fd, 5000, nullptr), ((Str){"\x88\x02\x03\xf1", 4}));
    close(fd);
    buf_free(&b);
    arena_free(a);
    stop(&s);
}

TEST(closes_with_1001_at_shutdown) {
    atomic_store(&ended, 0);
    Server s = start();
    Arena *a = arena_new();
    Err err = {};
    Ws *ws = ws_dial(a, s.url, 5000, &err);
    REQUIRE(ws);
    cancel_fire(s.shutdown);
    Str data;
    int code;
    CHECK_INT(ws_recv(ws, a, &data, &code, 5000, -1), WS_CLOSE);
    CHECK_INT(code, 1001);
    CHECK_STR(data, S("server shutting down"));
    ws_close(ws, 1001, S(""));
    wait_ended(1);
    arena_free(a);
    stop(&s);
}

TEST(wakes_for_another_descriptor) {
    Arena *a = arena_new();
    int fds[2], wake[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0 && pipe(wake) == 0);
    Ws *server = ws_from_conn(conn_from_fd(fds[0]), true), *client = ws_from_conn(conn_from_fd(fds[1]), false);
    Str data;
    int code;
    REQUIRE(write(wake[1], "x", 1) == 1);
    int64_t began = mono_ms();
    CHECK_INT(ws_recv(server, a, &data, &code, -1, wake[0]), WS_TIMEOUT);
    CHECK(mono_ms() - began < 1000);
    // What is there is handed out even while the other descriptor stays readable.
    CHECK(ws_send_text(client, S("one")));
    CHECK(ws_send_text(client, S("two")));
    CHECK_INT(ws_recv(server, a, &data, &code, -1, wake[0]), WS_TEXT);
    CHECK_STR(data, S("one"));
    CHECK_INT(ws_recv(server, a, &data, &code, -1, wake[0]), WS_TEXT);
    CHECK_STR(data, S("two"));
    CHECK_INT(ws_recv(server, a, &data, &code, -1, wake[0]), WS_TIMEOUT);
    ws_close(client, 1000, S(""));
    CHECK_INT(ws_recv(server, a, &data, &code, -1, wake[0]), WS_CLOSE);
    ws_close(server, 1000, S(""));
    close(wake[0]);
    close(wake[1]);
    arena_free(a);
}

typedef struct Sender {
    Ws *ws;
    int count;
} Sender;

static void send_many(void *arg) {
    Sender *sender = arg;
    for (int i = 0; i < sender->count; i++) ws_send_text(sender->ws, S("from the other thread, long enough to matter"));
}

TEST(one_thread_receives_while_another_sends) {
    Arena *a = arena_new();
    int fds[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    Ws *server = ws_from_conn(conn_from_fd(fds[0]), true), *client = ws_from_conn(conn_from_fd(fds[1]), false);
    Sender sender = {server, 2000};
    Thread *t = thread_start("send", send_many, &sender);
    int got = 0;
    for (int i = 0; got < 2000 && i < 5000; i++) {
        arena_reset(a);
        Str data;
        int code;
        if (i % 16 == 0) ws_send_text(client, S("meanwhile"));
        if (ws_recv(client, a, &data, &code, 2000, -1) == WS_TEXT) got++;
        ws_recv(server, a, &data, &code, 0, -1);
    }
    CHECK_INT(got, 2000);
    thread_join(t);
    ws_close(server, 1000, S(""));
    ws_close(client, 1000, S(""));
    arena_free(a);
}

TEST(mutated_frames_do_no_harm) {
    Arena *a = arena_new();
    Buf b = {};
    uint64_t state = 0x9e3779b97f4a7c15u;
    int messages = 0, violations = 0;
    for (int i = 0; i < 4000; i++) {
        b.len = 0;
        frame(&b, TEXT, S("hel"));
        frame(&b, FIN | PING, S("p"));
        frame(&b, FIN | CONT, S("lo"));
        frame(&b, FIN | BINARY, S("0123456789012345678901234567890123456789"));
        frame(&b, FIN | CLOSE,
              S("\x03\xe8"
                "bye"));
        for (int changes = 1 + i % 4; changes; changes--) {
            state ^= state << 13, state ^= state >> 7, state ^= state << 17;
            size_t at = state % b.len;
            if (state >> 32 & 1)
                b.ptr[at] = (char)(state >> 40);
            else if (state >> 33 & 1)
                b.ptr[at] ^= (char)(1 << (state >> 40 & 7));
            else
                b.len = at + 1;
        }
        int fds[2];
        REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        send_all(fds[1], buf_view(&b));
        shutdown(fds[1], SHUT_WR);
        Ws *ws = ws_from_conn(conn_from_fd(fds[0]), true);
        for (int n = 0; n < 50; n++) {
            arena_reset(a);
            Str data;
            int code;
            WsKind kind = ws_recv(ws, a, &data, &code, 1000, -1);
            if (kind == WS_TEXT && !utf8_valid(data)) CHECK_FAILED("text that is not UTF-8");
            if (kind == WS_TEXT || kind == WS_BINARY) {
                messages++;
                continue;
            }
            if (kind == WS_TIMEOUT) CHECK_FAILED("waits for more than the stream holds");
            if (kind == WS_GONE && code != 1006) violations++;
            break;
        }
        close(fds[1]);
        ws_close(ws, 1000, S(""));
    }
    CHECK(messages > 1000 && violations > 500);
    buf_free(&b);
    arena_free(a);
}

TEST(the_client_says_why_it_failed) {
    Server s = start();
    Arena *a = arena_new();
    Err err = {};
    CHECK(!ws_dial(a, str_fmt(a, "ws://127.0.0.1:%u/nothing", s.port), 2000, &err));
    CHECK_INT(err.kind, NET_PROTOCOL);
    CHECK(str_has(err.msg, S("404")));
    CHECK(!ws_dial(a, S("ftp://127.0.0.1/"), 2000, &err));
    CHECK(!ws_dial(a, S("nonsense"), 2000, &err));
    stop(&s);
    // A server that masks its frames is not one.
    int fds[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    Ws *client = ws_from_conn(conn_from_fd(fds[0]), false);
    Buf b = {};
    frame(&b, FIN | TEXT, S("x"));
    send_all(fds[1], buf_view(&b));
    Str data;
    int code;
    CHECK_INT(ws_recv(client, a, &data, &code, 1000, -1), WS_GONE);
    CHECK_INT(code, 1002);
    close(fds[1]);
    CHECK(!ws_send_text(client, S("no more")));
    ws_close(client, 1000, S(""));
    buf_free(&b);
    arena_free(a);
}

TEST_MAIN
