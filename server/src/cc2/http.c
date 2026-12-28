// Reading the printer's HTTP/1.x replies, for the upload and the time-lapse download.
//
// By hand because an upload must stay on one connection and never be retried: that has to be a property of this code,
// not of a client's connection pool. Everything here is what the printer sends, so every size is checked.
#include "cc2/internal.h"

#define MAX_LINE 8192 // including the line end
#define READ_PIECE ((size_t)64 * 1024)

void cc2_reader_free(Cc2Reader *r) { buf_free(&r->buf); }

Str cc2_dial_reason(Arena *a, Str message, Str host, uint16_t port) {
    Str prefix = str_fmt(a, "cannot connect to %.*s:%u: ", STR_ARG(host), (unsigned)port);
    return str_starts(message, prefix) ? str_from_pos(message, prefix.len) : message;
}

static size_t buffered(const Cc2Reader *r) { return r->buf.len - r->pos; }

// One read, appended to `into`. 0: the other side closed; -1: error.
static ptrdiff_t read_more(Cc2Reader *r, Arena *a, Buf *into, size_t max, Err *err) {
    int64_t left = r->deadline - mono_ms();
    if (left <= 0) {
        fail(a, err, NET_TIMEOUT, "timed out");
        return -1;
    }
    size_t piece = MIN(max, READ_PIECE);
    buf_reserve(into, piece);
    ptrdiff_t n = conn_read(r->conn, into->ptr + into->len, piece, left, r->cancel, err);
    if (n > 0) into->len += (size_t)n;
    return n;
}

static ptrdiff_t fill(Cc2Reader *r, Arena *a, Err *err) {
    if (r->pos) {
        memmove(r->buf.ptr, r->buf.ptr + r->pos, buffered(r));
        r->buf.len -= r->pos;
        r->pos = 0;
    }
    return read_more(r, a, &r->buf, READ_PIECE, err);
}

static bool read_line(Cc2Reader *r, Arena *a, Str *line, Err *err) {
    size_t scanned = 0, take;
    *line = STR_NONE;
    for (;;) {
        size_t have = MIN(buffered(r), MAX_LINE);
        const char *end = have > scanned ? memchr(r->buf.ptr + r->pos + scanned, '\n', have - scanned) : nullptr;
        if (end) {
            take = (size_t)(end - (r->buf.ptr + r->pos)) + 1;
            break;
        }
        scanned = have;
        take = have;
        if (have == MAX_LINE) break;
        ptrdiff_t n = fill(r, a, err);
        if (n < 0) return false;
        if (n == 0) break;
    }
    if (take == 0) return fail(a, err, NET_CLOSED, "unexpected end of file");
    Str text = str_dup(a, (Str){r->buf.ptr + r->pos, take});
    r->pos += take;
    if (!utf8_valid(text)) return fail(a, err, NET_PROTOCOL, "stream did not contain valid UTF-8");
    if (!str_ends(text, S("\n"))) return fail(a, err, NET_PROTOCOL, "HTTP line too long");
    while (text.len && (text.ptr[text.len - 1] == '\n' || text.ptr[text.len - 1] == '\r')) text.len--;
    *line = text;
    return true;
}

static bool read_exact(Cc2Reader *r, Arena *a, Buf *body, size_t n, Err *err) {
    size_t have = MIN(buffered(r), n);
    if (have) buf_add(body, r->buf.ptr + r->pos, have);
    r->pos += have;
    for (size_t left = n - have; left;) {
        ptrdiff_t got = read_more(r, a, body, left, err);
        if (got < 0) return false;
        if (got == 0) return fail(a, err, NET_CLOSED, "early eof");
        left -= (size_t)got;
    }
    return true;
}

// Rust's usize::from_str_radix(.., 16): an optional `+`, then hex digits only, without overflow.
static bool parse_hex(Str s, size_t *out) {
    if (s.len && s.ptr[0] == '+') s = str_from_pos(s, 1);
    if (!s.len) return false;
    size_t n = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        int d = c >= '0' && c <= '9'   ? c - '0'
                : c >= 'a' && c <= 'f' ? c - 'a' + 10
                : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                       : -1;
        if (d < 0 || n > SIZE_MAX / 16) return false;
        n = n * 16 + (size_t)d;
    }
    *out = n;
    return true;
}

static bool read_chunks(Cc2Reader *r, Arena *a, size_t max_body, Buf *body, Err *err) {
    for (;;) {
        Arena *lines = arena_new(); // framing lines are not kept, however many there are
        Str line, size_text;
        size_t size = 0;
        bool ok = read_line(r, lines, &line, err);
        if (ok) {
            str_cut(line, S(";"), &size_text, &line);
            if (!parse_hex(str_trim(size_text), &size)) ok = fail(a, err, NET_PROTOCOL, "bad chunk size");
        }
        bool last = ok && size == 0;
        if (last) { // trailers, until the blank line
            do {
                arena_reset(lines);
                ok = read_line(r, lines, &line, err);
            } while (ok && line.len);
        } else if (ok) {
            if (body->len > max_body || size > max_body - body->len)
                ok = fail(a, err, NET_TOO_BIG, "response body too large");
            ok = ok && read_exact(r, a, body, size, err) && read_line(r, lines, &line, err);
            if (ok && line.len) ok = fail(a, err, NET_PROTOCOL, "bad chunk framing");
        }
        // The message of a failed read lives in `lines`.
        if (!ok && err) err->msg = str_dup(a, err->msg);
        arena_free(lines);
        if (!ok) return false;
        if (last) return true;
    }
}

typedef struct Head {
    uint64_t length;
    bool has_length, chunked;
} Head;

static bool header(Arena *a, Str line, Head *head, bool *keep_alive, Err *err) {
    Str name, value;
    if (!str_cut(line, S(":"), &name, &value)) return fail(a, err, NET_PROTOCOL, "bad HTTP header");
    name = str_trim(name);
    value = str_trim(value);
    if (str_eq_nocase(name, S("content-length"))) {
        if (!str_to_u64(value, &head->length)) return fail(a, err, NET_PROTOCOL, "bad Content-Length");
        head->has_length = true;
    } else if (str_eq_nocase(name, S("transfer-encoding"))) {
        head->chunked = str_has(str_lower(a, value), S("chunked"));
    } else if (str_eq_nocase(name, S("connection"))) {
        Str v = str_lower(a, value);
        if (str_has(v, S("close")))
            *keep_alive = false;
        else if (str_has(v, S("keep-alive")))
            *keep_alive = true;
    }
    return true;
}

static bool read_head(Cc2Reader *r, Arena *a, Cc2Reply *out, Head *head, Err *err) {
    Str line, version = STR_NONE, code = STR_NONE;
    if (!read_line(r, a, &line, err)) return false;
    Str rest = line;
    str_next_word(&rest, &version);
    uint64_t status;
    if (!str_next_word(&rest, &code) || !str_to_u64(code, &status) || status > UINT16_MAX)
        return fail(a, err, NET_PROTOCOL, "bad HTTP status line");
    if (!str_starts(version, S("HTTP/1."))) return fail(a, err, NET_PROTOCOL, "not an HTTP/1.x answer");
    out->status = (int)status;
    out->keep_alive = !str_eq(version, S("HTTP/1.0"));
    // A printer that never ends its headers is stopped by the deadline, and takes no memory meanwhile.
    Arena *lines = arena_new();
    bool ok;
    for (;;) {
        arena_reset(lines);
        ok = read_line(r, lines, &line, err);
        if (!ok || !line.len) break;
        ok = header(lines, line, head, &out->keep_alive, err);
        if (!ok) break;
    }
    if (!ok && err) err->msg = str_dup(a, err->msg);
    arena_free(lines);
    return ok;
}

static bool read_body(Cc2Reader *r, Arena *a, size_t max_body, Cc2Reply *out, const Head *head, Err *err) {
    if ((out->status >= 100 && out->status < 200) || out->status == 204 || out->status == 304) return true;
    if (head->chunked) return read_chunks(r, a, max_body, &out->body, err);
    if (head->has_length) {
        if (head->length > max_body) return fail(a, err, NET_TOO_BIG, "response body too large");
        return read_exact(r, a, &out->body, (size_t)head->length, err);
    }
    // Ended by the connection closing: it cannot carry another request.
    out->keep_alive = false;
    if (buffered(r)) buf_add(&out->body, r->buf.ptr + r->pos, buffered(r));
    r->pos = r->buf.len;
    for (;;) {
        if (out->body.len > max_body) return fail(a, err, NET_TOO_BIG, "response body too large");
        ptrdiff_t n = read_more(r, a, &out->body, max_body + 1 - out->body.len, err);
        if (n < 0) return false;
        if (n == 0) return true;
    }
}

bool cc2_read_reply(Cc2Reader *r, Arena *a, size_t max_body, Cc2Reply *out, Err *err) {
    *out = (Cc2Reply){};
    Head head = {};
    if (read_head(r, a, out, &head, err) && read_body(r, a, max_body, out, &head, err)) return true;
    buf_free(&out->body);
    return false;
}
