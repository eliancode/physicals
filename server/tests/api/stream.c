// GET /v1/stream over a real socket on 127.0.0.1: replay, the handover to live rows, holes, lag, ticks, pings and the
// end of the server.
#include "_harness.h"
#include "test.h"
#include <sqlite3.h>

#define WAIT_MS 10000

typedef struct Server {
    Harness *h;
    HttpServer *http;
    uint16_t port;
} Server;

static Server serve(Harness *h) {
    Err err = {};
    int fd = tcp_listen(h->a, S("127.0.0.1"), 0, &err);
    if (fd < 0) die("listen: %.*s", STR_ARG(err.msg));
    uint16_t port = socket_port(fd);
    return (Server){h, http_serve(fd, h->router, 0, h->shutdown), port};
}

static void stop(Server *s) {
    cancel_fire(s->h->shutdown);
    http_server_join(s->http, 5000);
    harness_free(s->h);
}

static Ws *dial(Server *s, const char *query) {
    Err err = {};
    Str url = str_fmt(s->h->a, "ws://127.0.0.1:%u/v1/stream%s", s->port, query);
    Ws *ws = ws_dial(s->h->a, url, WAIT_MS, &err);
    if (!ws) die("dial: %.*s", STR_ARG(err.msg));
    return ws;
}

typedef struct Frame {
    WsKind kind;
    int code;
    Str data;
    Json json;
} Frame;

static Frame next(Ws *ws, Arena *a) {
    Frame f = {};
    f.kind = ws_recv(ws, a, &f.data, &f.code, WAIT_MS, -1);
    Err err = {};
    if (f.kind == WS_TEXT && !json_parse(a, f.data, &f.json, &err)) die("not JSON: %.*s", STR_ARG(f.data));
    return f;
}

// The seq of the next message, which must be a row.
static int64_t next_seq(Ws *ws) {
    Arena *a = arena_new();
    Frame f = next(ws, a);
    int64_t seq = -1;
    if (f.kind != WS_TEXT || !str_eq(json_str(json_get(&f.json, "type")), S("event")) ||
        !json_i64(json_path(&f.json, "event.seq"), &seq))
        CHECK_FAILED("not a row: kind %d %.*s", (int)f.kind, (int)MIN(f.data.len, 300), f.data.ptr);
    arena_free(a);
    return seq;
}

TEST(replays_from_after_then_goes_live) {
    Harness *h = harness_new((Options){});
    log_rows(h, 3);
    Server s = serve(h);
    Ws *ws = dial(&s, "?after=1");
    CHECK_INT(next_seq(ws), 2);
    CHECK_INT(next_seq(ws), 3);
    log_rows(h, 2);
    CHECK_INT(next_seq(ws), 4);
    Frame f = next(ws, h->a);
    CHECK(str_starts(f.data, S("{\"type\":\"event\",\"event\":{\"seq\":5,\"ts\":")));
    CHECK(str_ends(f.data,
                   S("\"stream\":{\"kind\":\"server\"},\"event\":{\"type\":\"server_started\",\"version\":\"1\"}}}")));
    ws_close(ws, 1000, S(""));
    stop(&s);
}

TEST(replays_in_pages_and_a_client_beyond_the_head_gets_nothing_old) {
    Harness *h = harness_new((Options){});
    log_rows(h, 1234);
    Server s = serve(h);
    Ws *ws = dial(&s, "");
    Ws *ahead = dial(&s, "?after=1236");
    for (int want = 1; want <= 1234; want++) REQUIRE(next_seq(ws) == want);
    log_rows(h, 3);
    CHECK_INT(next_seq(ws), 1235);
    CHECK_INT(next_seq(ahead), 1237);
    ws_close(ws, 1000, S(""));
    ws_close(ahead, 1000, S(""));
    stop(&s);
}

static void write_rows(void *arg) {
    Harness *h = arg;
    Arena *a = arena_new();
    for (int i = 0; i < 700; i++) {
        Event event = {.type = EVENT_SERVER_STARTED, .server_started = {.version = S("w")}};
        Err err = {};
        if (!events_append(a, h->events, (StreamId){STREAM_SERVER, S("")}, &event, 1, nullptr, &err)) die("append");
        arena_reset(a);
    }
    arena_free(a);
}

TEST(no_gaps_or_duplicates_at_the_handover) {
    Harness *h = harness_new((Options){});
    log_rows(h, 300);
    Server s = serve(h);
    Thread *writer = thread_start("writer", write_rows, h);
    Ws *ws = dial(&s, "?after=0");
    for (int want = 1; want <= 1000; want++) REQUIRE(next_seq(ws) == want);
    thread_join(writer);
    ws_close(ws, 1000, S(""));
    stop(&s);
}

TEST(a_row_missed_by_the_live_feed_is_filled_from_the_log) {
    Harness *h = harness_new((Options){});
    log_rows(h, 1);
    Server s = serve(h);
    Ws *ws = dial(&s, "?after=0");
    CHECK_INT(next_seq(ws), 1);
    // Another handle on the same file: its rows are not announced to the server's subscribers.
    Err err = {};
    EventStore *other = events_open(h->a, h->events_path, &err);
    REQUIRE(other);
    Event event = {.type = EVENT_SERVER_STARTED, .server_started = {.version = S("quiet")}};
    REQUIRE(events_append(h->a, other, (StreamId){STREAM_SERVER, S("")}, &event, 1, nullptr, &err));
    events_close(other);
    log_rows(h, 1);
    CHECK_INT(next_seq(ws), 2);
    CHECK_INT(next_seq(ws), 3);
    ws_close(ws, 1000, S(""));
    stop(&s);
}

static void insert_unknown(Harness *h) {
    sqlite3 *db = nullptr;
    if (sqlite3_open(str_c(h->a, h->events_path), &db) != SQLITE_OK) die("open");
    sqlite3_busy_timeout(db, 5000);
    if (sqlite3_exec(db,
                     "INSERT INTO events (ts, stream, type, v, data) VALUES (1, 'server', 'from_the_future', 2, "
                     "'{\"type\":\"from_the_future\"}')",
                     nullptr, nullptr, nullptr) != SQLITE_OK)
        die("insert: %s", sqlite3_errmsg(db));
    sqlite3_close(db);
}

TEST(unknown_events_are_skipped_without_dropping_the_stream) {
    Harness *h = harness_new((Options){});
    log_rows(h, 1);
    insert_unknown(h);
    log_rows(h, 1);
    Server s = serve(h);
    Ws *ws = dial(&s, "?after=0");
    CHECK_INT(next_seq(ws), 1);
    CHECK_INT(next_seq(ws), 3);
    insert_unknown(h);
    log_rows(h, 1);
    CHECK_INT(next_seq(ws), 5);
    ws_close(ws, 1000, S(""));
    stop(&s);
}

TEST(a_lagging_client_is_told_and_disconnected) {
    Harness *h = harness_new((Options){});
    log_rows(h, 1);
    Server s = serve(h);
    Ws *ws = dial(&s, "?after=0");
    CHECK_INT(next_seq(ws), 1);
    // More than the sockets can hold while the client reads nothing, and more rows than the live feed keeps.
    char *big = arena_alloc(h->a, 16384);
    memset(big, 'x', 16383);
    enum { ROWS = 3000 };
    Event *events = NEW_N(h->a, Event, ROWS);
    for (int i = 0; i < ROWS; i++)
        events[i] = (Event){.type = EVENT_SERVER_STARTED, .server_started = {.version = {big, 16383}}};
    Err err = {};
    REQUIRE(events_append(h->a, h->events, (StreamId){STREAM_SERVER, S("")}, events, ROWS, nullptr, &err));
    int64_t last = 1;
    uint64_t missed = 0;
    Arena *a = arena_new();
    for (;;) {
        arena_reset(a);
        Frame f = next(ws, a);
        REQUIRE(f.kind == WS_TEXT);
        if (str_eq(json_str(json_get(&f.json, "type")), S("lagged"))) {
            REQUIRE(json_u64(json_get(&f.json, "missed"), &missed));
            CHECK(str_starts(f.data, S("{\"type\":\"lagged\",\"missed\":")));
            break;
        }
        int64_t seq = 0;
        REQUIRE(json_i64(json_path(&f.json, "event.seq"), &seq));
        REQUIRE(seq == last + 1);
        last = seq;
    }
    CHECK(missed > 0);
    Frame f = next(ws, a);
    CHECK_INT(f.kind, WS_CLOSE);
    CHECK_INT(f.code, 1013);
    CHECK_STR(f.data, S("lagged"));
    arena_free(a);
    ws_close(ws, 1000, S(""));
    stop(&s);
}

TEST(device_ticks_are_sent_live) {
    Harness *h = harness_new((Options){});
    log_rows(h, 1);
    Server s = serve(h);
    Ws *ws = dial(&s, "?after=0");
    CHECK_INT(next_seq(ws), 1);
    fake_set_state(h->printer, PRINTER_PRINTING);
    Frame f = next(ws, h->a);
    CHECK(str_starts(f.data,
                     S("{\"type\":\"device_status\",\"status\":{\"device_id\":\"printer1\",\"state\":\"printing\"")));
    // What the client says is ignored.
    CHECK(ws_send_text(ws, S("hello")));
    log_rows(h, 1);
    CHECK_INT(next_seq(ws), 2);
    ws_close(ws, 1000, S(""));
    stop(&s);
}

TEST(shutdown_closes_open_streams) {
    Harness *h = harness_new((Options){});
    log_rows(h, 1);
    Server s = serve(h);
    Ws *ws = dial(&s, "?after=0");
    CHECK_INT(next_seq(ws), 1);
    cancel_fire(h->shutdown);
    Frame f = next(ws, h->a);
    CHECK_INT(f.kind, WS_CLOSE);
    CHECK_INT(f.code, 1001);
    CHECK_STR(f.data, S("server shutting down"));
    ws_close(ws, 1000, S(""));
    int64_t began = mono_ms();
    stop(&s);
    CHECK(mono_ms() - began < 3000);
}

TEST(a_quiet_stream_is_pinged) {
    Harness *h = harness_new((Options){});
    h->state.heartbeat_ms = 40;
    Server s = serve(h);
    Err err = {};
    Conn *c = conn_dial(h->a, S("127.0.0.1"), s.port, false, WAIT_MS, nullptr, &err);
    REQUIRE(c);
    Str request = S("GET /v1/stream HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                    "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
    REQUIRE(conn_write(c, request.ptr, request.len, WAIT_MS, nullptr, &err));
    Buf got = {};
    int64_t began = mono_ms();
    ptrdiff_t head = -1;
    // Two pings: empty frames of opcode 9.
    while (head < 0 || got.len < (size_t)head + 4 + 4) {
        char chunk[1024];
        ptrdiff_t n = conn_read(c, chunk, sizeof chunk, WAIT_MS, nullptr, &err);
        REQUIRE(n > 0);
        buf_add(&got, chunk, (size_t)n);
        head = str_find(buf_view(&got), S("\r\n\r\n"));
    }
    CHECK(str_starts(buf_view(&got), S("HTTP/1.1 101")));
    CHECK_STR(str_sub(buf_view(&got), (size_t)head + 4, (size_t)head + 8), S("\x89\0\x89\0"));
    CHECK(mono_ms() - began >= 75);
    buf_free(&got);
    conn_close(c);
    stop(&s);
}

// A request written byte for byte, and everything the server answers before it closes.
static Str exchange(Server *s, const char *request) {
    Err err = {};
    Conn *c = conn_dial(s->h->a, S("127.0.0.1"), s->port, false, WAIT_MS, nullptr, &err);
    if (!c) die("dial");
    conn_write(c, request, strlen(request), WAIT_MS, nullptr, &err);
    Buf got = {};
    for (;;) {
        char chunk[1024];
        ptrdiff_t n = conn_read(c, chunk, sizeof chunk, WAIT_MS, nullptr, &err);
        if (n <= 0) break;
        buf_add(&got, chunk, (size_t)n);
    }
    conn_close(c);
    return buf_take(&got, s->h->a);
}

#define UPGRADE                                                                                                        \
    "Host: x\r\nConnection: Upgrade, close\r\nUpgrade: websocket\r\nSec-WebSocket-Key: a2V5a2V5a2V5a2V5a2V5aw==\r\n"

TEST(refused_upgrades_get_json_errors) {
    Harness *h = harness_new((Options){});
    Server s = serve(h);
    static const struct {
        const char *request, *status, *code;
    } cases[] = {
        {"GET /v1/stream?after=-1 HTTP/1.1\r\n" UPGRADE "Sec-WebSocket-Version: 13\r\n\r\n", "HTTP/1.1 422",
         "invalid_query"},
        {"GET /v1/stream HTTP/1.1\r\n" UPGRADE "Sec-WebSocket-Version: 8\r\n\r\n", "HTTP/1.1 400",
         "websocket_required"},
        {"GET /v1/stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", "HTTP/1.1 400", "websocket_required"},
        {"GET /v1/stream HTTP/1.0\r\n" UPGRADE "Sec-WebSocket-Version: 13\r\n\r\n", "HTTP/1.0 426",
         "websocket_required"},
        {"POST /v1/stream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", "HTTP/1.1 405", "method_not_allowed"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].request;
        Str got = exchange(&s, cases[i].request);
        CHECK(str_starts(got, str_from(cases[i].status)));
        CHECK(str_has(got, str_from(cases[i].code)));
        CHECK(str_has(got, S("content-type: application/json")));
    }
    stop(&s);
}

// A client that drops the connection leaves nothing behind that would hold up the end of the server.
TEST(a_client_that_goes_away) {
    Harness *h = harness_new((Options){});
    log_rows(h, 1);
    Server s = serve(h);
    for (int i = 0; i < 20; i++) {
        Ws *ws = dial(&s, "?after=0");
        if (i % 2) CHECK_INT(next_seq(ws), 1);
        ws_close(ws, 1000, S(""));
    }
    log_rows(h, 5);
    int64_t began = mono_ms();
    stop(&s);
    CHECK(mono_ms() - began < 3000);
}

TEST_MAIN
