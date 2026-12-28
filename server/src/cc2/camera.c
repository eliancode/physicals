// The printer's built-in camera: one JPEG frame cut out of its MJPEG stream.
//
// The CC2 serves a `multipart/x-mixed-replace` stream on port 8080 (found on the real printer on 2026-12-07; any path
// answers). It needs no login. Each part has a `Content-Length`, so the first frame is read exactly and the connection
// is closed. Nothing is stored.
#include "cc2/internal.h"

#define MAX_FRAME ((size_t)4 * 1024 * 1024) // a frame is 640x360, about 35 KB
#define MAX_HEAD ((size_t)16 * 1024)        // how much to read looking for the first frame's start
#define PIECE ((size_t)16 * 1024)

typedef struct Grab {
    Arena *a;
    Str host;
    uint16_t port;
    Err *err;
} Grab;

static bool camera_failed(const Grab *g, Str why) {
    return fail(g->a, g->err, DEVICE_UNREACHABLE, "camera at %.*s:%u: %.*s", STR_ARG(g->host), (unsigned)g->port,
                STR_ARG(why));
}

// A network failure, named as the OS names it.
static bool io_failed(const Grab *g, const Err *e) {
    switch (e->kind) {
    case NET_REFUSED: return camera_failed(g, S("connection refused"));
    case NET_TIMEOUT: return camera_failed(g, S("no frame arrived in time"));
    case NET_UNREACHABLE: return camera_failed(g, S("host unreachable"));
    default: return camera_failed(g, cc2_dial_reason(g->a, e->msg, g->host, g->port));
    }
}

static bool other(const Grab *g, const char *why) { return fail(g->a, g->err, DEVICE_OTHER, "%s", why); }

// The `Content-Length` of the part whose header is `head`: the last line that starts so, if its value is a number.
static bool part_length(Str head, uint64_t *out) {
    Str line, last = STR_NONE, prefix = S("content-length:");
    while (str_next_line(&head, &line))
        if (line.len >= prefix.len && str_eq_nocase(str_sub(line, 0, prefix.len), prefix))
            last = str_from_pos(line, prefix.len);
    return str_is_some(last) && str_to_u64(str_trim(last), out);
}

static bool finish(const Grab *g, Str frame, Str *jpeg) {
    if (frame.len > MAX_FRAME) return other(g, "the camera frame is too large");
    if (!str_starts(frame, S("\xFF\xD8")) || !str_ends(frame, S("\xFF\xD9")))
        return other(g, "the camera frame is not a complete JPEG");
    *jpeg = str_dup(g->a, frame);
    return true;
}

typedef struct Scan {
    size_t start;  // where the first JPEG begins, once found
    size_t looked; // no marker begins before this
    bool found, has_length;
    uint64_t length;
} Scan;

// Looks at what has arrived. True when it is settled, with *ok saying how.
static bool examine(const Grab *g, Str buf, Scan *s, Str *jpeg, bool *ok) {
    *ok = false;
    if (!s->found) {
        if (buf.len >= 12 && !str_starts(buf, S("HTTP/"))) {
            *ok = other(g, "the camera port did not answer with HTTP");
            return true;
        }
        // The first JPEG starts with FF D8 FF, after the HTTP header and the part header.
        const char *at = memmem(buf.ptr + s->looked, buf.len - s->looked, "\xFF\xD8\xFF", 3);
        if (!at) {
            if (buf.len > MAX_HEAD) {
                *ok = other(g, "the camera did not send an image");
                return true;
            }
            s->looked = buf.len > 2 ? buf.len - 2 : 0;
            return false;
        }
        s->found = true;
        s->start = (size_t)(at - buf.ptr);
        s->looked = 0;
        s->has_length = part_length(str_sub(buf, 0, s->start), &s->length);
    }
    Str frame = str_from_pos(buf, s->start);
    if (s->has_length) {
        if (frame.len < s->length) return false;
        *ok = finish(g, str_sub(frame, 0, (size_t)s->length), jpeg);
        return true;
    }
    const char *end = memmem(frame.ptr + s->looked, frame.len - s->looked, "\xFF\xD9", 2);
    if (!end) {
        s->looked = frame.len > 1 ? frame.len - 1 : 0;
        return false;
    }
    *ok = finish(g, str_sub(frame, 0, (size_t)(end - frame.ptr) + 2), jpeg);
    return true;
}

static bool read_frame(const Grab *g, Conn *c, int64_t deadline, Buf *buf, Str *jpeg) {
    Scan scan = {};
    for (;;) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) return camera_failed(g, S("no frame arrived in time"));
        buf_reserve(buf, PIECE);
        Err e = {};
        ptrdiff_t n = conn_read(c, buf->ptr + buf->len, PIECE, left, nullptr, &e);
        if (n < 0) return io_failed(g, &e);
        // The stream ended: a frame is accepted only when it is complete.
        if (n == 0) return other(g, "the camera stream ended before a whole frame arrived");
        buf->len += (size_t)n;
        if (buf->len > MAX_FRAME + MAX_HEAD) return other(g, "the camera sent more than a frame without ending it");
        bool ok;
        if (examine(g, buf_view(buf), &scan, jpeg, &ok)) return ok;
    }
}

bool cc2_grab_jpeg(Arena *a, Str host, uint16_t port, int64_t timeout_ms, Str *jpeg, Err *err) {
    Grab g = {a, host, port, err};
    if (timeout_ms <= 0) return camera_failed(&g, S("no frame arrived in time"));
    int64_t deadline = mono_ms() + timeout_ms;
    Err e = {};
    Conn *c = conn_dial(a, host, port, false, timeout_ms, nullptr, &e);
    if (!c) return io_failed(&g, &e);
    Str request =
        str_fmt(a, "GET /?action=snapshot HTTP/1.0\r\nHost: %.*s\r\nAccept: image/jpeg\r\nConnection: close\r\n\r\n",
                STR_ARG(host));
    Buf buf = {};
    int64_t left = deadline - mono_ms();
    bool ok = conn_write(c, request.ptr, request.len, MAX(left, 1), nullptr, &e)
                  ? read_frame(&g, c, deadline, &buf, jpeg)
                  : io_failed(&g, &e);
    buf_free(&buf);
    conn_close(c);
    return ok;
}
