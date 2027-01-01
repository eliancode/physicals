// TCP and TLS connections, and the buffered reader HTTP is read with. Sockets are non-blocking: every wait is a
// poll() that also watches the Cancel.
#include "net/internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

struct Conn {
    int fd;
    SSL *ssl;      // null: plain TCP
    Mutex tls;     // guards ssl: the reading and the writing thread share it
    bool tls_eof;  // the socket ended under TLS (set by the BIO, with `tls` held)
    bool new_root; // Windows has just learned the root the handshake lacked
    Buf unread;    // given back with conn_unread
    size_t unread_pos;
};

bool net_fail(Err *err, int kind, const char *message) {
    if (err) *err = (Err){kind, str_from(message)};
    return false;
}

static int errno_kind(int e) {
    switch (e) {
    case ECONNREFUSED: return NET_REFUSED;
    case ETIMEDOUT: return NET_TIMEOUT;
    case EHOSTUNREACH:
    case ENETUNREACH:
    case ENETDOWN:
    case EHOSTDOWN:
    case EADDRNOTAVAIL: return NET_UNREACHABLE;
    case ECONNRESET:
    case EPIPE:
    case ECONNABORTED:
    case ENOTCONN: return NET_CLOSED;
    default: return NET_OTHER;
    }
}

// The texts of Rust's std::io::Error, as constants.
static const char *errno_text(int e) {
    switch (e) {
    case ECONNREFUSED: return "Connection refused (os error 111)";
    case ECONNRESET: return "Connection reset by peer (os error 104)";
    case EPIPE: return "Broken pipe (os error 32)";
    case ETIMEDOUT: return "Connection timed out (os error 110)";
    case EHOSTUNREACH: return "No route to host (os error 113)";
    case ENETUNREACH: return "Network is unreachable (os error 101)";
    case ENOTCONN: return "Transport endpoint is not connected (os error 107)";
    case ECONNABORTED: return "Software caused connection abort (os error 103)";
    default: return "the connection failed";
    }
}

static bool errno_fail(Err *err, int e) { return net_fail(err, errno_kind(e), errno_text(e)); }

static int poll_ms(int64_t ms) { return ms < 0 ? -1 : (int)MIN(ms, INT32_MAX); }

// Waits for `events` on fd until the deadline (mono_ms, < 0: none). False with err filled.
static bool wait_fd(int fd, short events, int64_t deadline, Cancel *cancel, Err *err) {
    for (;;) {
        if (cancel_fired(cancel)) return net_fail(err, NET_CANCELLED, "cancelled");
        int64_t left = deadline < 0 ? -1 : MAX(deadline - mono_ms(), 0);
        struct pollfd p[2] = {{.fd = fd, .events = events}, {.fd = cancel_fd(cancel), .events = POLLIN}};
        int n = poll(p, 2, poll_ms(left));
        if (n < 0 && errno != EINTR && errno != EAGAIN) return errno_fail(err, errno);
        if (n > 0 && p[0].revents) return true;
        if (n == 0 && deadline >= 0 && mono_ms() >= deadline) return net_fail(err, NET_TIMEOUT, "timed out");
    }
}

static int64_t deadline_in(int64_t timeout_ms) {
    return timeout_ms < 0 ? -1 : mono_ms() + MIN(timeout_ms, INT64_MAX / 4);
}

static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

Conn *conn_from_fd(int fd) {
    Conn *c = xmalloc(sizeof *c);
    c->fd = fd;
    mutex_init(&c->tls);
    set_nonblocking(fd);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); // fails on other kinds of sockets, which is fine
    return c;
}

int conn_fd(const Conn *c) { return c->fd; }

void conn_shutdown(Conn *c) { shutdown(c->fd, SHUT_RDWR); }

void conn_close(Conn *c) {
    if (!c) return;
    if (c->ssl) {
        ERR_clear_error();
        SSL_shutdown(c->ssl); // sends close_notify once, without waiting for the other side's
        SSL_free(c->ssl);
        ERR_clear_error();
    }
    close(c->fd);
    pthread_mutex_destroy(&c->tls);
    buf_free(&c->unread);
    free(c);
}

void conn_unread(Conn *c, const void *data, size_t len) {
    Buf rest = {};
    buf_add(&rest, data, len);
    buf_add(&rest, c->unread.ptr ? c->unread.ptr + c->unread_pos : "", c->unread.len - c->unread_pos);
    buf_free(&c->unread);
    c->unread = rest;
    c->unread_pos = 0;
}

static bool has_buffered(Conn *c) {
    if (c->unread_pos < c->unread.len) return true;
    if (!c->ssl) return false;
    lock(&c->tls);
    bool pending = SSL_pending(c->ssl) > 0;
    unlock(&c->tls);
    return pending;
}

int conn_wait(Conn *c, const int *also, size_t count, int64_t timeout_ms, Cancel *cancel) {
    struct pollfd few[8], *p = count + 2 <= COUNT_OF(few) ? few : xmalloc((count + 2) * sizeof *p);
    bool buffered = has_buffered(c);
    int64_t deadline = buffered ? 0 : deadline_in(timeout_ms);
    int bits;
    for (;;) {
        int64_t left = deadline < 0 ? -1 : MAX(deadline - mono_ms(), 0);
        p[0] = (struct pollfd){.fd = c->fd, .events = POLLIN};
        p[1] = (struct pollfd){.fd = cancel_fd(cancel), .events = POLLIN};
        for (size_t i = 0; i < count; i++) p[2 + i] = (struct pollfd){.fd = also[i], .events = POLLIN};
        int n = poll(p, (nfds_t)count + 2, poll_ms(left));
        bits = buffered ? 1 : 0;
        if (n > 0 && p[0].revents) bits |= 1;
        for (size_t i = 0; n > 0 && i < count; i++)
            if (p[2 + i].revents) bits |= 2;
        if (bits || cancel_fired(cancel)) break;
        if (n < 0 && errno != EINTR && errno != EAGAIN) {
            bits = 1; // the read reports it
            break;
        }
        if (deadline >= 0 && mono_ms() >= deadline) break;
    }
    if (p != few) free(p);
    return bits;
}

// ---- reading and writing --------------------------------------------------------------------------------------------

// What one non-blocking attempt did. >0 bytes, 0 closed, -1 failed (err), -2 wait for *events.
static ptrdiff_t tls_attempt(Conn *c, void *in, const void *out, size_t len, short *events, Err *err) {
    lock(&c->tls);
    ERR_clear_error();
    int chunk = (int)MIN(len, 1 << 20);
    int n = out ? SSL_write(c->ssl, out, chunk) : SSL_read(c->ssl, in, chunk);
    ptrdiff_t result = n;
    if (n <= 0) {
        int e = SSL_get_error(c->ssl, n), saved = errno;
        result = -1;
        if (e == SSL_ERROR_WANT_READ) {
            *events = POLLIN;
            result = -2;
        } else if (e == SSL_ERROR_WANT_WRITE) {
            *events = POLLOUT;
            result = -2;
        } else if (e == SSL_ERROR_ZERO_RETURN && !out) {
            result = 0;
        } else if (c->tls_eof) {
            // Ended without close_notify: the data may have been cut off, so this is not the end of a stream.
            net_fail(err, NET_CLOSED, "the connection closed without ending TLS");
        } else if (e == SSL_ERROR_SYSCALL && saved) {
            errno_fail(err, saved);
        } else {
            net_fail(err, NET_TLS, "TLS failed");
        }
        ERR_clear_error();
    }
    unlock(&c->tls);
    return result;
}

static ptrdiff_t plain_attempt(Conn *c, void *in, const void *out, size_t len, short *events, Err *err) {
    ssize_t n = out ? send(c->fd, out, len, MSG_NOSIGNAL) : recv(c->fd, in, len, 0);
    if (n >= 0) return n;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        *events = out ? POLLOUT : POLLIN;
        return -2;
    }
    errno_fail(err, errno);
    return -1;
}

static ptrdiff_t attempt(Conn *c, void *in, const void *out, size_t len, short *events, Err *err) {
    return c->ssl ? tls_attempt(c, in, out, len, events, err) : plain_attempt(c, in, out, len, events, err);
}

ptrdiff_t conn_read(Conn *c, void *buf, size_t len, int64_t timeout_ms, Cancel *cancel, Err *err) {
    if (cancel_fired(cancel)) {
        net_fail(err, NET_CANCELLED, "cancelled");
        return -1;
    }
    if (!len) return 0;
    if (c->unread_pos < c->unread.len) {
        size_t n = MIN(len, c->unread.len - c->unread_pos);
        memcpy(buf, c->unread.ptr + c->unread_pos, n);
        c->unread_pos += n;
        if (c->unread_pos == c->unread.len) {
            buf_free(&c->unread);
            c->unread_pos = 0;
        }
        return (ptrdiff_t)n;
    }
    int64_t deadline = deadline_in(timeout_ms);
    for (;;) {
        short events = POLLIN;
        ptrdiff_t n = attempt(c, buf, nullptr, len, &events, err);
        if (n != -2) return n;
        if (!wait_fd(c->fd, events, deadline, cancel, err)) return -1;
    }
}

bool conn_write(Conn *c, const void *data, size_t len, int64_t timeout_ms, Cancel *cancel, Err *err) {
    if (cancel_fired(cancel)) return net_fail(err, NET_CANCELLED, "cancelled");
    int64_t deadline = deadline_in(timeout_ms);
    const char *p = data;
    while (len) {
        short events = POLLOUT;
        ptrdiff_t n = attempt(c, nullptr, p, len, &events, err);
        if (n == -1) return false;
        if (n == -2) {
            if (!wait_fd(c->fd, events, deadline, cancel, err)) return false;
            continue;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

// ---- TLS ------------------------------------------------------------------------------------------------------------

// OpenSSL's socket BIO writes with write(), which raises SIGPIPE; this one sends with MSG_NOSIGNAL.
static int bio_write(BIO *b, const char *data, int len) {
    Conn *c = BIO_get_data(b);
    BIO_clear_retry_flags(b);
    ssize_t n = send(c->fd, data, (size_t)len, MSG_NOSIGNAL);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) BIO_set_retry_write(b);
    return (int)n;
}

static int bio_read(BIO *b, char *data, int len) {
    Conn *c = BIO_get_data(b);
    BIO_clear_retry_flags(b);
    ssize_t n = recv(c->fd, data, (size_t)len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) BIO_set_retry_read(b);
    if (n == 0) c->tls_eof = true;
    return (int)n;
}

static long bio_ctrl(BIO *b, int cmd, long num, void *ptr) {
    if (cmd == BIO_CTRL_EOF) return ((Conn *)BIO_get_data(b))->tls_eof;
    return cmd == BIO_CTRL_FLUSH ? 1 : 0;
}

static BIO_METHOD *bio_method;
static pthread_once_t bio_once = PTHREAD_ONCE_INIT;

static void bio_method_new(void) {
    bio_method = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "socket, no SIGPIPE");
    if (!bio_method) die("OpenSSL: no memory for a BIO method");
    BIO_meth_set_write(bio_method, bio_write);
    BIO_meth_set_read(bio_method, bio_read);
    BIO_meth_set_ctrl(bio_method, bio_ctrl);
}

static bool is_ip(const char *host) {
    unsigned char addr[16];
    return inet_pton(AF_INET, host, addr) == 1 || inet_pton(AF_INET6, host, addr) == 1;
}

// Besides OpenSSL's own list (SSL_CERT_FILE, or what its package brings), the system's.
static void add_system_roots(SSL_CTX *ctx) {
#ifdef _WIN32
    SSL_CTX_load_verify_store(ctx, "org.openssl.winstore://");
#elifdef __APPLE__
    SSL_CTX_load_verify_locations(ctx, "/etc/ssl/cert.pem", nullptr);
#endif
    ERR_clear_error(); // without them the certificate is refused, which says enough
}

#ifdef _WIN32
bool px_fetch_root(const unsigned char *const *certs, const int *sizes, int count); // src/win/roots.c

// Called while a certificate is checked. It never changes the outcome: a root Windows did not have yet is fetched, and
// conn_dial starts over.
static int on_verify(int ok, X509_STORE_CTX *check) {
    int e = X509_STORE_CTX_get_error(check);
    bool no_root = e == X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY || e == X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT ||
                   e == X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN || e == X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE;
    if (ok || !no_root) return ok;
    enum { MAX_SENT = 8 };
    const STACK_OF(X509) *sent = X509_STORE_CTX_get0_untrusted(check);
    unsigned char *certs[MAX_SENT + 1] = {};
    int sizes[MAX_SENT + 1], count = 0;
    for (int i = -1; i < MIN(sk_X509_num(sent), MAX_SENT); i++) {
        sizes[count] = i2d_X509(i < 0 ? X509_STORE_CTX_get0_cert(check) : sk_X509_value(sent, i), &certs[count]);
        if (sizes[count] > 0) count++;
    }
    SSL *ssl = X509_STORE_CTX_get_ex_data(check, SSL_get_ex_data_X509_STORE_CTX_idx());
    Conn *c = SSL_get_app_data(ssl);
    c->new_root = px_fetch_root((const unsigned char *const *)certs, sizes, count);
    for (int i = 0; i < count; i++) OPENSSL_free(certs[i]);
    return ok;
}
#else
static constexpr SSL_verify_cb on_verify = nullptr;
#endif

// The handshake. The server's certificate is checked against the system's roots and its name against `host`.
static bool tls_start(Arena *a, Conn *c, const char *host, int64_t deadline, Cancel *cancel, Err *err) {
    pthread_once(&bio_once, bio_method_new);
    ERR_clear_error();
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx || !SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) || !SSL_CTX_set_default_verify_paths(ctx)) {
        SSL_CTX_free(ctx);
        return fail(a, err, NET_TLS, "cannot set TLS up");
    }
    add_system_roots(ctx);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, on_verify);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    c->ssl = SSL_new(ctx);
    SSL_CTX_free(ctx); // the SSL keeps it
    BIO *bio = c->ssl ? BIO_new(bio_method) : nullptr;
    if (!bio) return fail(a, err, NET_TLS, "cannot set TLS up");
    SSL_set_app_data(c->ssl, c);
    BIO_set_data(bio, c);
    BIO_set_init(bio, 1);
    SSL_set_bio(c->ssl, bio, bio);
    bool named;
    if (is_ip(host)) {
        named = X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(c->ssl), host);
    } else {
        SSL_set_hostflags(c->ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
#if OPENSSL_VERSION_NUMBER >= 0x40000000L
        named = SSL_set1_dnsname(c->ssl, host);
#else
        named = SSL_set1_host(c->ssl, host);
#endif
        named = named && SSL_set_tlsext_host_name(c->ssl, host);
    }
    if (!named) return fail(a, err, NET_TLS, "`%s` is not a host name TLS can check", host);
    for (;;) {
        ERR_clear_error();
        int n = SSL_connect(c->ssl);
        if (n == 1) return true;
        int e = SSL_get_error(c->ssl, n);
        short events = e == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN;
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            Err wait = {};
            if (wait_fd(c->fd, events, deadline, cancel, &wait)) continue;
            return fail(a, err, wait.kind, "TLS handshake with %s: %.*s", host, STR_ARG(wait.msg));
        }
        long verify = SSL_get_verify_result(c->ssl);
        unsigned long code = ERR_peek_last_error();
        ERR_clear_error();
        if (verify != X509_V_OK)
            return fail(a, err, NET_TLS, "the certificate of %s was refused: %s", host,
                        X509_verify_cert_error_string(verify));
        const char *reason = code ? ERR_reason_error_string(code) : nullptr;
        return fail(a, err, NET_TLS, "TLS handshake with %s failed: %s", host,
                    reason ? reason : "the connection closed");
    }
}

// ---- connecting -----------------------------------------------------------------------------------------------------

// getaddrinfo cannot be interrupted, so names are resolved by a thread that is left behind when the caller gives up.
typedef struct Lookup {
    atomic_int refs;
    int done[2]; // a pipe: a byte when the answer is there
    char host[256], port[8];
    int code;
    struct addrinfo *list;
} Lookup;

static void lookup_unref(Lookup *l) {
    if (atomic_fetch_sub(&l->refs, 1) != 1) return;
    if (l->list) freeaddrinfo(l->list);
    close(l->done[0]);
    close(l->done[1]);
    free(l);
}

static void lookup_run(void *arg) {
    Lookup *l = arg;
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_ADDRCONFIG};
    l->code = getaddrinfo(l->host, l->port, &hints, &l->list);
    ssize_t n = write(l->done[1], "", 1);
    (void)n; // one byte into an empty pipe; the caller would only time out
    lookup_unref(l);
}

// The addresses of host. The caller unrefs *keep when done with them.
static struct addrinfo *resolve(Arena *a, const char *host, uint16_t port, int64_t deadline, Cancel *cancel,
                                Lookup **keep, Err *err) {
    Lookup *l = xmalloc(sizeof *l);
    atomic_init(&l->refs, 1);
    if (strlen(host) >= sizeof l->host || pipe2(l->done, O_CLOEXEC) != 0) {
        free(l);
        fail(a, err, NET_NAME, "cannot look up `%s`", host);
        return nullptr;
    }
    memcpy(l->host, host, strlen(host) + 1);
    snprintf(l->port, sizeof l->port, "%u", port);
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV};
    l->code = getaddrinfo(l->host, l->port, &hints, &l->list);
    if (l->code != 0) {
        atomic_fetch_add(&l->refs, 1);
        thread_detach(thread_start("resolve", lookup_run, l));
        Err wait = {};
        if (!wait_fd(l->done[0], POLLIN, deadline, cancel, &wait)) {
            fail(a, err, wait.kind, "looking up `%s`: %.*s", host, STR_ARG(wait.msg));
            lookup_unref(l);
            return nullptr;
        }
        char byte;
        if (read(l->done[0], &byte, 1) != 1 || l->code != 0) {
            fail(a, err, NET_NAME, "cannot look up `%s`: %s", host, gai_strerror(l->code));
            lookup_unref(l);
            return nullptr;
        }
    }
    *keep = l;
    return l->list;
}

static int connect_one(const struct addrinfo *ai, int64_t deadline, Cancel *cancel, Err *err) {
    int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, ai->ai_protocol);
    if (fd < 0) {
        errno_fail(err, errno);
        return -1;
    }
    int e = connect(fd, ai->ai_addr, ai->ai_addrlen) == 0 ? 0 : errno;
    if (e == EINPROGRESS || e == EINTR) {
        if (!wait_fd(fd, POLLOUT, deadline, cancel, err)) {
            close(fd);
            return -1;
        }
        socklen_t len = sizeof e;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &len) != 0) e = errno;
    }
    if (e) {
        errno_fail(err, e);
        close(fd);
        return -1;
    }
    return fd;
}

static Conn *dial(Arena *a, Str host, uint16_t port, bool tls, int64_t deadline, Cancel *cancel, bool *new_root,
                  Err *err) {
    char *name = str_c(a, host);
    if (!host.len || strlen(name) != host.len) {
        fail(a, err, NET_NAME, "`%s` is not a host name", name);
        return nullptr;
    }
    if (cancel_fired(cancel)) {
        fail(a, err, NET_CANCELLED, "cancelled");
        return nullptr;
    }
    Lookup *lookup = nullptr;
    struct addrinfo *list = resolve(a, name, port, deadline, cancel, &lookup, err);
    if (!list) return nullptr;
    int fd = -1;
    Err last = {NET_UNREACHABLE, S("no address")};
    for (const struct addrinfo *ai = list; ai && fd < 0; ai = ai->ai_next) {
        fd = connect_one(ai, deadline, cancel, &last);
        if (fd < 0 && (last.kind == NET_CANCELLED || (deadline >= 0 && mono_ms() >= deadline))) break;
    }
    lookup_unref(lookup);
    if (fd < 0) {
        fail(a, err, last.kind, "cannot connect to %s:%u: %.*s", name, port, STR_ARG(last.msg));
        return nullptr;
    }
    Conn *c = conn_from_fd(fd);
    if (tls && !tls_start(a, c, name, deadline, cancel, err)) {
        *new_root = c->new_root;
        conn_close(c);
        return nullptr;
    }
    return c;
}

Conn *conn_dial(Arena *a, Str host, uint16_t port, bool tls, int64_t timeout_ms, Cancel *cancel, Err *err) {
    int64_t deadline = deadline_in(timeout_ms);
    bool new_root = false;
    Conn *c = dial(a, host, port, tls, deadline, cancel, &new_root, err);
    return c || !new_root ? c : dial(a, host, port, tls, deadline, cancel, &new_root, err);
}

// ---- listening ------------------------------------------------------------------------------------------------------

int tcp_listen(Arena *a, Str ip, uint16_t port, Err *err) {
    char *text = str_c(a, ip);
    char service[8];
    snprintf(service, sizeof service, "%u", port);
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV | AI_PASSIVE};
    struct addrinfo *list = nullptr;
    if (!ip.len || strlen(text) != ip.len || getaddrinfo(text, service, &hints, &list) != 0) {
        fail(a, err, NET_NAME, "`%s` is not an IP address", text);
        return -1;
    }
    int one = 1;
    int fd = socket(list->ai_family, list->ai_socktype | SOCK_CLOEXEC, list->ai_protocol);
    bool ok = fd >= 0 && setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0 &&
              bind(fd, list->ai_addr, list->ai_addrlen) == 0 && listen(fd, 128) == 0;
    int e = errno;
    freeaddrinfo(list);
    if (!ok) {
        if (fd >= 0) close(fd);
        Str why = os_error(a, e);
        fail(a, err, errno_kind(e), "cannot listen on %s:%u: %.*s", text, port, STR_ARG(why));
        return -1;
    }
    return fd;
}

uint16_t socket_port(int fd) {
    struct sockaddr_storage addr = {};
    socklen_t len = sizeof addr;
    if (getsockname(fd, (struct sockaddr *)&addr, &len) != 0) return 0;
    if (addr.ss_family == AF_INET6) return ntohs(((struct sockaddr_in6 *)&addr)->sin6_port);
    return addr.ss_family == AF_INET ? ntohs(((struct sockaddr_in *)&addr)->sin_port) : 0;
}

// ---- the reader -----------------------------------------------------------------------------------------------------

void reader_free(Reader *r) { buf_free(&r->buf); }

int64_t reader_wait_ms(const Reader *r) {
    int64_t wait = r->idle_ms > 0 ? r->idle_ms : -1;
    if (r->deadline < 0) return wait;
    int64_t left = MAX(r->deadline - mono_ms(), 0);
    return wait < 0 ? left : MIN(wait, left);
}

ptrdiff_t reader_fill(Reader *r, Err *err) {
    if (r->pos) {
        memmove(r->buf.ptr, r->buf.ptr + r->pos, r->buf.len - r->pos);
        r->buf.len -= r->pos;
        r->pos = 0;
    }
    // A stream that never stops never waits, so the deadline is checked here too.
    if (r->deadline >= 0 && mono_ms() > r->deadline) {
        net_fail(err, NET_TIMEOUT, "timed out");
        return -1;
    }
    char chunk[16384];
    ptrdiff_t n = conn_read(r->conn, chunk, sizeof chunk, reader_wait_ms(r), r->cancel, err);
    if (n > 0) {
        buf_add(&r->buf, chunk, (size_t)n);
        r->got_bytes = true;
    }
    return n;
}

ptrdiff_t reader_some(Reader *r, size_t max, Str *data, Err *err) {
    if (r->pos >= r->buf.len) {
        ptrdiff_t n = reader_fill(r, err);
        if (n <= 0) return n;
    }
    size_t n = MIN(max, r->buf.len - r->pos);
    *data = (Str){r->buf.ptr + r->pos, n};
    r->pos += n;
    return (ptrdiff_t)n;
}

bool reader_line(Reader *r, size_t max, bool crlf, Str *line, Err *err) {
    size_t scanned = 0;
    for (;;) {
        Str have = reader_buffered(r);
        const char *lf = have.len > scanned ? memchr(have.ptr + scanned, '\n', have.len - scanned) : nullptr;
        if (lf) {
            size_t len = (size_t)(lf - have.ptr);
            if (len > max + 1) return net_fail(err, NET_TOO_BIG, "a line of the message is too long");
            reader_consume(r, len + 1);
            bool cr = len && have.ptr[len - 1] == '\r';
            if (crlf && !cr) return net_fail(err, NET_PROTOCOL, "a line does not end with CR LF");
            *line = (Str){have.ptr, len - cr};
            return true;
        }
        if (have.len > max + 1) return net_fail(err, NET_TOO_BIG, "a line of the message is too long");
        scanned = have.len;
        ptrdiff_t n = reader_fill(r, err);
        if (n < 0) return false;
        if (n == 0) return net_fail(err, NET_CLOSED, "the connection closed in the middle of a message");
    }
}

static bool chunk_size(Str line, uint64_t *size) {
    uint64_t v = 0;
    size_t i = 0;
    for (; i < line.len; i++) {
        int d = http_hex_digit(line.ptr[i]);
        if (d < 0) break;
        if (v >> 59) return false; // larger than anything we take
        v = v * 16 + (uint64_t)d;
    }
    if (!i) return false;
    while (i < line.len && (line.ptr[i] == ' ' || line.ptr[i] == '\t')) i++;
    if (i < line.len && line.ptr[i] != ';') return false;
    for (; i < line.len; i++)
        if (((unsigned char)line.ptr[i] < 0x20 && line.ptr[i] != '\t') || line.ptr[i] == 0x7f) return false;
    *size = v;
    return true;
}

bool reader_chunked(Reader *r, BodySink sink, void *ctx, bool *stopped, Err *err) {
    enum { MAX_SIZE_LINE = 4096, MAX_EXTENSIONS = 16384, MAX_TRAILERS = 16384 };
    *stopped = false;
    size_t extensions = 0;
    for (;;) {
        Str line;
        uint64_t left;
        if (!reader_line(r, MAX_SIZE_LINE, true, &line, err)) return false;
        if (!chunk_size(line, &left)) return net_fail(err, NET_PROTOCOL, "bad chunk size");
        // Extensions are ignored, so a flood of them must not pass for a body.
        if (str_find_char(line, ';') >= 0) extensions += line.len;
        if (extensions > MAX_EXTENSIONS) return net_fail(err, NET_TOO_BIG, "too many chunk extensions");
        if (!left) break;
        while (left) {
            Str data;
            ptrdiff_t n = reader_some(r, (size_t)MIN(left, SIZE_MAX), &data, err);
            if (n < 0) return false;
            if (n == 0) return net_fail(err, NET_CLOSED, "the connection closed in the middle of a body");
            left -= (uint64_t)n;
            if (!sink(ctx, data)) {
                *stopped = true;
                return false;
            }
        }
        if (!reader_line(r, 0, true, &line, err)) return false;
        if (line.len) return net_fail(err, NET_PROTOCOL, "a chunk is longer than its size");
    }
    size_t trailers = 0;
    for (;;) {
        Str line;
        if (!reader_line(r, MAX_SIZE_LINE, true, &line, err)) return false;
        if (!line.len) return true;
        trailers += line.len + 2;
        if (trailers > MAX_TRAILERS) return net_fail(err, NET_TOO_BIG, "too many trailers");
    }
}
