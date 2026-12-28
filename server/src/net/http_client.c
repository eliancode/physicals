// The HTTP/1.1 client. A connection is kept per origin and used again; a request is sent a second time only when a
// kept connection turns out to be closed and nothing of an answer arrived.
#include "net/internal.h"

enum {
    DEFAULT_TIMEOUT_MS = 30000,
    DEFAULT_MAX_BODY = 64 << 20,
    MAX_KEPT = 8,
    MAX_LINE = 64 << 10,
    MAX_REPLY_HEADERS = 256,
    MAX_REPLY_HEAD = 1 << 20,
    MAX_SKIPPED_BODY = 64 << 10, // of a redirect, read so the connection can be used again
    PIECE = 64 << 10,
};

typedef struct Kept {
    char *origin;
    Conn *conn;
} Kept;

struct HttpClient {
    Kept kept[MAX_KEPT]; // oldest first
    size_t count;
};

HttpClient *http_client_new(void) { return xmalloc(sizeof(HttpClient)); }

static Kept forget(HttpClient *c, size_t at) {
    Kept k = c->kept[at];
    memmove(c->kept + at, c->kept + at + 1, (--c->count - at) * sizeof k);
    return k;
}

static void drop(Kept k) {
    free(k.origin);
    conn_close(k.conn);
}

void http_client_free(HttpClient *c) {
    if (!c) return;
    while (c->count) drop(forget(c, 0));
    free(c);
}

static Conn *take(HttpClient *c, const char *origin) {
    for (size_t i = 0; i < c->count; i++) {
        if (strcmp(c->kept[i].origin, origin) != 0) continue;
        Kept k = forget(c, i);
        free(k.origin);
        return k.conn;
    }
    return nullptr;
}

static void keep(HttpClient *c, const char *origin, Conn *conn) {
    if (c->count == MAX_KEPT) drop(forget(c, 0));
    size_t len = strlen(origin) + 1;
    c->kept[c->count] = (Kept){xmalloc(len), conn};
    memcpy(c->kept[c->count].origin, origin, len);
    c->count++;
}

// An idle connection that has something to read was closed by the server, or is out of step.
static bool stale(Conn *conn) {
    char byte;
    Err err = {};
    return conn_read(conn, &byte, 1, 0, nullptr, &err) >= 0 || err.kind != NET_TIMEOUT;
}

// ---- one request and its answer -------------------------------------------------------------------------------------

typedef struct Request {
    const HttpCall *call;
    Str method;
    Url url;
    Headers headers;
    bool has_body; // a redirect to GET drops it
} Request;

typedef struct Exchange {
    Arena *a;
    Reader reader;
    bool body_taken; // body_next has been called, so the request cannot be sent again
    bool sent_all;
    int status;
    bool http10;
    Headers headers;
} Exchange;

static Str authority(Arena *a, const Url *url) {
    bool ipv6 = str_find_char(url->host, ':') >= 0;
    bool usual = url->port == (str_eq(url->scheme, S("https")) ? 443 : 80);
    Str host = str_fmt(a, ipv6 ? "[%.*s]" : "%.*s", STR_ARG(url->host));
    return usual ? host : str_fmt(a, "%.*s:%u", STR_ARG(host), url->port);
}

static Str full_url(Arena *a, const Url *url) {
    Str host = authority(a, url);
    return str_fmt(a, "%.*s://%.*s%.*s", STR_ARG(url->scheme), STR_ARG(host), STR_ARG(url->path));
}

static bool send_piece(Exchange *x, Str data, Err *err) {
    for (size_t at = 0; at < data.len; at += PIECE)
        if (!conn_write(x->reader.conn, data.ptr + at, MIN(data.len - at, PIECE), reader_wait_ms(&x->reader),
                        x->reader.cancel, err))
            return false;
    return true;
}

static bool send_request(Exchange *x, const Request *req, Err *err) {
    const HttpCall *call = req->call;
    bool streamed = req->has_body && call->body_next;
    Str body = req->has_body && !streamed ? call->body : S("");
    uint64_t length = streamed ? call->content_length : body.len;
    Buf head = {};
    Str host = authority(x->a, &req->url);
    buf_fmt(&head, "%.*s %.*s HTTP/1.1\r\n", STR_ARG(req->method), STR_ARG(req->url.path));
    if (!str_is_some(header_get(&req->headers, "host"))) buf_fmt(&head, "Host: %.*s\r\n", STR_ARG(host));
    if (!str_is_some(header_get(&req->headers, "user-agent")))
        buf_str(&head, S("User-Agent: physical-server/" PHYSICAL_VERSION "\r\n"));
    if (!str_is_some(header_get(&req->headers, "accept"))) buf_str(&head, S("Accept: */*\r\n"));
    list_for(const Header, it, &req->headers) buf_fmt(&head, "%.*s: %.*s\r\n", STR_ARG(it->name), STR_ARG(it->value));
    bool wants_length = req->has_body && (streamed || length || str_eq(req->method, S("POST")) ||
                                          str_eq(req->method, S("PUT")) || str_eq(req->method, S("PATCH")));
    if (wants_length && !str_is_some(header_get(&req->headers, "content-length")))
        buf_fmt(&head, "Content-Length: %llu\r\n", (unsigned long long)length);
    buf_str(&head, S("\r\n"));
    bool together = !streamed && body.len <= PIECE;
    if (together) buf_str(&head, body);
    bool ok = send_piece(x, buf_view(&head), err);
    buf_free(&head);
    if (!ok) return false;
    if (!streamed) return together || send_piece(x, body, err);
    uint64_t sent = 0;
    Str chunk;
    for (;;) {
        x->body_taken = true;
        if (!call->body_next(call->body_ctx, &chunk)) break;
        if (chunk.len > length - sent) return net_fail(err, NET_OTHER, "the body is longer than its content_length");
        sent += chunk.len;
        if (!send_piece(x, chunk, err)) return false;
    }
    if (sent != length) return net_fail(err, NET_OTHER, "the body is shorter than its content_length");
    return true;
}

static bool status_line(Str line, Exchange *x) {
    if (line.len < 12 || !str_starts(line, S("HTTP/1.")) || line.ptr[8] != ' ') return false;
    if (line.ptr[7] != '0' && line.ptr[7] != '1') return false;
    if (line.len > 12 && line.ptr[12] != ' ') return false;
    int status = 0;
    for (int i = 9; i < 12; i++) {
        if (line.ptr[i] < '0' || line.ptr[i] > '9') return false;
        status = status * 10 + (line.ptr[i] - '0');
    }
    x->status = status;
    x->http10 = line.ptr[7] == '0';
    return status >= 100;
}

static bool read_reply_head(Exchange *x, Err *err) {
    size_t total = 0;
    do {
        Str line;
        if (!reader_line(&x->reader, MAX_LINE, false, &line, err)) return false;
        if (!status_line(line, x)) return net_fail(err, NET_PROTOCOL, "the answer is not HTTP/1.x");
        x->headers = (Headers){};
        for (;;) {
            if (!reader_line(&x->reader, MAX_LINE, false, &line, err)) return false;
            if (!line.len) break;
            total += line.len + 2;
            Str name, value;
            if (!http_header_line(line, &name, &value))
                return net_fail(err, NET_PROTOCOL, "the answer has a malformed header");
            if (x->headers.len >= MAX_REPLY_HEADERS || total > MAX_REPLY_HEAD)
                return net_fail(err, NET_TOO_BIG, "the answer has too many headers");
            list_push(x->a, &x->headers, ((Header){str_lower(x->a, name), str_dup(x->a, value)}));
        }
        total += 64;
        if (total > MAX_REPLY_HEAD) return net_fail(err, NET_TOO_BIG, "the answer has too many headers");
    } while (x->status < 200 && x->status != 101); // 100 Continue and its like come before the answer
    return true;
}

typedef struct Sink {
    const HttpCall *call;
    Buf body;
    size_t max;
    bool skip; // the body of a redirect
    size_t skipped;
    int kind; // why it stopped
} Sink;

static bool sink_add(void *ctx, Str data) {
    Sink *s = ctx;
    if (s->skip) {
        s->skipped += data.len;
        return s->skipped <= MAX_SKIPPED_BODY;
    }
    if (s->call->on_data) {
        if (!data.len || s->call->on_data(s->call->data_ctx, data)) return true;
        s->kind = NET_CANCELLED;
        return false;
    }
    if (data.len > s->max - s->body.len) {
        s->kind = NET_TOO_BIG;
        return false;
    }
    buf_str(&s->body, data);
    return true;
}

static bool stopped(const Sink *sink, Err *err) {
    if (sink->skip) return true;
    if (sink->kind == NET_TOO_BIG) return net_fail(err, NET_TOO_BIG, "the answer is larger than the limit");
    return net_fail(err, NET_CANCELLED, "the answer was not wanted any more");
}

// Reads the body into the sink. *reusable: the connection can carry another request.
static bool read_reply_body(Exchange *x, bool head_request, Sink *sink, bool *reusable, Err *err) {
    Reader *r = &x->reader;
    *reusable = x->http10 ? http_has_token(&x->headers, "connection", "keep-alive")
                          : !http_has_token(&x->headers, "connection", "close");
    if (x->status == 101) *reusable = false;
    if (head_request || x->status < 200 || x->status == 204 || x->status == 304) return true;
    bool has_length;
    uint64_t length;
    if (str_is_some(header_get(&x->headers, "transfer-encoding"))) {
        if (str_is_some(header_get(&x->headers, "content-length"))) *reusable = false;
        if (http_has_token(&x->headers, "transfer-encoding", "chunked")) {
            bool was_stopped;
            if (reader_chunked(r, sink_add, sink, &was_stopped, err)) return true;
            *reusable = false;
            return was_stopped && stopped(sink, err);
        }
        has_length = false;
    } else if (!http_content_length(&x->headers, &has_length, &length)) {
        return net_fail(err, NET_PROTOCOL, "the answer has a bad Content-Length");
    }
    if (has_length && !sink->skip && !sink->call->on_data && length > sink->max)
        return net_fail(err, NET_TOO_BIG, "the answer is larger than the limit");
    if (!has_length) *reusable = false; // the body ends where the connection does
    for (uint64_t left = has_length ? length : UINT64_MAX; left;) {
        Str data;
        ptrdiff_t n = reader_some(r, (size_t)MIN(left, SIZE_MAX), &data, err);
        if (n < 0) return false;
        if (n == 0) return !has_length || net_fail(err, NET_CLOSED, "the connection closed before the whole answer");
        if (has_length) left -= (uint64_t)n;
        if (!sink_add(sink, data)) {
            *reusable = false;
            return stopped(sink, err);
        }
    }
    return true;
}

// ---- redirects ------------------------------------------------------------------------------------------------------

static bool is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// Drops "." and ".." from a path with its query.
static Str without_dots(Arena *a, Str path) {
    Str query = S("");
    ptrdiff_t at = str_find_char(path, '?');
    if (at >= 0) {
        query = str_from_pos(path, (size_t)at);
        path = str_sub(path, 0, (size_t)at);
    }
    Buf b = {};
    Str rest = str_from_pos(path, 1), part;
    bool directory = false;
    while (str_next_split(&rest, '/', &part)) {
        directory = str_eq(part, S(".")) || str_eq(part, S(".."));
        if (str_eq(part, S(".."))) {
            ptrdiff_t up = str_rfind_char(buf_view(&b), '/');
            b.len = up > 0 ? (size_t)up : 0;
        } else if (!str_eq(part, S("."))) {
            buf_char(&b, '/');
            buf_str(&b, part);
        }
    }
    if (directory || !b.len) buf_char(&b, '/');
    buf_str(&b, query);
    return buf_take(&b, a);
}

static bool resolve_location(Arena *a, const Url *base, Str location, Url *out, Err *err) {
    location = str_trim_ascii(location);
    Str target = location, host = authority(a, base);
    ptrdiff_t colon = str_find_char(location, ':'), slash = str_find_char(location, '/');
    bool absolute = colon > 0 && (slash < 0 || colon < slash);
    if (str_starts(location, S("//"))) {
        target = str_fmt(a, "%.*s:%.*s", STR_ARG(base->scheme), STR_ARG(location));
    } else if (!absolute) {
        ptrdiff_t q = str_find_char(base->path, '?');
        Str path = q < 0 ? base->path : str_sub(base->path, 0, (size_t)q);
        Str before = S("");
        if (str_starts(location, S("?")))
            before = path;
        else if (!location.len || location.ptr[0] == '#')
            before = base->path;
        else if (location.ptr[0] != '/')
            before = str_sub(path, 0, (size_t)str_rfind_char(path, '/') + 1);
        target =
            str_fmt(a, "%.*s://%.*s%.*s%.*s", STR_ARG(base->scheme), STR_ARG(host), STR_ARG(before), STR_ARG(location));
    }
    if (!url_parse(a, target, out, err)) return false;
    out->path = without_dots(a, out->path);
    if (!str_eq(out->scheme, S("http")) && !str_eq(out->scheme, S("https")))
        return fail(a, err, NET_PROTOCOL, "a redirect to something that is not http or https");
    return true;
}

static void remove_header(Headers *h, const char *name) {
    Str want = str_from(name);
    for (size_t i = 0; i < h->len;) {
        if (str_eq_nocase(h->items[i].name, want))
            list_remove(h, i);
        else
            i++;
    }
}

static void redirect(Request *req, int status, const Url *next) {
    if ((status == 303 && !str_eq(req->method, S("HEAD"))) ||
        ((status == 301 || status == 302) && str_eq(req->method, S("POST")))) {
        req->method = S("GET");
        req->has_body = false;
        remove_header(&req->headers, "content-type");
        remove_header(&req->headers, "content-length");
        remove_header(&req->headers, "content-encoding");
    }
    bool same =
        str_eq(req->url.scheme, next->scheme) && str_eq(req->url.host, next->host) && req->url.port == next->port;
    if (!same) { // secrets are for the server they were meant for
        remove_header(&req->headers, "authorization");
        remove_header(&req->headers, "cookie");
        remove_header(&req->headers, "proxy-authorization");
        remove_header(&req->headers, "host");
    }
    req->url = *next;
}

// ---- the call -------------------------------------------------------------------------------------------------------

static bool explain(Arena *a, const Request *req, const Err *why, Err *err) {
    Str host = authority(a, &req->url);
    return fail(a, err, why->kind, "%.*s %.*s://%.*s: %.*s", STR_ARG(req->method), STR_ARG(req->url.scheme),
                STR_ARG(host), STR_ARG(why->msg));
}

// Sends the request over a kept or a new connection and reads the head of the answer.
static bool open_exchange(Arena *a, HttpClient *c, const Request *req, const char *origin, int64_t deadline,
                          Exchange *x, Err *err) {
    const HttpCall *call = req->call;
    bool once = call->no_retry || call->reuse_only;
    for (int attempt = 0;; attempt++) {
        Conn *conn = take(c, origin);
        if (conn && stale(conn)) {
            conn_close(conn);
            conn = nullptr;
        }
        bool reused = conn != nullptr;
        if (!conn && call->reuse_only) {
            Err why = {NET_CLOSED, S("the connection of the earlier request is not open any more")};
            return explain(a, req, &why, err);
        }
        if (!conn) {
            int64_t left = deadline < 0 ? -1 : MAX(deadline - mono_ms(), 0);
            if (call->idle_timeout_ms > 0) left = left < 0 ? call->idle_timeout_ms : MIN(left, call->idle_timeout_ms);
            conn = conn_dial(a, req->url.host, req->url.port, str_eq(req->url.scheme, S("https")), left, call->cancel,
                             err);
            if (!conn) return false;
        }
        x->reader =
            (Reader){.conn = conn, .cancel = call->cancel, .deadline = deadline, .idle_ms = call->idle_timeout_ms};
        x->body_taken = false;
        Err failed = {}, unanswered = {};
        x->sent_all = send_request(x, req, &failed);
        // A server may answer (401, 413) and close before the whole body is there: its answer says more.
        bool readable = x->sent_all || failed.kind == NET_CLOSED;
        if (readable && read_reply_head(x, &unanswered)) return true;
        if (x->sent_all) failed = unanswered;
        bool nothing = !x->reader.got_bytes;
        reader_free(&x->reader);
        conn_close(conn);
        if (reused && !once && !attempt && nothing && failed.kind == NET_CLOSED && !x->body_taken) continue;
        return explain(a, req, &failed, err);
    }
}

static bool prepare(Arena *a, const HttpCall *call, Request *req, Err *err) {
    *req = (Request){.call = call, .method = str_from(call->method ? call->method : "GET"), .has_body = true};
    if (!http_is_token(req->method)) return fail(a, err, NET_OTHER, "bad request method");
    if (!url_parse(a, call->url, &req->url, err)) return false;
    if (!str_eq(req->url.scheme, S("http")) && !str_eq(req->url.scheme, S("https")))
        return fail(a, err, NET_OTHER, "only http and https can be called");
    list_for(const Header, it, &call->headers) {
        // A line break in a header would add headers, or a whole request.
        if (!http_is_token(it->name) || !http_is_value(it->value))
            return fail(a, err, NET_OTHER, "the header `%.*s` cannot be sent", STR_ARG(str_lower(a, it->name)));
        if (str_eq_nocase(it->name, S("transfer-encoding")))
            return fail(a, err, NET_OTHER, "Transfer-Encoding cannot be set");
        if (str_eq_nocase(it->name, S("content-length"))) {
            uint64_t n, real = call->body_next ? call->content_length : call->body.len;
            if (!str_to_u64(it->value, &n) || n != real)
                return fail(a, err, NET_OTHER, "Content-Length does not match the body");
        }
        list_push(a, &req->headers, *it);
    }
    return true;
}

bool http_call(Arena *a, HttpClient *c, const HttpCall *call, HttpReply *out, Err *err) {
    *out = (HttpReply){.body = S("")};
    Request req;
    if (!prepare(a, call, &req, err)) return false;
    int64_t timeout = call->timeout_ms ? call->timeout_ms : DEFAULT_TIMEOUT_MS;
    int64_t deadline = timeout < 0 ? -1 : mono_ms() + MIN(timeout, INT64_MAX / 4);
    for (int redirects = 0;; redirects++) {
        Str host = authority(a, &req.url);
        char *origin = str_c(a, str_fmt(a, "%.*s://%.*s", STR_ARG(req.url.scheme), STR_ARG(host)));
        Exchange x = {.a = a};
        if (!open_exchange(a, c, &req, origin, deadline, &x, err)) return false;

        Url next;
        Str location = header_get(&x.headers, "location");
        bool follow = call->max_redirects > 0 && is_redirect(x.status) && str_is_some(location);
        // A streamed body cannot be sent again.
        if (follow && call->body_next && req.has_body && (x.status == 307 || x.status == 308)) follow = false;
        Err why = {};
        bool ok = true, reusable = false;
        if (follow && redirects >= call->max_redirects) ok = net_fail(&why, NET_PROTOCOL, "too many redirects");
        Sink sink = {.call = call, .max = call->max_body ? call->max_body : DEFAULT_MAX_BODY, .skip = follow};
        ok = ok && read_reply_body(&x, str_eq(req.method, S("HEAD")), &sink, &reusable, &why);
        bool more = reader_buffered(&x.reader).len > 0;
        Conn *conn = x.reader.conn;
        reader_free(&x.reader);
        if (ok && reusable && !more && x.sent_all)
            keep(c, origin, conn);
        else
            conn_close(conn);
        if (!ok) {
            buf_free(&sink.body);
            return explain(a, &req, &why, err);
        }
        if (!follow) {
            out->status = x.status;
            out->headers = x.headers;
            out->body = buf_take(&sink.body, a);
            out->final_url = full_url(a, &req.url);
            return true;
        }
        buf_free(&sink.body);
        if (!resolve_location(a, &req.url, location, &next, err)) return false;
        redirect(&req, x.status, &next);
    }
}
