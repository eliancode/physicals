// The HTTP/1.1 server: one thread per connection. It answers on the wire as the Rust server (hyper) did, except that
// it is stricter where leniency would allow request smuggling.
#include "net/internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define COMPONENT "http"

enum {
    DEFAULT_MAX_CONNS = 256,
    MAX_LEADING_BLANKS = 16,
    BODY_TOTAL_PER_IDLE = 20, // a whole body may take this many idle limits
    LINGER_BYTES = 16 << 20,
    LINGER_IDLE_MS = 1000,
    LINGER_TOTAL_MS = 5000,
    WRITE_PIECE = 256 << 10,
};

struct HttpServer {
    int listen_fd;
    const Router *router;
    int max_conns;
    Cancel *shutdown;
    HttpLimits limits;
    Thread *acceptor;
    Mutex mutex; // guards what follows
    Cond changed;
    int active;
    int *slots; // a duplicate of each open connection's socket, to shut it down with; -1: free
    int refs;   // the connection threads, and the caller until join
};

typedef struct Session {
    HttpServer *server;
    int slot, fd;
} Session;

// ---- parsing --------------------------------------------------------------------------------------------------------

// The next line of `data` from *pos, without CR LF or LF. False when its end has not arrived.
static bool head_line(Str data, size_t *pos, Str *line) {
    if (*pos >= data.len) return false;
    const char *start = data.ptr + *pos, *lf = memchr(start, '\n', data.len - *pos);
    if (!lf) return false;
    size_t len = (size_t)(lf - start);
    *pos += len + 1;
    *line = (Str){start, len - (len && start[len - 1] == '\r')};
    return true;
}

static void split_target(Str target, Str *path, Str *query) {
    ptrdiff_t hash = str_find_char(target, '#');
    if (hash >= 0) target = str_sub(target, 0, (size_t)hash);
    bool origin = target.len && target.ptr[0] == '/';
    if (!origin && !str_eq(target, S("*"))) {
        // The absolute form has a path after its authority; anything else has none.
        Str scheme, rest;
        if (str_cut(target, S("://"), &scheme, &rest) &&
            (str_eq_nocase(scheme, S("http")) || str_eq_nocase(scheme, S("https")))) {
            size_t end = 0;
            while (end < rest.len && rest.ptr[end] != '/' && rest.ptr[end] != '?') end++;
            target = str_from_pos(rest, end);
            if (!target.len || target.ptr[0] != '/') {
                *path = S("/");
                *query = target.len ? str_from_pos(target, 1) : STR_NONE;
                return;
            }
        } else {
            *path = S("");
            *query = STR_NONE;
            return;
        }
    }
    if (!str_cut(target, S("?"), path, query)) *query = STR_NONE;
}

static int request_line(Arena *a, Str line, HttpHead *out) {
    Str method, rest, target, version;
    if (!str_cut(line, S(" "), &method, &rest) || !str_cut(rest, S(" "), &target, &version)) return 400;
    if (target.len > HTTP_MAX_TARGET) return 414;
    if (!http_is_token(method) || !target.len || !utf8_valid(target)) return 400;
    for (size_t i = 0; i < target.len; i++)
        if ((unsigned char)target.ptr[i] <= 0x20 || target.ptr[i] == 0x7f) return 400;
    if (str_eq(version, S("HTTP/1.0")))
        out->http10 = true;
    else if (!str_eq(version, S("HTTP/1.1")))
        return 400;
    out->method = str_dup(a, method);
    out->target = str_dup(a, target);
    split_target(out->target, &out->path, &out->query);
    return 0;
}

// What the headers say about the body and the connection. 0, or the status to refuse with.
static int framing(HttpHead *h) {
    if (!http_content_length(&h->headers, &h->has_length, &h->length)) return 400;
    int encodings = 0;
    list_for(const Header, it, &h->headers) {
        if (!str_eq(it->name, S("transfer-encoding"))) continue;
        if (++encodings > 1 || !str_eq_nocase(it->value, S("chunked"))) return 400;
    }
    // Two ways to find the end of a body is how requests are smuggled.
    if (encodings && (h->has_length || h->http10)) return 400;
    h->chunked = encodings > 0;
    h->keep_alive = h->http10 ? http_has_token(&h->headers, "connection", "keep-alive")
                              : !http_has_token(&h->headers, "connection", "close");
    h->expect_continue = !h->http10 && str_eq_nocase(header_get(&h->headers, "expect"), S("100-continue"));
    return 0;
}

ptrdiff_t http_parse_head(Arena *a, Str data, HttpHead *out) {
    *out = (HttpHead){};
    size_t pos = 0;
    Str line;
    for (int blanks = 0;; blanks++) {
        if (!head_line(data, &pos, &line)) return data.len - pos > HTTP_MAX_TARGET + 64 ? -414 : 0;
        if (line.len) break;
        if (blanks >= MAX_LEADING_BLANKS) return -400;
    }
    int refused = request_line(a, line, out);
    if (refused) return -refused;
    for (;;) {
        if (!head_line(data, &pos, &line)) return data.len > HTTP_MAX_HEAD ? -431 : 0;
        if (pos > HTTP_MAX_HEAD) return -431;
        if (!line.len) break;
        Str name, value;
        if (!http_header_line(line, &name, &value)) return -400;
        if (out->headers.len >= HTTP_MAX_HEADERS) return -431;
        list_push(a, &out->headers, ((Header){str_lower(a, name), str_dup(a, value)}));
    }
    refused = framing(out);
    return refused ? -refused : (ptrdiff_t)pos;
}

// ---- answering ------------------------------------------------------------------------------------------------------

static const char *reason(int status) {
    static const struct {
        int status;
        const char *text;
    } reasons[] = {
        {100, "Continue"},
        {101, "Switching Protocols"},
        {200, "OK"},
        {201, "Created"},
        {202, "Accepted"},
        {204, "No Content"},
        {206, "Partial Content"},
        {301, "Moved Permanently"},
        {302, "Found"},
        {303, "See Other"},
        {304, "Not Modified"},
        {307, "Temporary Redirect"},
        {308, "Permanent Redirect"},
        {400, "Bad Request"},
        {401, "Unauthorized"},
        {403, "Forbidden"},
        {404, "Not Found"},
        {405, "Method Not Allowed"},
        {406, "Not Acceptable"},
        {408, "Request Timeout"},
        {409, "Conflict"},
        {410, "Gone"},
        {411, "Length Required"},
        {412, "Precondition Failed"},
        {413, "Payload Too Large"},
        {414, "URI Too Long"},
        {415, "Unsupported Media Type"},
        {416, "Range Not Satisfiable"},
        {417, "Expectation Failed"},
        {422, "Unprocessable Entity"},
        {426, "Upgrade Required"},
        {429, "Too Many Requests"},
        {431, "Request Header Fields Too Large"},
        {500, "Internal Server Error"},
        {501, "Not Implemented"},
        {502, "Bad Gateway"},
        {503, "Service Unavailable"},
        {504, "Gateway Timeout"},
        {505, "HTTP Version Not Supported"},
    };
    for (size_t i = 0; i < COUNT_OF(reasons); i++)
        if (reasons[i].status == status) return reasons[i].text;
    return "<none>";
}

void http_add_date(Buf *b) {
    static const char *const days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    time_t seconds = (time_t)(now_ms() / 1000);
    struct tm tm = {};
    gmtime_r(&seconds, &tm);
    buf_fmt(b, "date: %s, %02d %s %d %02d:%02d:%02d GMT\r\n", days[tm.tm_wday], tm.tm_mday, months[tm.tm_mon],
            tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

// All of it, giving up when the client takes nothing for the idle limit.
static bool write_all(HttpServer *s, Conn *c, Str data) {
    for (size_t at = 0; at < data.len; at += WRITE_PIECE)
        if (!conn_write(c, data.ptr + at, MIN(data.len - at, WRITE_PIECE), s->limits.write_idle_ms, nullptr, nullptr))
            return false;
    return true;
}

// A request that could not be read: an empty answer, and the connection ends.
static void refuse(HttpServer *s, Conn *c, int status) {
    Buf b = {};
    buf_fmt(&b, "HTTP/1.1 %d %s\r\nconnection: close\r\ncontent-length: 0\r\n", status, reason(status));
    http_add_date(&b);
    buf_str(&b, S("\r\n"));
    write_all(s, c, buf_view(&b));
    buf_free(&b);
}

static bool owned_by_server(Str name) {
    return str_eq_nocase(name, S("connection")) || str_eq_nocase(name, S("content-length")) ||
           str_eq_nocase(name, S("transfer-encoding")) || str_eq_nocase(name, S("date"));
}

static bool headers_writable(const Headers *h) {
    list_for(const Header, it, h) if (!http_is_token(it->name) || !http_is_value(it->value)) return false;
    return true;
}

static bool respond(HttpServer *s, Conn *c, const HttpHead *head, HttpRes *res, bool keep) {
    if (!headers_writable(&res->headers) || res->status < 100 || res->status > 999) {
        // A value with a line break would split the answer.
        log_error("the answer to %.*s has a header or status that cannot be sent", STR_ARG(head->path));
        res->status = 500;
        res->headers.len = 0;
        res->body = S("");
    }
    int status = res->status;
    bool bodyless = status < 200 || status == 204 || status == 304;
    Buf b = {};
    buf_fmt(&b, "HTTP/1.%c %d %s\r\n", head->http10 ? '0' : '1', status, reason(status));
    list_for(const Header, it, &res->headers) {
        if (owned_by_server(it->name)) continue;
        for (size_t i = 0; i < it->name.len; i++) {
            char ch = it->name.ptr[i];
            buf_char(&b, ch >= 'A' && ch <= 'Z' ? (char)(ch + 32) : ch);
        }
        buf_fmt(&b, ": %.*s\r\n", STR_ARG(it->value));
    }
    if (!bodyless) buf_fmt(&b, "content-length: %zu\r\n", res->body.len);
    if (!keep && !head->http10) buf_str(&b, S("connection: close\r\n"));
    if (keep && head->http10) buf_str(&b, S("connection: keep-alive\r\n"));
    http_add_date(&b);
    buf_str(&b, S("\r\n"));
    Str body = bodyless || str_eq(head->method, S("HEAD")) ? S("") : res->body;
    bool ok;
    if (body.len <= WRITE_PIECE) { // one write, so that a small answer is one packet
        buf_str(&b, body);
        ok = write_all(s, c, buf_view(&b));
    } else {
        ok = write_all(s, c, buf_view(&b)) && write_all(s, c, body);
    }
    buf_free(&b);
    return ok;
}

// Takes what the client still sends before closing: closing with data unread resets the connection, and the client
// could lose the answer.
static void linger(HttpServer *s, Conn *c) {
    shutdown(conn_fd(c), SHUT_WR);
    int64_t deadline = mono_ms() + LINGER_TOTAL_MS;
    char chunk[16384];
    for (size_t total = 0; total < LINGER_BYTES;) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) return;
        ptrdiff_t n = conn_read(c, chunk, sizeof chunk, MIN(left, LINGER_IDLE_MS), s->shutdown, nullptr);
        if (n <= 0) return;
        total += (size_t)n;
    }
}

// ---- one connection -------------------------------------------------------------------------------------------------

typedef struct Body {
    Buf data;
    size_t max;
} Body;

static bool body_add(void *ctx, Str data) {
    Body *body = ctx;
    if (data.len > body->max - body->data.len) return false;
    buf_str(&body->data, data);
    return true;
}

// Reads the request head into *head. False: close the connection (an answer has been sent when one is due).
static bool read_head(HttpServer *s, Reader *r, Arena *a, bool first, HttpHead *head) {
    r->cancel = s->shutdown;
    r->idle_ms = 0;
    r->deadline = mono_ms() + (first ? s->limits.head_ms : s->limits.keep_alive_ms);
    bool started = first;
    size_t seen = 0;
    for (;;) {
        Str have = reader_buffered(r);
        if (have.len && !started) {
            started = true;
            r->deadline = mono_ms() + s->limits.head_ms;
        }
        // Parsing again is only worth it after a line has ended, or when the head has grown past what one may be.
        if (have.len > seen && (memchr(have.ptr + seen, '\n', have.len - seen) || have.len > HTTP_MAX_TARGET + 64)) {
            ptrdiff_t used = http_parse_head(a, have, head);
            if (used > 0) {
                reader_consume(r, (size_t)used);
                return true;
            }
            if (used < 0) {
                refuse(s, r->conn, (int)-used);
                linger(s, r->conn);
                return false;
            }
        }
        seen = have.len;
        Err err = {};
        if (reader_fill(r, &err) <= 0) return false;
    }
}

typedef enum BodyResult { BODY_OK, BODY_UNREAD, BODY_TOO_BIG, BODY_BROKEN } BodyResult;

static BodyResult read_body(HttpServer *s, Reader *r, const HttpHead *head, bool routed, Body *body) {
    if (!head->chunked && !head->length) return BODY_OK;
    if (head->has_length && head->length > body->max) return BODY_TOO_BIG;
    if (head->expect_continue) {
        // Nobody would read it: the answer comes instead of the invitation to send.
        if (!routed) return BODY_UNREAD;
        if (!reader_buffered(r).len && !write_all(s, r->conn, S("HTTP/1.1 100 Continue\r\n\r\n"))) return BODY_BROKEN;
    }
    r->cancel = nullptr; // the request is under way; shutting down waits for it
    r->idle_ms = s->limits.body_idle_ms;
    r->deadline = mono_ms() + s->limits.body_idle_ms * BODY_TOTAL_PER_IDLE;
    Err err = {};
    if (head->chunked) {
        bool stopped;
        if (reader_chunked(r, body_add, body, &stopped, &err)) return BODY_OK;
        if (stopped) return BODY_TOO_BIG;
        if (err.kind == NET_PROTOCOL || err.kind == NET_TOO_BIG) refuse(s, r->conn, 400);
        return BODY_BROKEN;
    }
    for (uint64_t left = head->length; left;) {
        Str data;
        ptrdiff_t n = reader_some(r, (size_t)left, &data, &err);
        if (n <= 0) return BODY_BROKEN;
        buf_str(&body->data, data);
        left -= (uint64_t)n;
    }
    return BODY_OK;
}

static Str peer_address(Arena *a, int fd) {
    struct sockaddr_storage addr = {};
    socklen_t len = sizeof addr;
    char text[INET6_ADDRSTRLEN] = "";
    if (getpeername(fd, (struct sockaddr *)&addr, &len) == 0) {
        if (addr.ss_family == AF_INET)
            inet_ntop(AF_INET, &((struct sockaddr_in *)&addr)->sin_addr, text, sizeof text);
        else if (addr.ss_family == AF_INET6)
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&addr)->sin6_addr, text, sizeof text);
    }
    return str_dup(a, str_from(text));
}

// Serves requests until the connection is over. True when a handler took the connection.
static bool serve_requests(HttpServer *s, Reader *r, Arena *a) {
    for (bool first = true;; first = false) {
        arena_reset(a);
        HttpHead head;
        if (!read_head(s, r, a, first, &head) || cancel_fired(s->shutdown)) return false;
        int64_t began = mono_ms();
        Body body = {};
        bool routed = router_max_body(s->router, head.method, head.path, &body.max);
        BodyResult got = read_body(s, r, &head, routed, &body);
        if (got == BODY_BROKEN) {
            buf_free(&body.data);
            linger(s, r->conn);
            return false;
        }
        if (got != BODY_OK) buf_free(&body.data);
        HttpReq req = {.a = a,
                       .method = head.method,
                       .target = head.target,
                       .path = head.path,
                       .query = head.query,
                       .headers = head.headers,
                       .body = buf_take(&body.data, a),
                       .body_too_big = got == BODY_TOO_BIG,
                       .peer = peer_address(a, conn_fd(r->conn)),
                       .shutdown = s->shutdown,
                       .conn = r->conn,
                       .http10 = head.http10};
        // What came after this request is the connection's again, for the next one or a WebSocket.
        bool unread = got != BODY_OK;
        Str rest = reader_buffered(r);
        if (!unread && rest.len) conn_unread(r->conn, rest.ptr, rest.len);
        r->buf.len = r->pos = 0;

        HttpRes res = {.a = a, .status = 200, .body = S("")};
        router_dispatch(s->router, &req, &res);
        log_debug("%.*s %.*s: %d in %lld ms", STR_ARG(head.method), STR_ARG(head.path), res.taken ? 101 : res.status,
                  (long long)(mono_ms() - began));
        if (res.taken) return true;
        bool keep = head.keep_alive && !unread && !cancel_fired(s->shutdown) &&
                    !http_has_token(&res.headers, "connection", "close");
        if (!respond(s, r->conn, &head, &res, keep)) return false;
        if (!keep) {
            if (unread) linger(s, r->conn);
            return false;
        }
    }
}

static void server_unref_locked(HttpServer *s) {
    bool last = --s->refs == 0;
    unlock(&s->mutex);
    if (!last) return;
    cancel_unref(s->shutdown);
    pthread_mutex_destroy(&s->mutex);
    pthread_cond_destroy(&s->changed);
    free(s->slots);
    free(s);
}

static void session_run(void *arg) {
    Session *session = arg;
    HttpServer *s = session->server;
    Reader r = {.conn = conn_from_fd(session->fd)};
    Arena *a = arena_new();
    if (!serve_requests(s, &r, a)) conn_close(r.conn);
    arena_free(a);
    reader_free(&r);
    lock(&s->mutex);
    close(s->slots[session->slot]);
    s->slots[session->slot] = -1;
    s->active--;
    cond_wake(&s->changed);
    free(session);
    server_unref_locked(s);
}

// ---- the server -----------------------------------------------------------------------------------------------------

static void start_session(HttpServer *s, int fd) {
    Session *session = xmalloc(sizeof *session);
    *session = (Session){.server = s, .fd = fd};
    lock(&s->mutex);
    while (s->slots[session->slot] >= 0) session->slot++; // one is free: active < max_conns
    s->slots[session->slot] = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (s->slots[session->slot] < 0) {
        unlock(&s->mutex);
        log_warn("cannot take a connection: no file descriptor left");
        close(fd);
        free(session);
        return;
    }
    s->active++;
    s->refs++;
    unlock(&s->mutex);
    thread_detach(thread_start("http", session_run, session));
}

static void accept_run(void *arg) {
    HttpServer *s = arg;
    while (!cancel_fired(s->shutdown)) {
        lock(&s->mutex);
        bool full = s->active >= s->max_conns;
        if (full) cond_wait_ms(&s->changed, &s->mutex, 50);
        unlock(&s->mutex);
        if (full) continue; // the rest wait in the listen queue
        struct pollfd p[2] = {{.fd = s->listen_fd, .events = POLLIN}, {.fd = cancel_fd(s->shutdown), .events = POLLIN}};
        if (poll(p, 2, -1) <= 0 || cancel_fired(s->shutdown)) continue;
        int fd = accept4(s->listen_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd >= 0) {
            start_session(s, fd);
        } else if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) {
            log_warn("cannot accept a connection: %s", strerrordesc_np(errno));
            cancel_wait(s->shutdown, 100);
        }
    }
    close(s->listen_fd);
}

HttpServer *http_serve_with(int listen_fd, const Router *router, int max_conns, Cancel *shutdown, HttpLimits limits) {
    HttpServer *s = xmalloc(sizeof *s);
    s->listen_fd = listen_fd;
    s->router = router;
    s->max_conns = max_conns > 0 ? max_conns : DEFAULT_MAX_CONNS;
    s->shutdown = cancel_ref(shutdown);
    s->limits = limits;
    s->slots = xmalloc((size_t)s->max_conns * sizeof *s->slots);
    for (int i = 0; i < s->max_conns; i++) s->slots[i] = -1;
    s->refs = 1;
    mutex_init(&s->mutex);
    cond_init(&s->changed);
    fcntl(listen_fd, F_SETFL, fcntl(listen_fd, F_GETFL) | O_NONBLOCK);
    s->acceptor = thread_start("http-accept", accept_run, s);
    return s;
}

HttpServer *http_serve(int listen_fd, const Router *router, int max_conns, Cancel *shutdown) {
    HttpLimits limits = {.head_ms = 30000, .keep_alive_ms = 300000, .body_idle_ms = 30000, .write_idle_ms = 60000};
    return http_serve_with(listen_fd, router, max_conns, shutdown, limits);
}

static void wait_idle_locked(HttpServer *s, int64_t ms) {
    int64_t deadline = mono_ms() + ms;
    while (s->active && mono_ms() < deadline) cond_wait_ms(&s->changed, &s->mutex, deadline - mono_ms());
}

void http_server_join(HttpServer *s, int64_t grace_ms) {
    if (!s) return;
    thread_join(s->acceptor);
    lock(&s->mutex);
    wait_idle_locked(s, grace_ms);
    if (s->active) {
        log_warn("closing %d connections that did not finish in time", s->active);
        for (int i = 0; i < s->max_conns; i++)
            if (s->slots[i] >= 0) shutdown(s->slots[i], SHUT_RDWR);
        wait_idle_locked(s, 1000);
    }
    server_unref_locked(s); // a handler that still runs keeps the server alive until it returns
}
