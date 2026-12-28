// File upload: `PUT /upload` in 1 MB chunks, every chunk on one kept-alive connection, never retried or resumed.
//
// The printer treats the upload as one session, and a retried chunk corrupts the file.
#include "base/hash.h"
#include "cc2/internal.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#define CHUNK_BYTES ((size_t)1 << 20)
#define MAX_REPLY_BODY ((size_t)1 << 20)

Conn *cc2_dial_file_port(Arena *a, const Cc2Http *to, Cancel *cancel, Err *err) {
    Err why = {};
    Conn *c = conn_dial(a, to->host, to->port, false, to->connect_ms, cancel, &why);
    if (c) return c;
    if (why.kind == NET_TIMEOUT) {
        Str limit = cc2_duration(a, (uint64_t)to->connect_ms);
        fail(a, err, DEVICE_UNREACHABLE, "could not connect to the printer's file port %.*s:%u within %.*s",
             STR_ARG(to->host), (unsigned)to->port, STR_ARG(limit));
        return nullptr;
    }
    Str reason = cc2_dial_reason(a, why.msg, to->host, to->port);
    fail(a, err, DEVICE_UNREACHABLE, "could not connect to the printer's file port %.*s:%u: %.*s", STR_ARG(to->host),
         (unsigned)to->port, STR_ARG(reason));
    return nullptr;
}

static void add_request(Buf *head, const Cc2Http *to, Str name, Str md5, size_t start, size_t len, size_t total) {
    buf_str(head, S("PUT /upload HTTP/1.1\r\nHost: "));
    buf_str(head, to->host);
    buf_fmt(head, ":%u\r\nUser-Agent: physical-tools\r\nAccept: application/json\r\n", (unsigned)to->port);
    buf_fmt(head, "Content-Type: application/octet-stream\r\nContent-Length: %zu\r\n", len);
    buf_fmt(head, "Content-Range: bytes %zu-%zu/%zu\r\nX-File-Name: ", start, start + len - 1, total);
    buf_str(head, name);
    buf_str(head, S("\r\nX-File-MD5: "));
    buf_str(head, md5);
    buf_str(head, S("\r\nX-Token: "));
    buf_str(head, to->code);
    buf_str(head, S("\r\nConnection: keep-alive\r\n\r\n"));
}

static bool write_until(Cc2Reader *r, Arena *a, Str data, Err *err) {
    int64_t left = r->deadline - mono_ms();
    if (left <= 0) return fail(a, err, NET_TIMEOUT, "timed out");
    return conn_write(r->conn, data.ptr, data.len, left, r->cancel, err);
}

// The status is checked first, then the body, then whether the connection is still there for what follows.
static bool check_reply(Arena *a, const Cc2Reply *reply, size_t start, bool last, Err *err) {
    if (reply->status != 200) {
        const char *why = reply->status == 401   ? " (access code rejected)"
                          : reply->status == 429 ? " (printer busy; not retried, a retried chunk corrupts the file)"
                                                 : "";
        return fail(a, err, DEVICE_REFUSED, "the printer answered the upload at byte %zu with HTTP %d%s", start,
                    reply->status, why);
    }
    int64_t code = 0;
    bool blank = true;
    for (size_t i = 0; i < reply->body.len; i++) {
        char c = reply->body.ptr[i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\f' && c != '\r') blank = false;
    }
    if (!blank) {
        Json v;
        Err parse = {};
        if (!json_parse(a, buf_view(&reply->body), &v, &parse))
            return fail(a, err, DEVICE_OTHER, "the printer's upload reply at byte %zu is not JSON", start);
        cc2_int(json_get(&v, "error_code"), &code);
    }
    if (code != 0)
        return fail(a, err, DEVICE_REFUSED, "the printer refused the upload at byte %zu: error %lld (%s)", start,
                    (long long)code, cc2_error_text(code));
    if (!last && !reply->keep_alive)
        return fail(
            a, err, DEVICE_OTHER,
            "the printer closed the connection after the chunk at byte %zu; an upload needs one connection and is not retried",
            start);
    return true;
}

// Sends one chunk and reads the answer, once.
static bool send_chunk(Cc2Reader *r, Arena *a, const Cc2Http *to, Str head, Str part, size_t start, bool last,
                       Err *err) {
    r->deadline = mono_ms() + to->chunk_ms;
    Err io = {};
    Cc2Reply reply = {};
    bool ok = write_until(r, a, head, &io) && write_until(r, a, part, &io) &&
              cc2_read_reply(r, a, MAX_REPLY_BODY, &reply, &io);
    if (!ok) {
        if (io.kind == NET_TIMEOUT) {
            Str limit = cc2_duration(a, (uint64_t)to->chunk_ms);
            return fail(a, err, DEVICE_UNREACHABLE, "upload failed at byte %zu: no answer within %.*s (not retried)",
                        start, STR_ARG(limit));
        }
        return fail(a, err, DEVICE_UNREACHABLE, "upload failed at byte %zu: %.*s (not retried)", start,
                    STR_ARG(io.msg));
    }
    ok = check_reply(a, &reply, start, last, err);
    buf_free(&reply.body);
    return ok;
}

bool cc2_upload(Arena *a, const Cc2Http *to, Str name, Str data, Cancel *cancel, Err *err) {
    Str md5 = md5_hex(a, data);
    Conn *c = cc2_dial_file_port(a, to, cancel, err);
    if (!c) return false;
    int on = 1;
    setsockopt(conn_fd(c), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);

    Cc2Reader reader = {.conn = c, .cancel = cancel};
    Buf head = {};
    bool ok = true;
    for (size_t start = 0; ok && start < data.len; start += CHUNK_BYTES) {
        size_t len = MIN(CHUNK_BYTES, data.len - start);
        head.len = 0;
        add_request(&head, to, name, md5, start, len, data.len);
        ok = send_chunk(&reader, a, to, buf_view(&head), (Str){data.ptr + start, len}, start, start + len == data.len,
                        err);
    }
    buf_free(&head);
    cc2_reader_free(&reader);
    conn_close(c);
    return ok;
}
