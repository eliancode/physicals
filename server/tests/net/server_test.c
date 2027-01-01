// The HTTP server over real sockets on 127.0.0.1: the bytes it answers (as the Rust server did), what it refuses, its
// limits and time limits, shutting down, curl, and mutated requests.
#include "net/internal.h"
#include "test.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

// ---- the routes under test ------------------------------------------------------------------------------------------

static atomic_int slow_started, slow_finished;

static void hello(void *ctx, HttpReq *req, HttpRes *res) {
    res_text(res, 200, "application/json", S("{\"hello\":true}"));
}

static void echo(void *ctx, HttpReq *req, HttpRes *res) {
    if (req->body_too_big) {
        res_text(res, 413, "text/plain", S("too big"));
        return;
    }
    res_text(res, 200, "text/plain", req->body);
}

static void params(void *ctx, HttpReq *req, HttpRes *res) {
    Str id = req_param(req, "id"), q = req_query(req, "q");
    res_text(res, 200, "text/plain",
             str_fmt(req->a, "%s id=[%.*s] q=[%.*s]%s path=%.*s peer=%.*s", (const char *)ctx, STR_ARG(id), STR_ARG(q),
                     str_is_some(q) ? "" : " none", STR_ARG(req->path), STR_ARG(req->peer)));
}

static void headers(void *ctx, HttpReq *req, HttpRes *res) {
    Buf b = {};
    list_for(const Header, it, &req->headers) buf_fmt(&b, "%.*s=%.*s;", STR_ARG(it->name), STR_ARG(it->value));
    header_set(res->a, &res->headers, "Access-Control-Allow-Origin", S("*"));
    res_text(res, 200, "text/plain", buf_take(&b, req->a));
}

static void no_content(void *ctx, HttpReq *req, HttpRes *res) { res->status = 204; }

static void injects(void *ctx, HttpReq *req, HttpRes *res) {
    header_set(res->a, &res->headers, "x-bad", S("a\r\nset-cookie: x"));
}

static void closes(void *ctx, HttpReq *req, HttpRes *res) {
    header_set(res->a, &res->headers, "connection", S("close"));
}

static void big(void *ctx, HttpReq *req, HttpRes *res) {
    size_t n = 8 << 20;
    char *text = arena_alloc(res->a, n);
    for (size_t i = 0; i < n; i++) text[i] = (char)('a' + i % 26);
    res_text(res, 200, "application/octet-stream", (Str){text, n});
}

static void slow(void *ctx, HttpReq *req, HttpRes *res) {
    atomic_fetch_add(&slow_started, 1);
    uint64_t ms = 1500;
    str_to_u64(req_query(req, "ms"), &ms);
    sleep_ms((int64_t)ms);
    atomic_fetch_add(&slow_finished, 1);
    res_text(res, 200, "text/plain", S("done"));
}

static void missing(void *ctx, HttpReq *req, HttpRes *res) {
    res_text(res, 404, "application/json", str_fmt(req->a, "{\"missing\":\"%.*s\"}", STR_ARG(req->path)));
}

static void not_allowed(void *ctx, HttpReq *req, HttpRes *res) {
    res_text(res, 405, "application/json", S("{\"code\":\"method_not_allowed\"}"));
}

static Router *routes(Arena *a) {
    Router *r = router_new(a);
    router_add(r, "GET", "/hello", hello, nullptr, 0);
    router_add(r, "POST", "/echo", echo, nullptr, 100);
    router_add(r, "POST", "/large", echo, nullptr, 4 << 20);
    router_add(r, "GET", "/items/{id}", params, (char *)"item", 0);
    router_add(r, "DELETE", "/items/{id}", params, (char *)"delete", 0);
    router_add(r, "GET", "/items/special", params, (char *)"special", 0);
    router_add(r, "POST", "/items/{id}/act", params, (char *)"act", 0);
    router_add(r, "GET", "/list", params, (char *)"list", 0);
    router_add(r, "POST", "/list", params, (char *)"add", 0);
    router_add(r, "GET", "/headers", headers, nullptr, 0);
    router_add(r, "OPTIONS", "/none", no_content, nullptr, 0);
    router_add(r, "GET", "/inject", injects, nullptr, 0);
    router_add(r, "GET", "/closes", closes, nullptr, 0);
    router_add(r, "GET", "/big", big, nullptr, 0);
    router_add(r, "GET", "/slow", slow, nullptr, 0);
    router_fallback(r, missing, nullptr);
    router_method_not_allowed(r, not_allowed, nullptr);
    return r;
}

typedef struct Server {
    Arena *a;
    Cancel *shutdown;
    HttpServer *http;
    uint16_t port;
    bool joined;
} Server;

static const HttpLimits PATIENT = {
    .head_ms = 20000, .keep_alive_ms = 20000, .body_idle_ms = 20000, .write_idle_ms = 20000};

static Server start(HttpLimits limits, int max_conns) {
    Server s = {.a = arena_new(), .shutdown = cancel_new()};
    Err err = {};
    int fd = tcp_listen(s.a, S("127.0.0.1"), 0, &err);
    if (fd < 0) die("listen: %.*s", STR_ARG(err.msg));
    s.port = socket_port(fd);
    s.http = http_serve_with(fd, routes(s.a), max_conns, s.shutdown, limits);
    return s;
}

static void stop(Server *s) {
    cancel_fire(s->shutdown);
    if (!s->joined) http_server_join(s->http, 5000);
    cancel_unref(s->shutdown);
    arena_free(s->a);
}

// ---- a client that sends exactly what it is told --------------------------------------------------------------------

static int dial(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fd < 0 || connect(fd, (struct sockaddr *)&at, sizeof at) != 0) die("cannot connect to the test server");
    return fd;
}

static void send_all(int fd, Str data) {
    for (size_t at = 0; at < data.len;) {
        ssize_t n = send(fd, data.ptr + at, data.len - at, MSG_NOSIGNAL);
        if (n <= 0) return; // the server may answer and close before everything is there
        at += (size_t)n;
    }
}

// Reads until the server closes (*closed) or nothing more comes for quiet_ms.
static Str receive(Arena *a, int fd, int quiet_ms, bool *closed) {
    struct timeval limit = {.tv_sec = quiet_ms / 1000, .tv_usec = (quiet_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    Buf b = {};
    char chunk[65536];
    ssize_t n;
    while ((n = recv(fd, chunk, sizeof chunk, 0)) > 0) buf_add(&b, chunk, (size_t)n);
    if (closed) *closed = n == 0 || (n < 0 && errno != EAGAIN);
    return buf_take(&b, a);
}

// Sends the request and returns everything up to the close, without the date lines.
static Str strip_dates(Arena *a, Str text) {
    Buf b = {};
    for (;;) {
        ptrdiff_t at = str_find(text, S("date: "));
        if (at < 0) break;
        buf_str(&b, str_sub(text, 0, (size_t)at));
        Str rest = str_from_pos(text, (size_t)at);
        ptrdiff_t end = str_find(rest, S("\r\n"));
        if (end != 35) buf_str(&b, S("BAD DATE\r\n")); // "date: Sun, 27 Dec 2026 13:40:34 GMT"
        text = str_from_pos(rest, (size_t)end + 2);
    }
    buf_str(&b, text);
    return buf_take(&b, a);
}

static Str ask(Arena *a, const Server *s, Str request, int quiet_ms, bool *closed) {
    int fd = dial(s->port);
    send_all(fd, request);
    Str got = strip_dates(a, receive(a, fd, quiet_ms, closed));
    close(fd);
    return got;
}

static int status_of(Str answer) {
    return answer.len >= 12 ? (answer.ptr[9] - '0') * 100 + (answer.ptr[10] - '0') * 10 + (answer.ptr[11] - '0') : 0;
}

static int count(Str text, Str what) {
    int n = 0;
    for (ptrdiff_t at; (at = str_find(text, what)) >= 0; n++) text = str_from_pos(text, (size_t)at + what.len);
    return n;
}

static Str body_of(Str answer) {
    ptrdiff_t at = str_find(answer, S("\r\n\r\n"));
    return at < 0 ? STR_NONE : str_from_pos(answer, (size_t)at + 4);
}

// ---- tests ----------------------------------------------------------------------------------------------------------

#define HELLO "content-type: application/json\r\ncontent-length: 14\r\n"

TEST(answers_byte_for_byte) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    bool closed;
    CHECK_STR(ask(a, &s, S("GET /hello HTTP/1.1\r\nHost: x\r\n\r\n"), 400, &closed),
              S("HTTP/1.1 200 OK\r\n" HELLO "\r\n{\"hello\":true}"));
    CHECK(!closed);
    CHECK_STR(ask(a, &s, S("GET /hello HTTP/1.1\r\nConnection: close\r\n\r\n"), 5000, &closed),
              S("HTTP/1.1 200 OK\r\n" HELLO "connection: close\r\n\r\n{\"hello\":true}"));
    CHECK(closed);
    CHECK_STR(ask(a, &s, S("GET /hello HTTP/1.0\r\n\r\n"), 5000, &closed),
              S("HTTP/1.0 200 OK\r\n" HELLO "\r\n{\"hello\":true}"));
    CHECK(closed);
    CHECK_STR(ask(a, &s, S("GET /hello HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"), 400, &closed),
              S("HTTP/1.0 200 OK\r\n" HELLO "connection: keep-alive\r\n\r\n{\"hello\":true}"));
    CHECK(!closed);
    CHECK_STR(ask(a, &s, S("HEAD /hello HTTP/1.1\r\n\r\n"), 400, &closed), S("HTTP/1.1 200 OK\r\n" HELLO "\r\n"));
    CHECK_STR(
        ask(a, &s, S("POST /hello HTTP/1.1\r\nContent-Length: 0\r\n\r\n"), 400, &closed),
        S("HTTP/1.1 405 Method Not Allowed\r\ncontent-type: application/json\r\nallow: GET,HEAD\r\ncontent-length: 29\r\n\r\n{\"code\":\"method_not_allowed\"}"));
    CHECK_STR(ask(a, &s, S("OPTIONS /none HTTP/1.1\r\n\r\n"), 400, &closed), S("HTTP/1.1 204 No Content\r\n\r\n"));
    CHECK_STR(
        ask(a, &s, S("GET /headers HTTP/1.1\r\nX-One:  a b \r\nX-two:\r\n\r\n"), 400, &closed),
        S("HTTP/1.1 200 OK\r\naccess-control-allow-origin: *\r\ncontent-type: text/plain\r\ncontent-length: 17\r\n\r\nx-one=a b;x-two=;"));
    // A handler cannot split the answer.
    Str got = ask(a, &s, S("GET /inject HTTP/1.1\r\nConnection: close\r\n\r\n"), 5000, &closed);
    CHECK_INT(status_of(got), 500);
    CHECK(!str_has(got, S("set-cookie")));
    got = ask(a, &s, S("GET /closes HTTP/1.1\r\n\r\n"), 5000, &closed);
    CHECK(closed);
    CHECK_INT(count(got, S("connection: close")), 1);
    arena_free(a);
    stop(&s);
}

TEST(routes_like_axum) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    static const struct {
        const char *method, *target;
        int status;
        const char *body, *allow;
    } cases[] = {
        {"GET", "/items/a%20b?q=x+y%21", 200, "item id=[a b] q=[x y!] path=/items/a%20b peer=127.0.0.1", nullptr},
        {"GET", "/items/%2F", 200, "item id=[/] q=[] none path=/items/%2F peer=127.0.0.1", nullptr},
        {"GET", "/items/%zz", 200, "item id=[%zz] q=[] none path=/items/%zz peer=127.0.0.1", nullptr},
        {"GET", "/items/special", 200, "special id=[] q=[] none path=/items/special peer=127.0.0.1", nullptr},
        {"DELETE", "/items/special", 405, "{\"code\":\"method_not_allowed\"}", "GET,HEAD"},
        {"GET", "/items/x?q=%ff&other", 200, "item id=[x] q=[\xEF\xBF\xBD] path=/items/x peer=127.0.0.1", nullptr},
        {"GET", "/items/x?qq=1&q", 200, "item id=[x] q=[] path=/items/x peer=127.0.0.1", nullptr},
        {"GET", "/items/x#q=1", 200, "item id=[x] q=[] none path=/items/x peer=127.0.0.1", nullptr},
        {"POST", "/items//act", 200, "act id=[] q=[] none path=/items//act peer=127.0.0.1", nullptr},
        {"GET", "/items/", 404, "{\"missing\":\"/items/\"}", nullptr},
        {"GET", "/items/a/b", 404, "{\"missing\":\"/items/a/b\"}", nullptr},
        {"GET", "/hello/", 404, "{\"missing\":\"/hello/\"}", nullptr},
        {"GET", "//hello", 404, "{\"missing\":\"//hello\"}", nullptr},
        {"GET", "/%68ello", 404, "{\"missing\":\"/%68ello\"}", nullptr},
        {"GET", "http://example.com/hello", 200, "{\"hello\":true}", nullptr},
        {"GET", "hello", 404, "{\"missing\":\"\"}", nullptr},
        {"OPTIONS", "*", 404, "{\"missing\":\"*\"}", nullptr},
        {"get", "/hello", 405, "{\"code\":\"method_not_allowed\"}", "GET,HEAD"},
        {"PUT", "/list", 405, "{\"code\":\"method_not_allowed\"}", "GET,HEAD,POST"},
        {"PUT", "/items/1", 405, "{\"code\":\"method_not_allowed\"}", "GET,HEAD,DELETE"},
        {"GET", "/items/%ff", 400, "Invalid URL: Invalid UTF-8 in `id`", nullptr},
        {"PUT", "/items/%ff", 405, "{\"code\":\"method_not_allowed\"}", "GET,HEAD,DELETE"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].target;
        Str got =
            ask(a, &s, str_fmt(a, "%s %s HTTP/1.1\r\nConnection: close\r\n\r\n", cases[i].method, cases[i].target),
                5000, nullptr);
        CHECK_INT(status_of(got), cases[i].status);
        CHECK_STR(body_of(got), str_from(cases[i].body));
        if (cases[i].allow)
            CHECK(str_has(got, str_fmt(a, "\r\nallow: %s\r\n", cases[i].allow)));
        else
            CHECK(!str_has(got, S("\r\nallow:")));
    }
    arena_free(a);
    stop(&s);
}

TEST(dispatches_without_a_socket) {
    Arena *a = arena_new();
    Router *r = routes(a);
    HttpReq req = {.a = a, .method = S("GET"), .path = S("/items/7"), .query = STR_NONE, .peer = S("test")};
    HttpRes res = {};
    router_dispatch(r, &req, &res);
    CHECK_INT(res.status, 200);
    CHECK_STR(res.body, S("item id=[7] q=[] none path=/items/7 peer=test"));
    Router *bare = router_new(a);
    router_add(bare, "GET", "/x", hello, nullptr, 0);
    req.path = S("/y");
    res = (HttpRes){};
    router_dispatch(bare, &req, &res);
    CHECK_INT(res.status, 404);
    req.path = S("/x");
    req.method = S("POST");
    res = (HttpRes){};
    router_dispatch(bare, &req, &res);
    CHECK_INT(res.status, 405);
    CHECK_STR(header_get(&res.headers, "Allow"), S("GET,HEAD"));
    size_t max;
    CHECK(router_max_body(r, S("POST"), S("/echo"), &max) && max == 100);
    CHECK(router_max_body(r, S("HEAD"), S("/hello"), &max) && max == 2 << 20);
    CHECK(!router_max_body(r, S("POST"), S("/nothing"), &max) && max == 2 << 20);
    arena_free(a);
}

TEST(refuses_what_it_must) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    static const struct {
        const char *name, *request;
        int status;
    } cases[] = {
        {"garbage", "garbage\r\n\r\n", 400},
        {"version 9.9", "GET /hello HTTP/9.9\r\n\r\n", 400},
        {"version 1.2", "GET /hello HTTP/1.2\r\n\r\n", 400},
        {"version 0.9", "GET /hello\r\n\r\n", 400},
        {"two spaces", "GET  /hello HTTP/1.1\r\n\r\n", 400},
        {"tab in target", "GET /a\tb HTTP/1.1\r\n\r\n", 400},
        {"bad method", "G(T /hello HTTP/1.1\r\n\r\n", 400},
        {"header without colon", "GET /hello HTTP/1.1\r\nBad Header\r\n\r\n", 400},
        {"space before colon", "GET /hello HTTP/1.1\r\nHost : x\r\n\r\n", 400},
        {"folded line", "GET /hello HTTP/1.1\r\nX: a\r\n b\r\n\r\n", 400},
        {"folded with tab", "GET /hello HTTP/1.1\r\nX: a\r\n\tContent-Length: 3\r\n\r\n", 400},
        {"bare CR", "GET /hello HTTP/1.1\r\nX: a\rContent-Length: 3\r\n\r\n", 400},
        {"lengths differ", "POST /echo HTTP/1.1\r\nContent-Length: 2\r\nContent-Length: 3\r\n\r\nabc", 400},
        {"length list", "POST /echo HTTP/1.1\r\nContent-Length: 2, 2\r\n\r\nab", 400},
        {"negative length", "POST /echo HTTP/1.1\r\nContent-Length: -1\r\n\r\n", 400},
        {"plus length", "POST /echo HTTP/1.1\r\nContent-Length: +2\r\n\r\nab", 400},
        {"huge length", "POST /echo HTTP/1.1\r\nContent-Length: 18446744073709551616\r\n\r\n", 400},
        {"length and chunked",
         "POST /echo HTTP/1.1\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
        {"not chunked", "POST /echo HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n", 400},
        {"chunked twice",
         "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
        {"chunked list", "POST /echo HTTP/1.1\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n", 400},
        {"chunked in 1.0", "POST /echo HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
        {"chunk size", "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\nab\r\n0\r\n\r\n", 400},
        {"chunk size sign", "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n-2\r\nab\r\n0\r\n\r\n", 400},
        {"chunk size overflow",
         "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n10000000000000002\r\nab\r\n0\r\n\r\n", 400},
        {"chunk too long", "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nabc\r\n0\r\n\r\n", 400},
        {"chunk bare LF", "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2\nab\n0\n\n", 400},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].name;
        // What follows must never be read as a second request.
        Str request = str_fmt(a, "%sGET /hello HTTP/1.1\r\n\r\n", cases[i].request);
        bool closed;
        Str got = ask(a, &s, request, 5000, &closed);
        CHECK(closed);
        CHECK_STR(got, S("HTTP/1.1 400 Bad Request\r\nconnection: close\r\ncontent-length: 0\r\n\r\n"));
        CHECK_INT(status_of(got), cases[i].status);
    }
    arena_free(a);
    stop(&s);
}

TEST(accepts_what_hyper_accepted) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    static const char *const cases[] = {
        "GET /hello HTTP/1.1\nHost: x\nConnection: close\n\n",
        "\r\n\r\nGET /hello HTTP/1.1\r\nConnection: close\r\n\r\n",
        "POST /echo HTTP/1.1\r\nContent-Length: 2\r\nContent-Length: 2\r\nConnection: close\r\n\r\nab",
        "GET /hello HTTP/1.1\r\nX: \xc3\xa9\xff\r\nConnection: close\r\n\r\n",
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++)
        CHECK_INT(status_of(ask(a, &s, str_from(cases[i]), 5000, nullptr)), 200);
    arena_free(a);
    stop(&s);
}

TEST(reads_bodies_and_pipelines) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    bool closed;
    Str got = ask(
        a, &s,
        S("POST /echo HTTP/1.1\r\nTransfer-Encoding: Chunked\r\n\r\n3;ext=1\r\nabc\r\nA \r\n0123456789\r\n0\r\nX-Trailer: 1\r\n\r\nPOST /echo HTTP/1.1\r\nContent-Length: 5\r\n\r\nhelloGET /nothing HTTP/1.1\r\nConnection: close\r\n\r\n"),
        5000, &closed);
    CHECK(closed);
    CHECK_INT(count(got, S("HTTP/1.1 200 OK")), 2);
    CHECK(str_has(got, S("\r\n\r\nabc0123456789HTTP/1.1 200 OK")));
    CHECK(str_has(got, S("\r\n\r\nhelloHTTP/1.1 404 Not Found")));
    // A body sent to a route that does not exist is read, and the connection goes on.
    got =
        ask(a, &s,
            S("POST /nothing HTTP/1.1\r\nContent-Length: 2\r\n\r\n{}GET /hello HTTP/1.1\r\nConnection: close\r\n\r\n"),
            5000, &closed);
    CHECK_INT(count(got, S("HTTP/1.1 ")), 2);
    CHECK_INT(status_of(got), 404);
    // Byte by byte.
    int fd = dial(s.port);
    Str slowly =
        S("POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n4\r\nwxyz\r\n0\r\n\r\n");
    for (size_t i = 0; i < slowly.len; i++) {
        send_all(fd, str_sub(slowly, i, i + 1));
        if (i % 8 == 0) sleep_ms(1);
    }
    CHECK_STR(body_of(receive(a, fd, 5000, nullptr)), S("wxyz"));
    close(fd);
    arena_free(a);
    stop(&s);
}

TEST(limits_the_body) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    bool closed;
    Str ok = str_fmt(a, "POST /echo HTTP/1.1\r\nConnection: close\r\nContent-Length: 100\r\n\r\n%0100d", 7);
    CHECK_INT(status_of(ask(a, &s, ok, 5000, nullptr)), 200);
    // Too long by its length: answered without reading it, even when it never comes.
    Str got = ask(a, &s, S("POST /echo HTTP/1.1\r\nContent-Length: 9000000\r\n\r\nabc"), 5000, &closed);
    CHECK(closed);
    CHECK_STR(
        got,
        S("HTTP/1.1 413 Payload Too Large\r\ncontent-type: text/plain\r\ncontent-length: 7\r\nconnection: close\r\n\r\ntoo big"));
    // Sent in full: the answer still arrives.
    Buf b = {};
    buf_str(&b, S("POST /large HTTP/1.1\r\nContent-Length: 6000000\r\n\r\n"));
    for (int i = 0; i < 600000; i++) buf_str(&b, S("0123456789"));
    buf_str(&b, S("GET /hello HTTP/1.1\r\n\r\n"));
    got = ask(a, &s, buf_view(&b), 5000, &closed);
    buf_free(&b);
    CHECK_INT(status_of(got), 413);
    CHECK_INT(count(got, S("HTTP/1.1 ")), 1);
    // Chunks that add up to too much.
    got = ask(
        a, &s,
        str_fmt(a, "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3c\r\n%060d\r\n3c\r\n%060d\r\n0\r\n\r\n",
                1, 2),
        5000, &closed);
    CHECK_INT(status_of(got), 413);
    CHECK(closed);
    // A fallback does not read an oversized body either.
    got = ask(a, &s, S("POST /nothing HTTP/1.1\r\nContent-Length: 9000000\r\n\r\n"), 5000, &closed);
    CHECK_INT(status_of(got), 404);
    CHECK(closed);
    arena_free(a);
    stop(&s);
}

TEST(limits_chunk_extensions_and_trailers) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    for (int trailers = 0; trailers < 2; trailers++) {
        Buf b = {};
        buf_str(&b, S("POST /echo HTTP/1.1\r\nConnection: close\r\nTransfer-Encoding: chunked\r\n\r\n"));
        if (trailers) buf_str(&b, S("1\r\nx\r\n0\r\n"));
        for (int i = 0; i < 20; i++) {
            if (trailers)
                buf_fmt(&b, "T%d: %01000d\r\n", i, 0);
            else
                buf_fmt(&b, "1;e=%01000d\r\nx\r\n", 0);
        }
        buf_str(&b, trailers ? S("\r\n") : S("0\r\n\r\n"));
        CHECK_INT(status_of(ask(a, &s, buf_view(&b), 5000, nullptr)), 400);
        buf_free(&b);
    }
    arena_free(a);
    stop(&s);
}

TEST(expect_continue) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    int fd = dial(s.port);
    send_all(fd, S("POST /echo HTTP/1.1\r\nContent-Length: 2\r\nExpect: 100-continue\r\n\r\n"));
    CHECK_STR(receive(a, fd, 500, nullptr), S("HTTP/1.1 100 Continue\r\n\r\n"));
    send_all(fd, S("ok"));
    Str got = receive(a, fd, 500, nullptr);
    CHECK_INT(status_of(got), 200);
    CHECK_STR(body_of(got), S("ok"));
    // Nobody would read the body: no invitation, and the connection ends.
    bool closed;
    send_all(fd, S("POST /nothing HTTP/1.1\r\nContent-Length: 2\r\nExpect: 100-continue\r\n\r\n"));
    got = receive(a, fd, 5000, &closed);
    CHECK_INT(status_of(got), 404);
    CHECK(closed);
    close(fd);
    arena_free(a);
    stop(&s);
}

TEST(limits_the_head) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    Buf b = {};
    for (int n = 100; n <= 101; n++) {
        b.len = 0;
        buf_str(&b, S("GET /hello HTTP/1.1\r\n"));
        for (int i = 0; i < n - 1; i++) buf_fmt(&b, "a%d: b\r\n", i);
        buf_str(&b, S("Connection: close\r\n\r\n"));
        CHECK_INT(status_of(ask(a, &s, buf_view(&b), 5000, nullptr)), n == 100 ? 200 : 431);
    }
    for (int big_one = 0; big_one < 2; big_one++) {
        b.len = 0;
        buf_str(&b, S("GET /hello HTTP/1.1\r\nConnection: close\r\nX: "));
        for (int i = 0; i < (big_one ? 50 : 40); i++)
            for (int j = 0; j < 10000; j++) buf_char(&b, 'a');
        buf_str(&b, S("\r\n\r\n"));
        CHECK_INT(status_of(ask(a, &s, buf_view(&b), 5000, nullptr)), big_one ? 431 : 200);
    }
    for (int length = 65534; length <= 65535; length++) {
        b.len = 0;
        buf_str(&b, S("GET /"));
        for (int i = 1; i < length; i++) buf_char(&b, 'a');
        buf_str(&b, S(" HTTP/1.1\r\nConnection: close\r\n\r\n"));
        CHECK_INT(status_of(ask(a, &s, buf_view(&b), 5000, nullptr)), length == 65534 ? 404 : 414);
    }
    // A request line that never ends.
    b.len = 0;
    for (int i = 0; i < 200000; i++) buf_char(&b, 'G');
    CHECK_INT(status_of(ask(a, &s, buf_view(&b), 5000, nullptr)), 414);
    buf_free(&b);
    arena_free(a);
    stop(&s);
}

TEST(sends_large_answers) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    int fd = dial(s.port);
    send_all(fd, S("GET /big HTTP/1.1\r\nConnection: close\r\n\r\n"));
    sleep_ms(100); // let the socket fill up
    bool closed;
    Str body = body_of(receive(a, fd, 5000, &closed));
    CHECK(closed);
    CHECK_INT(body.len, 8 << 20);
    CHECK(body.len == 8 << 20 && body.ptr[(8 << 20) - 1] == 'a' + ((8 << 20) - 1) % 26);
    close(fd);
    // A client that goes away in the middle of it.
    fd = dial(s.port);
    send_all(fd, S("GET /big HTTP/1.1\r\n\r\n"));
    sleep_ms(50);
    close(fd);
    CHECK_INT(status_of(ask(a, &s, S("GET /hello HTTP/1.1\r\nConnection: close\r\n\r\n"), 5000, nullptr)), 200);
    arena_free(a);
    stop(&s);
}

TEST(drops_slow_and_idle_clients) {
    Server s = start((HttpLimits){.head_ms = 400, .keep_alive_ms = 900, .body_idle_ms = 400, .write_idle_ms = 2000}, 0);
    Arena *a = arena_new();
    static const char *const stuck[] = {"", "GET /hello HTT", "GET /hello HTTP/1.1\r\nX: y\r\n",
                                        "POST /echo HTTP/1.1\r\nContent-Length: 10\r\n\r\nabc",
                                        "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nab"};
    for (size_t i = 0; i < COUNT_OF(stuck); i++) {
        test_context = stuck[i];
        int fd = dial(s.port);
        int64_t began = mono_ms();
        send_all(fd, str_from(stuck[i]));
        bool closed;
        Str got = receive(a, fd, 5000, &closed);
        CHECK(closed);
        CHECK_INT(got.len, 0);
        CHECK(mono_ms() - began >= 350 && mono_ms() - began < 4000);
        close(fd);
    }
    // One byte now and then does not keep a head open.
    int fd = dial(s.port);
    int64_t began = mono_ms();
    send_all(fd, S("GET /hello HTTP/1.1\r\n"));
    bool closed = false;
    for (int i = 0; i < 40 && !closed; i++) {
        send_all(fd, S("x"));
        receive(a, fd, 100, &closed);
    }
    CHECK(closed && mono_ms() - began < 2000);
    close(fd);
    // Between requests the longer limit counts.
    fd = dial(s.port);
    send_all(fd, S("GET /hello HTTP/1.1\r\n\r\n"));
    CHECK_INT(status_of(receive(a, fd, 100, &closed)), 200);
    CHECK(!closed);
    sleep_ms(500);
    send_all(fd, S("GET /hello HTTP/1.1\r\n\r\n"));
    CHECK_INT(status_of(receive(a, fd, 100, &closed)), 200);
    began = mono_ms();
    receive(a, fd, 5000, &closed);
    CHECK(closed && mono_ms() - began >= 600 && mono_ms() - began < 4000);
    close(fd);
    // A handler that takes longer than every limit is not cut off.
    CHECK_STR(body_of(ask(a, &s, S("GET /slow?ms=1500 HTTP/1.1\r\nConnection: close\r\n\r\n"), 10000, nullptr)),
              S("done"));
    arena_free(a);
    stop(&s);
}

TEST(a_handler_finishes_when_its_client_left) {
    Server s = start(PATIENT, 0);
    atomic_store(&slow_started, 0);
    atomic_store(&slow_finished, 0);
    int fd = dial(s.port);
    send_all(fd, S("GET /slow?ms=400 HTTP/1.1\r\n\r\n"));
    for (int i = 0; i < 500 && !atomic_load(&slow_started); i++) sleep_ms(5);
    close(fd);
    for (int i = 0; i < 600 && !atomic_load(&slow_finished); i++) sleep_ms(5);
    CHECK_INT(atomic_load(&slow_finished), 1);
    stop(&s);
}

TEST(holds_the_connection_limit) {
    Server s = start(PATIENT, 2);
    Arena *a = arena_new();
    Str request = S("GET /hello HTTP/1.1\r\n\r\n");
    int first = dial(s.port), second = dial(s.port);
    send_all(first, request);
    send_all(second, request);
    CHECK_INT(status_of(receive(a, first, 300, nullptr)), 200);
    CHECK_INT(status_of(receive(a, second, 300, nullptr)), 200);
    int third = dial(s.port); // waits in the listen queue
    send_all(third, request);
    CHECK_INT(receive(a, third, 300, nullptr).len, 0);
    close(first);
    CHECK_INT(status_of(receive(a, third, 3000, nullptr)), 200);
    close(second);
    close(third);
    arena_free(a);
    stop(&s);
}

typedef struct Stopper {
    Cancel *shutdown;
    int64_t after_ms;
} Stopper;

static void stop_later(void *arg) {
    Stopper *st = arg;
    sleep_ms(st->after_ms);
    cancel_fire(st->shutdown);
}

TEST(shuts_down_after_the_running_requests) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    atomic_store(&slow_started, 0);
    int idle = dial(s.port), busy = dial(s.port);
    send_all(idle, S("GET /hello HTTP/1.1\r\n\r\n"));
    CHECK_INT(status_of(receive(a, idle, 300, nullptr)), 200);
    send_all(busy, S("GET /slow?ms=500 HTTP/1.1\r\n\r\n"));
    for (int i = 0; i < 500 && !atomic_load(&slow_started); i++) sleep_ms(5);
    Stopper st = {s.shutdown, 0};
    Thread *t = thread_start("stop", stop_later, &st);
    bool closed;
    int64_t began = mono_ms();
    receive(a, idle, 5000, &closed);
    CHECK(closed && mono_ms() - began < 400);
    Str got = receive(a, busy, 5000, &closed);
    CHECK(closed);
    CHECK_STR(body_of(got), S("done"));
    CHECK(str_has(got, S("connection: close")));
    thread_join(t);
    http_server_join(s.http, 5000);
    s.joined = true;
    // Nobody listens any more.
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in at = {
        .sin_family = AF_INET, .sin_port = htons(s.port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(connect(fd, (struct sockaddr *)&at, sizeof at) != 0);
    close(fd);
    close(idle);
    close(busy);
    arena_free(a);
    stop(&s);
}

TEST(join_gives_up_after_the_grace_time) {
    Server s = start(PATIENT, 0);
    Arena *a = arena_new();
    atomic_store(&slow_started, 0);
    atomic_store(&slow_finished, 0);
    int fd = dial(s.port);
    send_all(fd, S("GET /slow?ms=2500 HTTP/1.1\r\n\r\n"));
    for (int i = 0; i < 500 && !atomic_load(&slow_started); i++) sleep_ms(5);
    cancel_fire(s.shutdown);
    int64_t began = mono_ms();
    http_server_join(s.http, 200);
    s.joined = true;
    CHECK(mono_ms() - began < 2200);
    bool closed;
    receive(a, fd, 1000, &closed);
    CHECK(closed);
    // The router lives until the handler has returned.
    for (int i = 0; i < 1000 && !atomic_load(&slow_finished); i++) sleep_ms(5);
    CHECK_INT(atomic_load(&slow_finished), 1);
    sleep_ms(100);
    close(fd);
    arena_free(a);
    stop(&s);
}

// ---- curl -----------------------------------------------------------------------------------------------------------

static Str curl(Arena *a, Str input, const char *const *args) {
    ProcSpec spec = {.in = FD_PIPE, .out = FD_PIPE, .err = FD_PIPE};
    list_push(a, &spec.argv, S("curl"));
    Str flags[] = {S("-q"), S("-sS"), S("--noproxy"), S("*"), S("--max-time"), S("10")};
    for (size_t i = 0; i < COUNT_OF(flags); i++) list_push(a, &spec.argv, flags[i]);
    for (; *args; args++) list_push(a, &spec.argv, str_from(*args));
    ProcResult result;
    Err err = {};
    if (!proc_run(a, spec, (ProcLimits){.timeout_ms = 15000, .input = input}, &result, &err)) return STR_NONE;
    if (result.exit_code != 0) CHECK_FAILED("curl: %.*s", STR_ARG(result.err));
    return result.out;
}

TEST(curl_talks_to_it) {
    Arena *a = arena_new();
    if (!str_is_some(find_program(a, S("curl"), env_get("PATH")))) {
        printf("     (no curl here)\n");
        arena_free(a);
        return;
    }
    Server s = start(PATIENT, 0);
    char *base = str_c(a, str_fmt(a, "http://127.0.0.1:%u", s.port));
    char *hello_url = str_c(a, str_fmt(a, "%s/hello", base));
    char *echo_url = str_c(a, str_fmt(a, "%s/large", base));
    CHECK_STR(curl(a, S(""), (const char *[]){hello_url, nullptr}), S("{\"hello\":true}"));
    CHECK(str_starts(curl(a, S(""), (const char *[]){"-I", hello_url, nullptr}), S("HTTP/1.1 200 OK\r\n")));
    // Two requests over one connection.
    Str twice = curl(a, S(""), (const char *[]){"-w", "%{num_connects}", hello_url, hello_url, nullptr});
    CHECK_STR(twice, S("{\"hello\":true}1{\"hello\":true}0"));
    Buf large = {};
    for (int i = 0; i < 200000; i++) buf_str(&large, S("abcdefgh"));
    // curl waits for 100 Continue with a body this large.
    Str got = curl(a, buf_view(&large),
                   (const char *[]){"--data-binary", "@-", "--expect100-timeout", "8", echo_url, nullptr});
    CHECK(str_eq(got, buf_view(&large)));
    buf_free(&large);
    CHECK_STR(
        curl(a, S(""),
             (const char *[]){"-H", "Transfer-Encoding: chunked", "--data-binary", "in chunks", echo_url, nullptr}),
        S("in chunks"));
    CHECK_STR(curl(a, S(""), (const char *[]){"-0", hello_url, nullptr}), S("{\"hello\":true}"));
    stop(&s);
    arena_free(a);
}

// ---- mutated input --------------------------------------------------------------------------------------------------

static uint64_t random_state = 0x9e3779b97f4a7c15u;
static size_t pick(size_t n) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return n ? random_state % n : 0;
}

static const char *const SEEDS[] = {
    "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n",
    "POST /echo HTTP/1.1\r\nContent-Length: 4\r\nExpect: 100-continue\r\n\r\nabcd",
    "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n4;a=b\r\nabcd\r\n0\r\nT: 1\r\n\r\n",
    "GET /items/%41?q=%42&q=2 HTTP/1.0\r\nConnection: keep-alive, x\r\n\r\n",
    "OPTIONS http://h/none?x HTTP/1.1\nA:\n\nGET /headers HTTP/1.1\n\n",
};

static void mutate(Buf *b) {
    static const char *const BITS[] = {"\r\n",
                                       "\n",
                                       "\r",
                                       " ",
                                       ":",
                                       "%",
                                       "%ff",
                                       "?",
                                       "#",
                                       "0",
                                       "-1",
                                       "ffffffffffffffff",
                                       "Content-Length: 5\r\n",
                                       "Transfer-Encoding: chunked\r\n",
                                       "\t",
                                       "\xff",
                                       "HTTP/1.1"};
    b->len = 0;
    buf_str(b, str_from(SEEDS[pick(COUNT_OF(SEEDS))]));
    for (size_t changes = 1 + pick(6); changes; changes--) {
        size_t at = pick(b->len);
        switch (pick(5)) {
        case 0: b->ptr[at] = (char)pick(256); break;
        case 1: b->len = at + 1; break; // truncated
        case 2: {                       // something inserted
            const char *bit = BITS[pick(COUNT_OF(BITS))];
            size_t len = strlen(bit);
            buf_reserve(b, len);
            memmove(b->ptr + at + len, b->ptr + at, b->len - at);
            memcpy(b->ptr + at, bit, len);
            b->len += len;
            break;
        }
        case 3: // something removed
            if (b->len > 1) {
                size_t len = 1 + pick(MIN(b->len - at, 12));
                memmove(b->ptr + at, b->ptr + at + len, b->len - at - len);
                b->len -= len;
                if (!b->len) buf_char(b, 'G');
            }
            break;
        default: { // a part repeated
            size_t len = 1 + pick(MIN(b->len - at, 30));
            buf_reserve(b, len);
            memmove(b->ptr + at + len, b->ptr + at, b->len - at);
            b->len += len;
            break;
        }
        }
    }
}

TEST(mutated_heads_do_no_harm) {
    Arena *a = arena_new();
    Buf b = {};
    int complete = 0, refused = 0;
    for (int i = 0; i < 60000; i++) {
        mutate(&b);
        arena_reset(a);
        // A copy of exactly the length, so that the sanitizer sees a read past the end.
        char *copy = malloc(b.len ? b.len : 1);
        memcpy(copy, b.ptr, b.len);
        HttpHead head;
        ptrdiff_t used = http_parse_head(a, (Str){copy, b.len}, &head);
        free(copy);
        if (used > 0) {
            complete++;
            if ((size_t)used > b.len || head.headers.len > HTTP_MAX_HEADERS || !head.method.len ||
                (head.chunked && head.has_length) || !str_is_some(head.path))
                CHECK_FAILED("a head that should not be: %.*s", (int)b.len, b.ptr);
        } else if (used < 0) {
            refused++;
            if (used != -400 && used != -414 && used != -431) CHECK_FAILED("status %td", used);
        }
    }
    CHECK(complete > 1000 && refused > 1000);
    buf_free(&b);
    arena_free(a);
}

TEST(mutated_requests_do_no_harm) {
    Server s =
        start((HttpLimits){.head_ms = 2000, .keep_alive_ms = 2000, .body_idle_ms = 2000, .write_idle_ms = 2000}, 0);
    Arena *a = arena_new();
    Buf b = {};
    for (int i = 0; i < 1500; i++) {
        mutate(&b);
        arena_reset(a);
        int fd = dial(s.port);
        send_all(fd, buf_view(&b));
        shutdown(fd, SHUT_WR);
        bool closed;
        receive(a, fd, 5000, &closed);
        if (!closed) CHECK_FAILED("the connection stayed open for: %.*s", (int)b.len, b.ptr);
        close(fd);
    }
    CHECK_INT(status_of(ask(a, &s, S("GET /hello HTTP/1.1\r\nConnection: close\r\n\r\n"), 5000, nullptr)), 200);
    buf_free(&b);
    arena_free(a);
    stop(&s);
}

TEST_MAIN
