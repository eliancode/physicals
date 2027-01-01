// WebSocket (RFC 6455): the server side, and a client for tests. One thread receives; any thread may send.
#include "net/internal.h"

#include "base/hash.h"
#include <stdatomic.h>
#include <sys/socket.h>

enum {
    OP_CONTINUATION = 0,
    OP_TEXT = 1,
    OP_BINARY = 2,
    OP_CLOSE = 8,
    OP_PING = 9,
    OP_PONG = 10,
};

enum {
    MAX_MESSAGE = 16 << 20,
    WRITE_PIECE = 256 << 10,
    WRITE_IDLE_MS = 60000,
    CLOSE_WAIT_MS = 1000,
};

#define GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

struct Ws {
    Conn *conn;
    bool server;
    Mutex write; // one frame at a time; guards sent_close
    bool sent_close;
    atomic_bool gone; // the connection cannot carry anything more
    // What follows belongs to the receiving thread.
    bool got_close;
    int close_code; // of the close frame that came
    bool violated;  // the other side broke the protocol
    Buf in;         // in[pos..] is not parsed yet
    size_t pos;
    Buf message;    // the fragments so far
    int message_op; // 0: no message is under way
};

Ws *ws_from_conn(Conn *c, bool server) {
    Ws *ws = xmalloc(sizeof *ws);
    ws->conn = c;
    ws->server = server;
    mutex_init(&ws->write);
    atomic_init(&ws->gone, false);
    return ws;
}

static Str accept_key(Arena *a, Str key) {
    Str text = str_fmt(a, "%.*s" GUID, STR_ARG(key));
    uint8_t digest[20];
    sha1(text, digest);
    return base64_encode(a, (Str){(const char *)digest, sizeof digest});
}

bool ws_wanted(const HttpReq *req) {
    return http_has_token(&req->headers, "connection", "upgrade") &&
           str_eq_nocase(header_get(&req->headers, "upgrade"), S("websocket"));
}

Ws *ws_accept(HttpReq *req, HttpRes *res) {
    Str key = header_get(&req->headers, "sec-websocket-key");
    int refused = 0;
    if (!str_eq(req->method, S("GET")))
        refused = 405;
    else if (req->http10)
        refused = 426;
    else if (!ws_wanted(req) || !str_eq(header_get(&req->headers, "sec-websocket-version"), S("13")) ||
             !str_is_some(key) || !req->conn)
        refused = 400;
    if (refused) {
        res_text(res, refused, "text/plain; charset=utf-8", S("this is a WebSocket; connect with an upgrade request"));
        return nullptr;
    }
    Str accept = accept_key(req->a, key);
    Buf b = {};
    buf_fmt(
        &b,
        "HTTP/1.1 101 Switching Protocols\r\nconnection: upgrade\r\nupgrade: websocket\r\nsec-websocket-accept: %.*s\r\n",
        STR_ARG(accept));
    list_for(const Header, it, &res->headers) if (http_is_token(it->name) && http_is_value(it->value)) {
        Str name = str_lower(req->a, it->name);
        buf_fmt(&b, "%.*s: %.*s\r\n", STR_ARG(name), STR_ARG(it->value));
    }
    http_add_date(&b);
    buf_str(&b, S("\r\n"));
    bool sent = conn_write(req->conn, b.ptr, b.len, WRITE_IDLE_MS, nullptr, nullptr);
    buf_free(&b);
    if (!sent) {
        res->status = 400; // the connection is gone; the server's own answer will fail and close it
        return nullptr;
    }
    res->status = 101;
    res->taken = true;
    return ws_from_conn(req->conn, true);
}

// ---- sending --------------------------------------------------------------------------------------------------------

static bool write_pieces(Ws *ws, const char *data, size_t len) {
    for (size_t at = 0; at < len; at += WRITE_PIECE)
        if (!conn_write(ws->conn, data + at, MIN(len - at, WRITE_PIECE), WRITE_IDLE_MS, nullptr, nullptr)) return false;
    return true;
}

// With `write` held. A frame that was not written whole leaves the stream unusable.
static bool send_frame_locked(Ws *ws, int opcode, Str payload) {
    if (atomic_load(&ws->gone)) return false;
    Buf b = {};
    buf_char(&b, (char)(0x80 | opcode));
    int masked = ws->server ? 0 : 0x80;
    int bytes = payload.len < 126 ? 0 : payload.len <= 0xffff ? 2 : 8;
    buf_char(&b, (char)(masked | (bytes == 0 ? (int)payload.len : bytes == 2 ? 126 : 127)));
    for (int i = bytes - 1; i >= 0; i--) buf_char(&b, (char)((uint64_t)payload.len >> (8 * i)));
    bool ok;
    if (!masked && payload.len > WRITE_PIECE) {
        ok = write_pieces(ws, b.ptr, b.len) && write_pieces(ws, payload.ptr, payload.len);
    } else {
        uint8_t mask[4] = {};
        if (masked) {
            random_bytes(mask, sizeof mask);
            buf_add(&b, mask, sizeof mask);
        }
        size_t start = b.len;
        buf_str(&b, payload);
        if (masked)
            for (size_t i = 0; i < payload.len; i++) b.ptr[start + i] = (char)(b.ptr[start + i] ^ mask[i & 3]);
        ok = write_pieces(ws, b.ptr, b.len);
    }
    buf_free(&b);
    if (!ok) {
        atomic_store(&ws->gone, true);
        conn_shutdown(ws->conn);
    }
    return ok;
}

bool ws_send_text(Ws *ws, Str text) {
    lock(&ws->write);
    bool ok = !ws->sent_close && send_frame_locked(ws, OP_TEXT, text);
    unlock(&ws->write);
    return ok;
}

// Code 0 and 1005 ("none") give a close frame without a payload.
static void send_close(Ws *ws, int code, Str reason) {
    Buf payload = {};
    if (code && code != 1005) {
        buf_char(&payload, (char)(code >> 8));
        buf_char(&payload, (char)code);
        buf_str(&payload, str_sub(reason, 0, utf8_floor(reason, 123))); // a control frame holds 125 bytes
    }
    lock(&ws->write);
    if (!ws->sent_close) send_frame_locked(ws, OP_CLOSE, buf_view(&payload));
    ws->sent_close = true;
    unlock(&ws->write);
    buf_free(&payload);
}

// ---- receiving ------------------------------------------------------------------------------------------------------

typedef enum Parsed { MORE, AGAIN, DONE } Parsed;

// What a frame that breaks the protocol ends in.
static Parsed violation(Ws *ws, int code, int *close_code, WsKind *kind) {
    send_close(ws, code, S(""));
    ws->violated = true;
    atomic_store(&ws->gone, true);
    *close_code = code;
    *kind = WS_GONE;
    return DONE;
}

static bool close_code_allowed(int code) {
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999);
}

// Takes the next frame out of `in`. AGAIN: it was a control frame or a fragment. DONE: *kind is the result.
static Parsed parse_frame(Ws *ws, Arena *a, Str *data, int *close_code, WsKind *kind) {
    size_t have = ws->in.len - ws->pos;
    if (have < 2) return MORE;
    uint8_t *p = (uint8_t *)ws->in.ptr + ws->pos;
    bool fin = p[0] & 0x80, masked = p[1] & 0x80;
    int op = p[0] & 0x0f;
    uint64_t len = p[1] & 0x7f;
    bool control = op >= OP_CLOSE;
    // Only clients mask; no extension gives the reserved bits a meaning.
    if ((p[0] & 0x70) || masked != ws->server || (op > OP_BINARY && op < OP_CLOSE) || op > OP_PONG ||
        (control && (!fin || len > 125)) || (op == OP_CONTINUATION && !ws->message_op) ||
        ((op == OP_TEXT || op == OP_BINARY) && ws->message_op))
        return violation(ws, 1002, close_code, kind);
    size_t head = 2;
    if (len >= 126) {
        size_t bytes = len == 126 ? 2 : 8;
        if (have < head + bytes) return MORE;
        len = 0;
        for (size_t i = 0; i < bytes; i++) len = len << 8 | p[head + i];
        head += bytes;
    }
    // Refused before any of it is held.
    if (!control && len > MAX_MESSAGE - ws->message.len) return violation(ws, 1009, close_code, kind);
    if (masked) head += 4;
    if (have < head || have - head < len) return MORE;
    char *payload = (char *)p + head;
    if (masked)
        for (size_t i = 0; i < len; i++) payload[i] = (char)(payload[i] ^ p[head - 4 + (i & 3)]);
    Str body = {payload, (size_t)len};
    ws->pos += head + (size_t)len;

    if (op == OP_PING) {
        lock(&ws->write);
        if (!ws->sent_close) send_frame_locked(ws, OP_PONG, body);
        unlock(&ws->write);
        return AGAIN;
    }
    if (op == OP_PONG) return AGAIN;
    if (op == OP_CLOSE) {
        int code = 1005;
        if (len == 1) return violation(ws, 1002, close_code, kind);
        if (len >= 2) {
            code = (uint8_t)payload[0] << 8 | (uint8_t)payload[1];
            if (!close_code_allowed(code)) return violation(ws, 1002, close_code, kind);
            body = str_from_pos(body, 2);
            if (!utf8_valid(body)) return violation(ws, 1007, close_code, kind);
        }
        ws->got_close = true;
        ws->close_code = code;
        *close_code = code;
        *data = str_dup(a, body);
        *kind = WS_CLOSE;
        return DONE;
    }
    if (op != OP_CONTINUATION) ws->message_op = op;
    buf_str(&ws->message, body);
    if (!fin) return AGAIN;
    Str message = buf_view(&ws->message);
    if (ws->message_op == OP_TEXT && !utf8_valid(message)) return violation(ws, 1007, close_code, kind);
    *kind = ws->message_op == OP_TEXT ? WS_TEXT : WS_BINARY;
    *data = str_dup(a, message);
    buf_free(&ws->message);
    ws->message_op = 0;
    return DONE;
}

WsKind ws_recv(Ws *ws, Arena *a, Str *data, int *close_code, int64_t timeout_ms, int also_fd) {
    return ws_recv_or(ws, a, data, close_code, timeout_ms, &also_fd, 1);
}

WsKind ws_recv_or(Ws *ws, Arena *a, Str *data, int *close_code, int64_t timeout_ms, const int *also, size_t count) {
    int64_t deadline = timeout_ms < 0 ? -1 : mono_ms() + MIN(timeout_ms, INT64_MAX / 4);
    bool polled = false, other = false;
    *data = S("");
    *close_code = 0;
    for (;;) {
        if (ws->got_close || atomic_load(&ws->gone)) {
            *close_code = 1006;
            return WS_GONE;
        }
        WsKind kind = WS_GONE;
        Parsed parsed = parse_frame(ws, a, data, close_code, &kind);
        if (parsed == DONE) return kind;
        if (parsed == AGAIN) continue;

        if (ws->pos) {
            memmove(ws->in.ptr, ws->in.ptr + ws->pos, ws->in.len - ws->pos);
            ws->in.len -= ws->pos;
            ws->pos = 0;
        }
        // What has arrived is handled before the caller is sent back to its other work.
        if (other || (polled && deadline >= 0 && mono_ms() >= deadline)) return WS_TIMEOUT;
        int64_t left = deadline < 0 ? -1 : MAX(deadline - mono_ms(), 0);
        int ready = conn_wait(ws->conn, also, count, left, nullptr);
        polled = true;
        other = ready & 2;
        if (!(ready & 1)) continue;
        char chunk[16384];
        Err err = {};
        ptrdiff_t n = conn_read(ws->conn, chunk, sizeof chunk, 0, nullptr, &err);
        if (n > 0) {
            buf_add(&ws->in, chunk, (size_t)n);
        } else if (n == 0 || err.kind != NET_TIMEOUT) {
            atomic_store(&ws->gone, true);
        }
    }
}

// Closing with data unread resets the connection, and the other side could lose the close frame.
static void drain(Ws *ws) {
    shutdown(conn_fd(ws->conn), SHUT_WR);
    int64_t deadline = mono_ms() + CLOSE_WAIT_MS;
    char chunk[16384];
    for (size_t total = 0; total < MAX_MESSAGE && mono_ms() < deadline;) {
        ptrdiff_t n = conn_read(ws->conn, chunk, sizeof chunk, MAX(deadline - mono_ms(), 0), nullptr, nullptr);
        if (n <= 0) return;
        total += (size_t)n;
    }
}

void ws_close(Ws *ws, int code, Str reason) {
    if (!ws) return;
    if (ws->violated) {
        drain(ws);
    } else if (ws->got_close) {
        // The server ends the connection without answering, as the Rust server did. A client answers.
        if (!ws->server) send_close(ws, ws->close_code, S(""));
    } else if (!atomic_load(&ws->gone)) {
        send_close(ws, code, reason);
        Arena *a = arena_new();
        int64_t deadline = mono_ms() + CLOSE_WAIT_MS;
        for (;;) {
            Str data;
            int got;
            WsKind kind = ws_recv(ws, a, &data, &got, MAX(deadline - mono_ms(), 0), -1);
            if (kind != WS_TEXT && kind != WS_BINARY) break;
            if (mono_ms() >= deadline) break;
            arena_reset(a);
        }
        arena_free(a);
    }
    conn_close(ws->conn);
    pthread_mutex_destroy(&ws->write);
    buf_free(&ws->in);
    buf_free(&ws->message);
    free(ws);
}

// ---- the client -----------------------------------------------------------------------------------------------------

static bool handshake(Arena *a, Conn *conn, const Url *url, int64_t deadline, Err *err) {
    uint8_t nonce[16];
    random_bytes(nonce, sizeof nonce);
    Str key = base64_encode(a, (Str){(const char *)nonce, sizeof nonce});
    Str request = str_fmt(
        a,
        "GET %.*s HTTP/1.1\r\nHost: %.*s:%u\r\nUser-Agent: physical-server/" PHYSICAL_VERSION
        "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: %.*s\r\n\r\n",
        STR_ARG(url->path), STR_ARG(url->host), url->port, STR_ARG(key));
    Reader r = {.conn = conn, .deadline = deadline};
    Str line, accept = STR_NONE;
    bool ok = conn_write(conn, request.ptr, request.len, reader_wait_ms(&r), nullptr, err) &&
              reader_line(&r, 8192, false, &line, err);
    if (ok && !str_starts(line, S("HTTP/1.1 101"))) {
        fail(a, err, NET_PROTOCOL, "the server did not accept the WebSocket: %.*s", STR_ARG(line));
        ok = false;
    }
    for (int count = 0; ok; count++) {
        ok = reader_line(&r, 8192, false, &line, err);
        if (!ok || !line.len) break;
        Str name, value;
        if (count >= HTTP_MAX_HEADERS || !http_header_line(line, &name, &value))
            ok = net_fail(err, NET_PROTOCOL, "the server's answer is malformed");
        else if (str_eq_nocase(name, S("sec-websocket-accept")))
            accept = str_dup(a, value);
    }
    if (ok && !str_eq(accept, accept_key(a, key)))
        ok = net_fail(err, NET_PROTOCOL, "the server's answer does not match the key");
    Str rest = reader_buffered(&r);
    if (ok && rest.len) conn_unread(conn, rest.ptr, rest.len);
    reader_free(&r);
    return ok;
}

Ws *ws_dial(Arena *a, Str url, int64_t timeout_ms, Err *err) {
    Url u;
    if (!url_parse(a, url, &u, err)) return nullptr;
    bool tls = str_eq(u.scheme, S("wss")) || str_eq(u.scheme, S("https"));
    if (!tls && !str_eq(u.scheme, S("ws")) && !str_eq(u.scheme, S("http"))) {
        fail(a, err, NET_OTHER, "not a WebSocket address");
        return nullptr;
    }
    int64_t deadline = timeout_ms < 0 ? -1 : mono_ms() + MIN(timeout_ms, INT64_MAX / 4);
    Conn *conn = conn_dial(a, u.host, u.port, tls, timeout_ms, nullptr, err);
    if (!conn) return nullptr;
    if (!handshake(a, conn, &u, deadline, err)) {
        conn_close(conn);
        return nullptr;
    }
    return ws_from_conn(conn, false);
}
