// The HTTP client, against our server and against a server that answers with exactly the bytes a test gives it.
#include "_wake.h"
#include "net/internal.h"
#include "test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

// ---- a server that says what it is told -----------------------------------------------------------------------------

typedef struct Script {
    const char *reply; // null: nothing is sent
    bool close;        // after the reply
    int delay_ms;      // before the reply
} Script;

typedef struct Raw {
    Arena *a;
    int fd;
    uint16_t port;
    Thread *thread;
    const Script *script; // one entry per request, the last one again and again
    size_t steps;
    bool head_only; // answer as soon as the head is there, without reading the body
    atomic_int requests, connections;
    atomic_bool stopping;
    Buf seen;          // every request as it came; read it after raw_stop
    Mutex script_lock; // held by a test that rewrites a reply between requests
} Raw;

// One request: its head, and as much body as its Content-Length says.
static bool raw_request(Raw *raw, int fd) {
    Buf b = {};
    size_t head = 0, want = 0;
    for (;;) {
        ptrdiff_t at = str_find(buf_view(&b), S("\r\n\r\n"));
        if (at >= 0 && !head) {
            head = (size_t)at + 4;
            want = head;
            Str rest = str_sub(buf_view(&b), 0, head), line;
            while (str_next_line(&rest, &line)) {
                uint64_t n;
                if (line.len > 16 && str_eq_nocase(str_sub(line, 0, 16), S("content-length: ")) &&
                    str_to_u64(str_from_pos(line, 16), &n) && !raw->head_only)
                    want += (size_t)n;
            }
        }
        if (head && b.len >= want) break;
        char chunk[65536];
        ssize_t n = recv(fd, chunk, sizeof chunk, 0);
        if (n <= 0) {
            buf_free(&b);
            return false;
        }
        buf_add(&b, chunk, (size_t)n);
    }
    buf_str(&raw->seen, buf_view(&b));
    buf_free(&b);
    return true;
}

static void raw_run(void *arg) {
    Raw *raw = arg;
    for (;;) {
        int fd = accept(raw->fd, nullptr, nullptr);
        if (fd < 0 || atomic_load(&raw->stopping)) {
            if (fd >= 0) close(fd);
            return;
        }
        atomic_fetch_add(&raw->connections, 1);
        struct timeval limit = {.tv_sec = 3};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        while (raw_request(raw, fd)) {
            size_t i = (size_t)atomic_fetch_add(&raw->requests, 1);
            const Script *step = &raw->script[i < raw->steps ? i : raw->steps - 1];
            sleep_ms(step->delay_ms);
            lock(&raw->script_lock);
            const char *text = step->reply ? step->reply : "";
            Str reply = {text, strlen(text)};
            Buf copy = {};
            buf_str(&copy, reply);
            unlock(&raw->script_lock);
            for (size_t at = 0; at < copy.len;) {
                ssize_t n = send(fd, copy.ptr + at, copy.len - at, MSG_NOSIGNAL);
                if (n <= 0) break;
                at += (size_t)n;
            }
            buf_free(&copy);
            if (step->close) break;
        }
        shutdown(fd, SHUT_WR);
        if (raw->head_only) { // take the rest, or closing would reset the connection
            char chunk[65536];
            while (recv(fd, chunk, sizeof chunk, 0) > 0) {}
        }
        close(fd);
    }
}

static Raw *raw_start(Arena *a, const Script *script, size_t steps) {
    Raw *raw = NEW(a, Raw);
    Err err = {};
    raw->a = a;
    raw->script = script;
    raw->steps = steps;
    raw->fd = tcp_listen(a, S("127.0.0.1"), 0, &err);
    if (raw->fd < 0) die("listen: %.*s", STR_ARG(err.msg));
    raw->port = socket_port(raw->fd);
    mutex_init(&raw->script_lock);
    raw->thread = thread_start("raw", raw_run, raw);
    return raw;
}

static void raw_stop(Raw *raw) {
    atomic_store(&raw->stopping, true);
    wake_accept(raw->port);
    thread_join(raw->thread);
    close(raw->fd);
}

static Str url_of(Arena *a, uint16_t port, const char *path) { return str_fmt(a, "http://127.0.0.1:%u%s", port, path); }

// ---- our server -----------------------------------------------------------------------------------------------------

static uint16_t peer_port(const HttpReq *req) {
    struct sockaddr_in at = {};
    socklen_t len = sizeof at;
    getpeername(conn_fd(req->conn), (struct sockaddr *)&at, &len);
    return ntohs(at.sin_port);
}

static void who(void *ctx, HttpReq *req, HttpRes *res) {
    res_text(res, 200, "text/plain", str_fmt(req->a, "%u", peer_port(req)));
}

static void show(void *ctx, HttpReq *req, HttpRes *res) {
    Buf b = {};
    buf_fmt(&b, "%.*s %.*s\n", STR_ARG(req->method), STR_ARG(req->target));
    list_for(const Header, it, &req->headers) buf_fmt(&b, "%.*s=%.*s\n", STR_ARG(it->name), STR_ARG(it->value));
    buf_fmt(&b, "body=%.*s", STR_ARG(req->body));
    header_set(res->a, &res->headers, "x-mixed-case", S("Kept"));
    res_text(res, 201, "text/plain", buf_take(&b, req->a));
}

static void upload(void *ctx, HttpReq *req, HttpRes *res) {
    uint64_t sum = 0;
    for (size_t i = 0; i < req->body.len; i++) sum += (uint8_t)req->body.ptr[i];
    Str range = header_get(&req->headers, "content-range"), token = header_get(&req->headers, "x-token");
    res_text(res, 200, "application/json",
             str_fmt(req->a, "%u %zu %llu %.*s %.*s", peer_port(req), req->body.len, (unsigned long long)sum,
                     STR_ARG(range), STR_ARG(token)));
}

static void big(void *ctx, HttpReq *req, HttpRes *res) {
    size_t n = 8 << 20;
    char *text = arena_alloc(res->a, n);
    for (size_t i = 0; i < n; i++) text[i] = (char)('a' + i % 26);
    res_text(res, 200, "application/octet-stream", (Str){text, n});
}

typedef struct Server {
    Arena *a;
    Cancel *shutdown;
    HttpServer *http;
    uint16_t port;
} Server;

static Server start(void) {
    Server s = {.a = arena_new(), .shutdown = cancel_new()};
    Router *r = router_new(s.a);
    router_add(r, "GET", "/who", who, nullptr, 0);
    router_add(r, "GET", "/show", show, nullptr, 0);
    router_add(r, "POST", "/show", show, nullptr, 0);
    router_add(r, "PUT", "/upload", upload, nullptr, 2 << 20);
    router_add(r, "GET", "/big", big, nullptr, 0);
    Err err = {};
    int fd = tcp_listen(s.a, S("127.0.0.1"), 0, &err);
    if (fd < 0) die("listen: %.*s", STR_ARG(err.msg));
    s.port = socket_port(fd);
    s.http = http_serve(fd, r, 0, s.shutdown);
    return s;
}

static void stop(Server *s) {
    cancel_fire(s->shutdown);
    http_server_join(s->http, 5000);
    cancel_unref(s->shutdown);
    arena_free(s->a);
}

static bool get(Arena *a, HttpClient *c, Str url, HttpReply *out, Err *err) {
    return http_call(a, c, &(HttpCall){.url = url, .timeout_ms = 10000}, out, err);
}

// ---- tests ----------------------------------------------------------------------------------------------------------

TEST(calls_our_server) {
    Server s = start();
    Arena *a = arena_new();
    HttpClient *c = http_client_new();
    HttpReply r;
    Err err = {};
    REQUIRE(get(a, c, url_of(a, s.port, "/show?a=1&b=%20#part"), &r, &err));
    CHECK_INT(r.status, 201);
    CHECK_STR(header_get(&r.headers, "X-Mixed-Case"), S("Kept"));
    CHECK_STR(r.body,
              str_fmt(a,
                      "GET /show?a=1&b=%%20\nhost=127.0.0.1:%u\nuser-agent=physical-server/" PHYSICAL_VERSION
                      "\naccept=*/*\nbody=",
                      s.port));
    CHECK_STR(r.final_url, url_of(a, s.port, "/show?a=1&b=%20"));
    HttpCall post = {.method = "POST", .url = url_of(a, s.port, "/show"), .body = S("payload")};
    header_set(a, &post.headers, "User-Agent", S("test"));
    header_set(a, &post.headers, "Content-Type", S("text/plain"));
    REQUIRE(http_call(a, c, &post, &r, &err));
    CHECK_STR(
        r.body,
        str_fmt(
            a,
            "POST /show\nhost=127.0.0.1:%u\naccept=*/*\nuser-agent=test\ncontent-type=text/plain\ncontent-length=7\nbody=payload",
            s.port));
    post.body = S("");
    REQUIRE(http_call(a, c, &post, &r, &err));
    CHECK(str_has(r.body, S("content-length=0\n")));
    // A name instead of an address.
    REQUIRE(get(a, c, str_fmt(a, "http://localhost:%u/who", s.port), &r, &err) || err.kind == NET_REFUSED);
    http_client_free(c);
    arena_free(a);
    stop(&s);
}

TEST(sends_exactly_these_bytes) {
    Arena *a = arena_new();
    static const Script script[] = {{.reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"}};
    Raw *raw = raw_start(a, script, 1);
    HttpClient *c = http_client_new();
    HttpReply r;
    Err err = {};
    // The order and the spelling of the printer upload.
    HttpCall call = {.method = "PUT", .url = url_of(a, raw->port, "/upload"), .body = S("12345")};
    const char *names[] = {"Host",           "User-Agent",    "Accept",      "Content-Type",
                           "Content-Length", "Content-Range", "X-File-Name", "Connection"};
    const char *values[] = {"printer:80", "physical-tools", "application/json", "application/octet-stream",
                            "5",          "bytes 0-4/5",    "a.gcode",          "keep-alive"};
    for (size_t i = 0; i < COUNT_OF(names); i++) header_set(a, &call.headers, names[i], str_from(values[i]));
    CHECK(http_call(a, c, &call, &r, &err));
    http_client_free(c);
    raw_stop(raw);
    CHECK_STR(
        buf_view(&raw->seen),
        S("PUT /upload HTTP/1.1\r\nHost: printer:80\r\nUser-Agent: physical-tools\r\nAccept: application/json\r\nContent-Type: application/octet-stream\r\nContent-Length: 5\r\nContent-Range: bytes 0-4/5\r\nX-File-Name: a.gcode\r\nConnection: keep-alive\r\n\r\n12345"));
    buf_free(&raw->seen);
    arena_free(a);
}

TEST(keeps_one_connection) {
    Server s = start(), other = start();
    Arena *a = arena_new();
    HttpClient *c = http_client_new();
    HttpReply r;
    Err err = {};
    Str first = S(""), second = S("");
    for (int i = 0; i < 20; i++) {
        REQUIRE(get(a, c, url_of(a, s.port, "/who"), &r, &err));
        if (!i) first = r.body;
        CHECK_STR(r.body, first);
        // Another server has its own, and does not push the first one out.
        REQUIRE(get(a, c, url_of(a, other.port, "/who"), &r, &err));
        if (!i) second = r.body;
        CHECK_STR(r.body, second);
    }
    http_client_free(c);
    arena_free(a);
    stop(&s);
    stop(&other);
}

typedef struct Chunks {
    Str rest;
    size_t piece;
} Chunks;

static bool next_piece(void *ctx, Str *chunk) {
    Chunks *chunks = ctx;
    if (!chunks->rest.len) return false;
    *chunk = str_sub(chunks->rest, 0, chunks->piece);
    chunks->rest = str_from_pos(chunks->rest, chunk->len);
    return true;
}

TEST(uploads_over_one_connection_with_streamed_bodies) {
    Server s = start();
    Arena *a = arena_new();
    HttpClient *c = http_client_new();
    size_t total = (5 << 20) + 1234, chunk = 1 << 20;
    char *data = arena_alloc(a, total);
    for (size_t i = 0; i < total; i++) data[i] = (char)(i % 251);
    Str port = STR_NONE;
    for (size_t start_at = 0; start_at < total; start_at += chunk) {
        Str part = str_sub((Str){data, total}, start_at, start_at + chunk);
        Chunks chunks = {part, 65536 + 7};
        uint64_t sum = 0;
        for (size_t i = 0; i < part.len; i++) sum += (uint8_t)part.ptr[i];
        HttpCall call = {.method = "PUT",
                         .url = url_of(a, s.port, "/upload"),
                         .body_next = next_piece,
                         .body_ctx = &chunks,
                         .content_length = part.len,
                         .timeout_ms = 20000,
                         .idle_timeout_ms = 10000,
                         .no_retry = true,
                         .reuse_only = start_at > 0};
        Str range = str_fmt(a, "bytes %zu-%zu/%zu", start_at, start_at + part.len - 1, total);
        header_set(a, &call.headers, "Content-Range", range);
        header_set(a, &call.headers, "X-Token", S("secret"));
        HttpReply r;
        Err err = {};
        REQUIRE(http_call(a, c, &call, &r, &err));
        Str got_port, rest;
        REQUIRE(str_cut(r.body, S(" "), &got_port, &rest));
        if (!str_is_some(port)) port = got_port;
        CHECK_STR(got_port, port);
        CHECK_STR(rest, str_fmt(a, "%zu %llu %.*s secret", part.len, (unsigned long long)sum, STR_ARG(range)));
    }
    http_client_free(c);
    arena_free(a);
    stop(&s);
}

TEST(reuse_only_never_connects) {
    Arena *a = arena_new();
    static const Script script[] = {
        {.reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", .close = true}};
    Raw *raw = raw_start(a, script, 1);
    HttpClient *c = http_client_new();
    HttpReply r;
    Err err = {};
    HttpCall call = {.url = url_of(a, raw->port, "/?token=SECRET"), .reuse_only = true};
    CHECK(!http_call(a, c, &call, &r, &err));
    CHECK_INT(err.kind, NET_CLOSED);
    CHECK_INT(atomic_load(&raw->connections), 0);
    CHECK(!str_has(err.msg, S("SECRET")));
    call.reuse_only = false;
    CHECK(http_call(a, c, &call, &r, &err));
    call.reuse_only = true; // the answer said the connection ends
    CHECK(!http_call(a, c, &call, &r, &err));
    CHECK_INT(err.kind, NET_CLOSED);
    CHECK_INT(atomic_load(&raw->connections), 1);
    http_client_free(c);
    raw_stop(raw);
    buf_free(&raw->seen);
    arena_free(a);
}

#define OK_EMPTY "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"

// The second request finds the kept connection closed by the time it is read.
TEST(sends_again_only_when_nothing_came_back) {
    static const Script script[] = {{.reply = OK_EMPTY}, {.close = true}, {.reply = OK_EMPTY}};
    for (int variant = 0; variant < 4; variant++) {
        Arena *a = arena_new();
        Raw *raw = raw_start(a, script, 3);
        HttpClient *c = http_client_new();
        HttpReply r;
        Err err = {};
        REQUIRE(get(a, c, url_of(a, raw->port, "/"), &r, &err));
        Chunks chunks = {S("body"), 4};
        HttpCall call = {.method = "POST", .url = url_of(a, raw->port, "/"), .timeout_ms = 5000};
        if (variant == 0) call.body = S("body");
        if (variant == 1) call.no_retry = true;
        if (variant == 2) call.reuse_only = true;
        if (variant == 3) call.body_next = next_piece, call.body_ctx = &chunks, call.content_length = 4;
        bool ok = http_call(a, c, &call, &r, &err);
        CHECK(ok == (variant == 0));
        if (!ok) CHECK_INT(err.kind, NET_CLOSED);
        CHECK_INT(atomic_load(&raw->requests), variant == 0 ? 3 : 2);
        CHECK_INT(atomic_load(&raw->connections), variant == 0 ? 2 : 1);
        http_client_free(c);
        raw_stop(raw);
        buf_free(&raw->seen);
        arena_free(a);
    }
}

TEST(does_not_send_again_otherwise) {
    static const Script fresh[] = {{.close = true}};
    static const Script partly[] = {{.reply = OK_EMPTY}, {.reply = "HTTP/1.1 200 OK\r\nContent-Le", .close = true}};
    static const Script silent[] = {{.reply = OK_EMPTY}, {.delay_ms = 600}};
    Arena *a = arena_new();
    HttpReply r;
    Err err = {};
    // A connection that was never used.
    Raw *raw = raw_start(a, fresh, 1);
    HttpClient *c = http_client_new();
    CHECK(!get(a, c, url_of(a, raw->port, "/"), &r, &err));
    CHECK_INT(err.kind, NET_CLOSED);
    CHECK_INT(atomic_load(&raw->requests), 1);
    http_client_free(c);
    raw_stop(raw);
    buf_free(&raw->seen);
    // Part of an answer came.
    raw = raw_start(a, partly, 2);
    c = http_client_new();
    CHECK(get(a, c, url_of(a, raw->port, "/"), &r, &err));
    CHECK(!get(a, c, url_of(a, raw->port, "/"), &r, &err));
    CHECK_INT(err.kind, NET_CLOSED);
    CHECK_INT(atomic_load(&raw->requests), 2);
    http_client_free(c);
    raw_stop(raw);
    buf_free(&raw->seen);
    // Time ran out.
    raw = raw_start(a, silent, 2);
    c = http_client_new();
    CHECK(get(a, c, url_of(a, raw->port, "/"), &r, &err));
    CHECK(!http_call(a, c, &(HttpCall){.url = url_of(a, raw->port, "/"), .timeout_ms = 200}, &r, &err));
    CHECK_INT(err.kind, NET_TIMEOUT);
    CHECK_INT(atomic_load(&raw->requests), 2);
    http_client_free(c);
    raw_stop(raw);
    buf_free(&raw->seen);
    arena_free(a);
}

TEST(notices_a_closed_kept_connection_before_sending) {
    static const Script script[] = {{.reply = OK_EMPTY, .close = true}};
    Arena *a = arena_new();
    Raw *raw = raw_start(a, script, 1);
    HttpClient *c = http_client_new();
    HttpReply r;
    Err err = {};
    for (int i = 0; i < 3; i++) {
        Chunks chunks = {S("x"), 1}; // cannot be sent twice, and need not be
        HttpCall call = {.method = "POST",
                         .url = url_of(a, raw->port, "/"),
                         .body_next = next_piece,
                         .body_ctx = &chunks,
                         .content_length = 1};
        CHECK(http_call(a, c, &call, &r, &err));
        sleep_ms(50);
    }
    CHECK_INT(atomic_load(&raw->connections), 3);
    CHECK_INT(atomic_load(&raw->requests), 3);
    http_client_free(c);
    raw_stop(raw);
    buf_free(&raw->seen);
    arena_free(a);
}

TEST(reads_every_framing) {
    static const struct {
        const char *method, *reply;
        int status;
        const char *body;
        bool closes;
    } cases[] = {
        {"GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nwiki\r\n5;x=y\r\npedia\r\n0\r\nX: y\r\n\r\n",
         200, "wikipedia", false},
        {"GET", "HTTP/1.1 200 OK\r\n\r\nuntil the end", 200, "until the end", true},
        {"GET", "HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\nok", 200, "ok", true},
        {"GET",
         "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 102 Processing\r\nX: 1\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok",
         200, "ok", false},
        {"GET", "HTTP/1.1 204 No Content\r\n\r\n", 204, "", false},
        {"GET", "HTTP/1.1 304 Not Modified\r\nContent-Length: 10\r\n\r\n", 304, "", false},
        {"HEAD", "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n", 200, "", false},
        {"GET", "HTTP/1.1 500 \r\nContent-Length: 3\r\n\r\nbad", 500, "bad", false},
        {"GET", "HTTP/1.1 200\nContent-Length: 1\n\nx", 200, "x", false},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].reply;
        Arena *a = arena_new();
        Script script[] = {{.reply = cases[i].reply, .close = cases[i].closes}};
        Raw *raw = raw_start(a, script, 1);
        HttpClient *c = http_client_new();
        for (int twice = 0; twice < 2; twice++) {
            HttpReply r = {};
            Err err = {};
            CHECK(http_call(
                a, c, &(HttpCall){.method = cases[i].method, .url = url_of(a, raw->port, "/"), .timeout_ms = 3000}, &r,
                &err));
            CHECK_INT(r.status, cases[i].status);
            CHECK_STR(r.body, str_from(cases[i].body));
        }
        CHECK_INT(atomic_load(&raw->connections), cases[i].closes ? 2 : 1);
        http_client_free(c);
        raw_stop(raw);
        buf_free(&raw->seen);
        arena_free(a);
    }
}

TEST(refuses_bad_answers) {
    static const struct {
        const char *reply;
        int kind;
    } cases[] = {
        {"SSH-2.0-OpenSSH\r\n", NET_PROTOCOL},
        {"HTTP/2 200\r\n\r\n", NET_PROTOCOL},
        {"HTTP/1.1 2x0 OK\r\n\r\n", NET_PROTOCOL},
        {"HTTP/1.1 200 OK\r\nno colon\r\n\r\n", NET_PROTOCOL},
        {"HTTP/1.1 200 OK\r\nX: 1\r\n folded\r\n\r\n", NET_PROTOCOL},
        {"HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nab", NET_PROTOCOL},
        {"HTTP/1.1 200 OK\r\nContent-Length: x\r\n\r\n", NET_PROTOCOL},
        {"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc", NET_CLOSED},
        {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nab", NET_CLOSED},
        {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", NET_PROTOCOL},
        {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nab\r\n0\r\n\r\n", NET_TOO_BIG},
        {"HTTP/1.1 200 OK\r\n", NET_CLOSED},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].reply;
        Arena *a = arena_new();
        Script script[] = {{.reply = cases[i].reply, .close = true}};
        Raw *raw = raw_start(a, script, 1);
        HttpClient *c = http_client_new();
        HttpReply r;
        Err err = {};
        CHECK(!get(a, c, url_of(a, raw->port, "/"), &r, &err));
        CHECK_INT(err.kind, cases[i].kind);
        CHECK(err.msg.len > 10);
        http_client_free(c);
        raw_stop(raw);
        buf_free(&raw->seen);
        arena_free(a);
    }
    // Endless headers, and a line without end.
    for (int variant = 0; variant < 2; variant++) {
        Arena *a = arena_new();
        Buf b = {};
        buf_str(&b, S("HTTP/1.1 200 OK\r\n"));
        for (int i = 0; i < (variant ? 40000 : 300); i++) buf_str(&b, variant ? S("xxxx") : S("a: b\r\n"));
        buf_char(&b, '\0');
        Script script[] = {{.reply = b.ptr, .close = true}};
        Raw *raw = raw_start(a, script, 1);
        HttpClient *c = http_client_new();
        HttpReply r;
        Err err = {};
        CHECK(!get(a, c, url_of(a, raw->port, "/"), &r, &err));
        CHECK_INT(err.kind, NET_TOO_BIG);
        http_client_free(c);
        raw_stop(raw);
        buf_free(&raw->seen);
        buf_free(&b);
        arena_free(a);
    }
}

typedef struct Count {
    size_t bytes, stop_after;
    bool in_order;
} Count;

static bool count_data(void *ctx, Str data) {
    Count *count = ctx;
    for (size_t i = 0; i < data.len; i++)
        if (data.ptr[i] != (char)('a' + (count->bytes + i) % 26)) count->in_order = false;
    count->bytes += data.len;
    return count->bytes < count->stop_after;
}

TEST(limits_and_streams_the_body) {
    Server s = start();
    Arena *a = arena_new();
    HttpClient *c = http_client_new();
    HttpReply r;
    Err err = {};
    HttpCall call = {.url = url_of(a, s.port, "/big")};
    REQUIRE(http_call(a, c, &call, &r, &err));
    CHECK_INT(r.body.len, 8 << 20);
    call.max_body = (8 << 20) - 1;
    CHECK(!http_call(a, c, &call, &r, &err));
    CHECK_INT(err.kind, NET_TOO_BIG);
    Count count = {.stop_after = SIZE_MAX, .in_order = true};
    call.on_data = count_data;
    call.data_ctx = &count;
    REQUIRE(http_call(a, c, &call, &r, &err)); // max_body does not count here
    CHECK_INT(count.bytes, 8 << 20);
    CHECK(count.in_order);
    CHECK_INT(r.body.len, 0);
    count = (Count){.stop_after = 100000, .in_order = true};
    CHECK(!http_call(a, c, &call, &r, &err));
    CHECK_INT(err.kind, NET_CANCELLED);
    CHECK(count.bytes < 1 << 20);
    REQUIRE(get(a, c, url_of(a, s.port, "/who"), &r, &err));
    // Without a length.
    static const Script script[] = {{.reply = "HTTP/1.1 200 OK\r\n\r\n0123456789", .close = true}};
    Raw *raw = raw_start(a, script, 1);
    CHECK(!http_call(a, c, &(HttpCall){.url = url_of(a, raw->port, "/"), .max_body = 9}, &r, &err));
    CHECK_INT(err.kind, NET_TOO_BIG);
    raw_stop(raw);
    buf_free(&raw->seen);
    http_client_free(c);
    arena_free(a);
    stop(&s);
}

static void fire_later(void *arg) {
    sleep_ms(200);
    cancel_fire(arg);
}

TEST(keeps_its_time_limits) {
    static const Script silent[] = {{.delay_ms = 1500}};
    static const Script stalls[] = {{.reply = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nab"}};
    Arena *a = arena_new();
    HttpReply r;
    Err err = {};
    for (int variant = 0; variant < 3; variant++) {
        Raw *raw = raw_start(a, variant == 1 ? stalls : silent, 1);
        HttpClient *c = http_client_new();
        Cancel *cancel = cancel_new();
        HttpCall call = {.url = url_of(a, raw->port, "/"), .timeout_ms = 10000, .cancel = cancel};
        Thread *t = nullptr;
        if (variant == 0) call.timeout_ms = 200;
        if (variant == 1) call.idle_timeout_ms = 200;
        if (variant == 2) t = thread_start("cancel", fire_later, cancel);
        int64_t began = mono_ms();
        CHECK(!http_call(a, c, &call, &r, &err));
        CHECK_INT(err.kind, variant == 2 ? NET_CANCELLED : NET_TIMEOUT);
        CHECK(mono_ms() - began >= 150 && mono_ms() - began < 1200);
        thread_join(t);
        cancel_unref(cancel);
        http_client_free(c);
        raw_stop(raw);
        buf_free(&raw->seen);
    }
    arena_free(a);
}

TEST(follows_redirects) {
    Server s = start(), elsewhere = start();
    Arena *a = arena_new();
    HttpReply r;
    Err err = {};
    static const struct {
        int status;
        const char *location, *method, *seen;
        bool keeps_body;
    } cases[] = {
        {302, "/show", "GET", "GET /show\n", false},
        {301, "/show?x=1", "POST", "GET /show?x=1\n", false},
        {303, "/show", "PUT", "GET /show\n", false},
        {307, "/show", "POST", "POST /show\n", true},
        {308, "show", "POST", "POST /dir/show\n", true},
        {302, "../show", "GET", "GET /show\n", false},
        {302, "./a/../show#f", "GET", "GET /dir/show\n", false},
        {302, "?y", "GET", "GET /dir/start?y\n", false},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].location;
        Str reply = str_fmt(a, "HTTP/1.1 %d Moved\r\nLocation: %s\r\nContent-Length: 4\r\n\r\ngone", cases[i].status,
                            cases[i].location);
        // The target answers with what it was asked.
        static const char *const found = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
        Script script[] = {{.reply = reply.ptr}, {.reply = found}};
        Raw *raw = raw_start(a, script, 2);
        HttpClient *c = http_client_new();
        HttpCall call = {.method = cases[i].method,
                         .url = url_of(a, raw->port, "/dir/start"),
                         .body = str_eq(str_from(cases[i].method), S("GET")) ? S("") : S("DATA"),
                         .max_redirects = 3};
        CHECK(http_call(a, c, &call, &r, &err));
        CHECK_INT(r.status, 200);
        CHECK_INT(atomic_load(&raw->connections), 1);
        http_client_free(c);
        raw_stop(raw);
        Str seen = buf_view(&raw->seen);
        ptrdiff_t second = str_find(str_from_pos(seen, 10), S(" HTTP/1.1\r\n"));
        CHECK(second >= 0);
        Str want = str_from(cases[i].seen);
        want.len--;
        CHECK(str_has(seen, str_fmt(a, "%.*s HTTP/1.1\r\n", STR_ARG(want))));
        CHECK(str_ends(seen, S("DATA")) == cases[i].keeps_body);
        buf_free(&raw->seen);
    }
    test_context = "other origin";
    Str away = str_fmt(a, "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:%u/show\r\nContent-Length: 0\r\n\r\n",
                       elsewhere.port);
    Script script[] = {{.reply = away.ptr}};
    Raw *raw = raw_start(a, script, 1);
    HttpClient *c = http_client_new();
    HttpCall call = {.url = url_of(a, raw->port, "/"), .max_redirects = 1};
    header_set(a, &call.headers, "Authorization", S("Bearer SECRET"));
    header_set(a, &call.headers, "Cookie", S("k=v"));
    header_set(a, &call.headers, "X-Kept", S("yes"));
    REQUIRE(http_call(a, c, &call, &r, &err));
    CHECK(!str_has(r.body, S("SECRET")));
    CHECK(!str_has(r.body, S("cookie=")));
    CHECK(str_has(r.body, S("x-kept=yes")));
    CHECK_STR(r.final_url, url_of(a, elsewhere.port, "/show"));
    // Not followed: the redirect itself is the answer.
    call.max_redirects = 0;
    REQUIRE(http_call(a, c, &call, &r, &err));
    CHECK_INT(r.status, 302);
    CHECK_STR(header_get(&r.headers, "location"), url_of(a, elsewhere.port, "/show"));
    raw_stop(raw);
    buf_free(&raw->seen);
    // A loop.
    static const Script loop[] = {{.reply = "HTTP/1.1 302 Found\r\nLocation: /again\r\nContent-Length: 0\r\n\r\n"}};
    raw = raw_start(a, loop, 1);
    CHECK(!http_call(a, c, &(HttpCall){.url = url_of(a, raw->port, "/"), .max_redirects = 4}, &r, &err));
    CHECK_INT(err.kind, NET_PROTOCOL);
    CHECK_INT(atomic_load(&raw->requests), 5);
    // A streamed body cannot be sent twice.
    static const Script again[] = {
        {.reply = "HTTP/1.1 307 Temporary\r\nLocation: /again\r\nContent-Length: 0\r\n\r\n"}};
    Raw *third = raw_start(a, again, 1);
    Chunks chunks = {S("data"), 4};
    HttpCall streamed = {.method = "PUT",
                         .url = url_of(a, third->port, "/"),
                         .body_next = next_piece,
                         .body_ctx = &chunks,
                         .content_length = 4,
                         .max_redirects = 3};
    REQUIRE(http_call(a, c, &streamed, &r, &err));
    CHECK_INT(r.status, 307);
    CHECK_INT(atomic_load(&third->requests), 1);
    http_client_free(c);
    raw_stop(raw);
    raw_stop(third);
    buf_free(&raw->seen);
    buf_free(&third->seen);
    arena_free(a);
    stop(&s);
    stop(&elsewhere);
}

TEST(takes_an_answer_that_comes_before_the_body_is_sent) {
    static const Script script[] = {
        {.reply = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 2\r\nConnection: close\r\n\r\nno", .close = true}};
    Arena *a = arena_new();
    Raw *raw = raw_start(a, script, 1);
    raw->head_only = true;
    HttpClient *c = http_client_new();
    size_t n = 32 << 20;
    char *data = arena_alloc(a, n);
    HttpReply r;
    Err err = {};
    CHECK(http_call(
        a, c, &(HttpCall){.method = "PUT", .url = url_of(a, raw->port, "/"), .body = {data, n}, .timeout_ms = 10000},
        &r, &err));
    CHECK_INT(r.status, 401);
    http_client_free(c);
    raw_stop(raw);
    buf_free(&raw->seen);
    arena_free(a);
}

TEST(refuses_bad_calls) {
    Arena *a = arena_new();
    HttpClient *c = http_client_new();
    HttpReply r;
    Err err = {};
    static const char *const urls[] = {
        "ftp://x/",           "x",           "http://", "http://a b/", "http://u:p@h/", "http://h:99999/",
        "http://h/a\r\nX: y", "http://[::1/"};
    for (size_t i = 0; i < COUNT_OF(urls); i++) CHECK(!get(a, c, str_from(urls[i]), &r, &err));
    HttpCall call = {.url = S("http://127.0.0.1:1/")};
    header_set(a, &call.headers, "X", S("a\r\nEvil: 1"));
    CHECK(!http_call(a, c, &call, &r, &err));
    CHECK_INT(err.kind, NET_OTHER);
    call.headers = (Headers){};
    header_set(a, &call.headers, "X Y", S("1"));
    CHECK(!http_call(a, c, &call, &r, &err));
    call.headers = (Headers){};
    header_set(a, &call.headers, "Content-Length", S("5"));
    CHECK(!http_call(a, c, &call, &r, &err));
    call.headers = (Headers){};
    call.method = "GET /x";
    CHECK(!http_call(a, c, &call, &r, &err));
    call.method = nullptr;
    CHECK(!http_call(a, c, &call, &r, &err));
    CHECK_INT(err.kind, NET_REFUSED);
    // A streamed body that does not have the length it was said to have.
    static const Script script[] = {{.reply = OK_EMPTY}};
    Raw *raw = raw_start(a, script, 1);
    for (int length = 3; length <= 5; length += 2) {
        Chunks chunks = {S("four"), 2};
        HttpCall streamed = {.method = "PUT",
                             .url = url_of(a, raw->port, "/"),
                             .body_next = next_piece,
                             .body_ctx = &chunks,
                             .content_length = (uint64_t)length,
                             .timeout_ms = 1000};
        CHECK(!http_call(a, c, &streamed, &r, &err));
    }
    http_client_free(c);
    raw_stop(raw);
    buf_free(&raw->seen);
    arena_free(a);
}

TEST(mutated_answers_do_no_harm) {
    static const char *const seeds[] = {
        "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nabcd",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nabcd\r\n0\r\nT: 1\r\n\r\n",
        "HTTP/1.1 302 Found\r\nLocation: ../x?y=1\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.0 200 OK\r\n\r\nrest",
    };
    uint64_t state = 0x2545f4914f6cdd1du;
    Arena *a = arena_new(), *each = arena_new();
    char reply[256];
    Script script[] = {{.reply = reply, .close = true}};
    Raw *raw = raw_start(a, script, 1);
    int answered = 0, failed = 0;
    for (int i = 0; i < 1200; i++) {
        lock(&raw->script_lock);
        const char *seed = seeds[i % COUNT_OF(seeds)];
        size_t len = strlen(seed);
        memcpy(reply, seed, len + 1);
        for (int changes = 1 + i % 5; changes; changes--) {
            state ^= state << 13, state ^= state >> 7, state ^= state << 17;
            size_t at = state % len;
            switch (state >> 32 & 3) {
            case 0: reply[at] = (char)(1 + (state >> 40) % 255); break;
            case 1: reply[at + 1] = '\0'; break;
            case 2: reply[at] = "\r\n :/0;"[state >> 40 & 7] ? "\r\n :/0;"[state >> 40 & 7] : '-'; break;
            default: memmove(reply + at, reply + at + 1, strlen(reply + at)); break;
            }
            len = strlen(reply);
            if (!len) reply[0] = 'H', reply[1] = '\0', len = 1;
        }
        unlock(&raw->script_lock);
        HttpClient *c = http_client_new();
        HttpReply r;
        Err err = {};
        arena_reset(each);
        Str url = url_of(each, raw->port, "/");
        // Redirects are not followed: a mutated Location could name a host outside this machine.
        if (http_call(each, c, &(HttpCall){.url = url, .timeout_ms = 2000}, &r, &err))
            answered++;
        else
            failed++;
        http_client_free(c);
    }
    CHECK(answered > 50 && failed > 50);
    raw_stop(raw);
    buf_free(&raw->seen);
    arena_free(a);
    arena_free(each);
}

TEST_MAIN
