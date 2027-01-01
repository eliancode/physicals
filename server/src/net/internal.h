// What the files of the HTTP side share, and what their tests reach into. Not for other components.
#pragma once
#include "net/net.h"

// ---- connections (conn.c) -------------------------------------------------------------------------------------------
// The next reads give these bytes first.
void conn_unread(Conn *c, const void *data, size_t len);
// Waits until the connection has something to read (bit 1) or one of `also` is readable (bit 2; -1 is passed over). 0:
// the time ran out.
int conn_wait(Conn *c, const int *also, size_t count, int64_t timeout_ms, Cancel *cancel);
// Fills err with a constant message.
bool net_fail(Err *err, int kind, const char *message);

// ---- a buffered reader for HTTP (conn.c) ----------------------------------------------------------------------------
typedef struct Reader {
    Conn *conn;
    Cancel *cancel;
    int64_t deadline; // mono_ms(), < 0: none
    int64_t idle_ms;  // the longest wait for one read, <= 0: none
    Buf buf;
    size_t pos;     // buf[pos..] is not consumed yet
    bool got_bytes; // something arrived since the caller cleared it
} Reader;

void reader_free(Reader *r);
int64_t reader_wait_ms(const Reader *r); // for the next read or write, from deadline and idle_ms
static inline Str reader_buffered(const Reader *r) { return str_sub(buf_view(&r->buf), r->pos, r->buf.len); }
static inline void reader_consume(Reader *r, size_t n) { r->pos += n; }
ptrdiff_t reader_fill(Reader *r, Err *err);                        // appends one read. 0: closed; -1: error
ptrdiff_t reader_some(Reader *r, size_t max, Str *data, Err *err); // consumes up to max; valid until the next call
// One line without its end, at most max bytes. `crlf`: a bare LF is an error. A closed stream is NET_CLOSED.
bool reader_line(Reader *r, size_t max, bool crlf, Str *line, Err *err);
// The chunked coding of a body, with its trailers. The sink returns false to stop (then the result is false and
// *stopped true).
typedef bool (*BodySink)(void *ctx, Str data);
bool reader_chunked(Reader *r, BodySink sink, void *ctx, bool *stopped, Err *err);

// ---- percent-encoding (url.c) ---------------------------------------------------------------------------------------
int http_hex_digit(char c); // -1: not one
// Percent-decoding that keeps what is not an escape, as the Rust server read paths and queries.
Str http_decode_lenient(Arena *a, Str s, bool plus_is_space);

// ---- headers (url.c) ------------------------------------------------------------------------------------------------
bool http_is_token(Str s);
bool http_is_value(Str s); // no control characters but tab
// One "name: value" line into out, or false.
bool http_header_line(Str line, Str *name, Str *value);
// Whether a comma-separated header (all its occurrences) holds `token`, ignoring case.
bool http_has_token(const Headers *h, const char *name, const char *token);
// Content-Length headers: false when they are malformed or differ. *has false when there is none.
bool http_content_length(const Headers *h, bool *has, uint64_t *length);

// ---- the server (http_server.c, router.c) ---------------------------------------------------------------------------
enum {
    HTTP_MAX_HEADERS = 100,
    HTTP_MAX_TARGET = 65534,
    HTTP_MAX_HEAD = 8192 + 4096 * 100, // hyper's read buffer
};

typedef struct HttpHead {
    Str method, target, path, query; // query STR_NONE without a '?'
    Headers headers;                 // names in lower case
    bool http10;
    bool chunked;
    bool has_length;
    uint64_t length;
    bool keep_alive;
    bool expect_continue;
} HttpHead;

// Reads a request head from the start of `data`. >0: the bytes it took. 0: not complete yet. <0: minus the status to
// answer (400, 414, 431). `out` points into `a`, never into `data`.
ptrdiff_t http_parse_head(Arena *a, Str data, HttpHead *out);

typedef struct HttpLimits {
    int64_t head_ms;       // from the first byte of a request (or from accept) to the end of its head
    int64_t keep_alive_ms; // between two requests
    int64_t body_idle_ms;
    int64_t write_idle_ms;
} HttpLimits;
HttpServer *http_serve_with(int listen_fd, const Router *router, int max_conns, Cancel *shutdown, HttpLimits limits);

// "date: Sun, 27 Dec 2026 13:40:34 GMT" and its line end.
void http_add_date(Buf *b);

// The body limit of the route a request would take; false when none would (404 or 405).
bool router_max_body(const Router *r, Str method, Str path, size_t *max_body);

// ---- WebSocket (ws.c) -----------------------------------------------------------------------------------------------
Ws *ws_from_conn(Conn *c, bool server); // for tests
