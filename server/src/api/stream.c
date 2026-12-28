// GET /v1/stream?after=<seq>: the event log as a WebSocket.
//
// Every logged row with seq > after is sent once, in order: first the stored rows (read in pages), then the live ones.
// Device status ticks (live only, never logged) come in between.
//
// No gaps and no duplicates at the handover: the live subscription is taken before the first page is read, and a live
// row is only forwarded when its seq is the last one plus one. A row at or below that was sent by the replay; one
// further ahead means a row was missed, and the log fills the hole. A client too slow for the live feed is told and
// disconnected: it comes back with the seq of the last row it handled.
#include "api/internal.h"

#include <errno.h>
#include <sys/epoll.h>
#include <unistd.h>

#define COMPONENT "physical_api"
enum {
    PAGE = 500,
    HEARTBEAT_MS = 30000,
    PING_WRITE_MS = 60000,
    BATCH = 64, // live messages taken between two looks at the client
    CLOSE_GOING_AWAY = 1001,
    CLOSE_ERROR = 1011,
    CLOSE_TRY_AGAIN = 1013, // "try again later"
};

typedef struct Stream {
    const ApiState *s;
    Ws *ws;
    Conn *conn;
    Sub *live;
    Sub **ticks; // one per printer; null once its topic has closed
    size_t tick_count;
    int wait_fd; // an epoll over the subscriptions and the shutdown, for ws_recv
    int64_t last;
    int close_code; // set when the server ends the stream
    const char *close_reason;
} Stream;

static bool end_with(Stream *st, int code, const char *reason) {
    st->close_code = code;
    st->close_reason = reason;
    return false;
}

static bool send_text(Stream *st, Buf *b) {
    bool ok = ws_send_text(st->ws, buf_view(b));
    buf_free(b);
    return ok || end_with(st, CLOSE_GOING_AWAY, "");
}

// A row of an event type that this version does not know cannot be written, and is left out.
static bool send_row(Stream *st, const StoredEvent *row) {
    if (row->event.type == EVENT_UNKNOWN) {
        log_debug("stream: skipping unknown event type at seq %lld", (long long)row->seq);
        return true;
    }
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("type"));
    jw_str(&w, S("event"));
    jw_key(&w, S("event"));
    stored_event_write(&w, row);
    jw_obj_end(&w);
    return send_text(st, &b);
}

static bool send_status(Stream *st, const DeviceStatus *status) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("type"));
    jw_str(&w, S("device_status"));
    jw_key(&w, S("status"));
    type_write(&w, &T_DEVICE_STATUS, status);
    jw_obj_end(&w);
    return send_text(st, &b);
}

static bool send_lagged(Stream *st, uint64_t missed) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("type"));
    jw_str(&w, S("lagged"));
    jw_key(&w, S("missed"));
    jw_u64(&w, missed);
    jw_obj_end(&w);
    if (send_text(st, &b)) end_with(st, CLOSE_TRY_AGAIN, "lagged");
    return false;
}

// Sends every logged row after `last`, in pages. False: the stream is over.
static bool catch_up(Stream *st) {
    Arena *a = arena_new();
    bool ok = true, more = true;
    while (ok && more) {
        arena_reset(a);
        int64_t before = st->last;
        StoredEventList rows = {};
        Err err = {};
        if (!events_read_all(a, st->s->events, st->last, PAGE, &rows, &err)) {
            log_error("stream: reading the log failed: %.*s", STR_ARG(err.msg));
            ok = end_with(st, CLOSE_ERROR, "the event log could not be read");
            break;
        }
        for (size_t i = 0; ok && i < rows.len; i++) {
            if (rows.items[i].seq <= st->last) continue;
            st->last = rows.items[i].seq;
            ok = send_row(st, &rows.items[i]);
        }
        more = rows.len && st->last != before;
    }
    arena_free(a);
    return ok;
}

static bool forward_ticks(Stream *st) {
    for (size_t i = 0; i < st->tick_count; i++) {
        for (int n = 0; st->ticks[i] && n < BATCH; n++) {
            Msg *m;
            uint64_t missed;
            SubResult got = sub_recv(st->ticks[i], 0, &m, &missed);
            if (got == SUB_TIMEOUT) break;
            // Ticks are live only: losing some is fine, the next one replaces them.
            if (got == SUB_LAGGED) continue;
            if (got == SUB_CLOSED) {
                epoll_ctl(st->wait_fd, EPOLL_CTL_DEL, sub_fd(st->ticks[i]), nullptr);
                sub_free(st->ticks[i]);
                st->ticks[i] = nullptr;
                break;
            }
            bool ok = send_status(st, msg_data(m));
            msg_unref(m);
            if (!ok) return false;
        }
    }
    return true;
}

static bool forward_rows(Stream *st) {
    for (int n = 0; n < BATCH && !cancel_fired(st->s->shutdown); n++) {
        Msg *m;
        uint64_t missed;
        SubResult got = sub_recv(st->live, 0, &m, &missed);
        if (got == SUB_TIMEOUT) break;
        if (got == SUB_LAGGED) return send_lagged(st, missed);
        if (got == SUB_CLOSED) return end_with(st, CLOSE_GOING_AWAY, "server shutting down");
        const StoredEvent *row = msg_data(m);
        bool ok = true;
        if (row->seq == st->last + 1) {
            st->last = row->seq;
            ok = send_row(st, row);
        } else if (row->seq > st->last) {
            ok = catch_up(st); // a hole: the missing rows and this one, from the log
        }
        msg_unref(m);
        if (!ok) return false;
    }
    return true;
}

static bool watch(int epoll, int fd) {
    struct epoll_event event = {.events = EPOLLIN, .data.fd = fd};
    return fd < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event) == 0;
}

// Returns when the stream is over, with the close to send.
static void serve(Stream *st) {
    if (!catch_up(st)) return;
    st->wait_fd = epoll_create1(EPOLL_CLOEXEC);
    bool watching =
        st->wait_fd >= 0 && watch(st->wait_fd, sub_fd(st->live)) && watch(st->wait_fd, cancel_fd(st->s->shutdown));
    for (size_t i = 0; watching && i < st->tick_count; i++) watching = watch(st->wait_fd, sub_fd(st->ticks[i]));
    if (!watching) {
        log_error("stream: cannot wait for events: %s", strerrordesc_np(errno));
        end_with(st, CLOSE_ERROR, "");
        return;
    }
    int64_t heartbeat = st->s->heartbeat_ms ? st->s->heartbeat_ms : HEARTBEAT_MS;
    int64_t next_ping = mono_ms() + heartbeat;
    Arena *a = arena_new();
    for (;;) {
        arena_reset(a);
        if (cancel_fired(st->s->shutdown)) {
            end_with(st, CLOSE_GOING_AWAY, "server shutting down");
            break;
        }
        // Ticks first: what the manager logs is its answer to a tick.
        if (!forward_ticks(st) || !forward_rows(st)) break;
        if (mono_ms() >= next_ping) {
            // ws.c has no call for a ping; this thread is the only one that writes, so the frame goes out whole.
            static const uint8_t ping[2] = {0x89, 0x00};
            if (!conn_write(st->conn, ping, sizeof ping, PING_WRITE_MS, nullptr, nullptr)) break;
            next_ping = mono_ms() + heartbeat;
        }
        // The client only listens: anything but a close is ignored, and pings are answered inside.
        Str data;
        int code;
        WsKind kind = ws_recv(st->ws, a, &data, &code, MAX(next_ping - mono_ms(), 0), st->wait_fd);
        if (kind == WS_CLOSE || kind == WS_GONE) break;
    }
    arena_free(a);
}

void api_stream(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    int64_t after = 0;
    if (!api_query_i64(req, res, "after", &after)) return;
    if (after < 0) {
        api_fail(res, 422, "invalid_query", "`after` cannot be negative");
        return;
    }
    Stream st = {
        .s = s, .conn = req->conn, .wait_fd = -1, .last = after, .close_code = CLOSE_GOING_AWAY, .close_reason = ""};
    // Subscribe before the client learns that it is connected: whatever happens from then on reaches it.
    st.live = events_subscribe(s->events);
    PrinterRefs printers = {};
    devices_list(s->devices, req->a, &printers);
    st.tick_count = printers.len;
    st.ticks = NEW_N(req->a, Sub *, printers.len);
    for (size_t i = 0; i < printers.len; i++) st.ticks[i] = topic_subscribe(printers.items[i]->updates);

    st.ws = ws_accept(req, res);
    if (st.ws) {
        serve(&st);
        ws_close(st.ws, st.close_code, str_from(st.close_reason));
    } else {
        int status = res->status;
        res->headers.len = 0;
        api_fail(res, status, "websocket_required", "this route is a WebSocket; connect with an upgrade request");
    }
    if (st.wait_fd >= 0) close(st.wait_fd);
    for (size_t i = 0; i < st.tick_count; i++)
        if (st.ticks[i]) sub_free(st.ticks[i]);
    sub_free(st.live);
    printer_refs_free(&printers);
}
