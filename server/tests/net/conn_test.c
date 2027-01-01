// TCP and TLS connections. TLS is tried against a local OpenSSL server with certificates made here: the client must
// accept one from a root in SSL_CERT_FILE and refuse an unknown issuer, a wrong name, an expired one and old TLS.
#include "_wake.h"
#include "net/internal.h"
#include "test.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct Pair {
    Conn *client, *server;
    int listener;
} Pair;

static Pair pair(Arena *a) {
    Err err = {};
    int listener = tcp_listen(a, S("127.0.0.1"), 0, &err);
    if (listener < 0) die("listen: %.*s", STR_ARG(err.msg));
    Conn *client = conn_dial(a, S("127.0.0.1"), socket_port(listener), false, 5000, nullptr, &err);
    if (!client) die("dial: %.*s", STR_ARG(err.msg));
    return (Pair){client, conn_from_fd(accept(listener, nullptr, nullptr)), listener};
}

static void unpair(Pair p) {
    conn_close(p.client);
    conn_close(p.server);
    close(p.listener);
}

static Str read_some(Arena *a, Conn *c, int64_t timeout_ms, Err *err) {
    char chunk[4096];
    ptrdiff_t n = conn_read(c, chunk, sizeof chunk, timeout_ms, nullptr, err);
    return n < 0 ? STR_NONE : str_dup(a, (Str){chunk, (size_t)n});
}

TEST(sends_both_ways) {
    Arena *a = arena_new();
    Pair p = pair(a);
    Err err = {};
    CHECK(socket_port(p.listener) != 0);
    CHECK(conn_fd(p.client) >= 0);
    CHECK(conn_write(p.client, "ping", 4, 1000, nullptr, &err));
    CHECK_STR(read_some(a, p.server, 1000, &err), S("ping"));
    CHECK(conn_write(p.server, "pong", 4, -1, nullptr, &err));
    CHECK_STR(read_some(a, p.client, -1, &err), S("pong"));
    CHECK(conn_write(p.server, "", 0, 0, nullptr, &err));
    // Bytes given back are read first, in order.
    conn_unread(p.client, "cd", 2);
    conn_unread(p.client, "ab", 2);
    CHECK_INT(conn_wait(p.client, nullptr, 0, 0, nullptr), 1);
    CHECK_STR(read_some(a, p.client, 0, &err), S("abcd"));
    CHECK_INT(conn_wait(p.client, nullptr, 0, 0, nullptr), 0);
    // The end of the stream.
    conn_shutdown(p.server);
    CHECK_STR(read_some(a, p.client, 1000, &err), S(""));
    unpair(p);
    arena_free(a);
}

typedef struct Later {
    Cancel *cancel;
    Conn *conn;
} Later;

static void act_later(void *arg) {
    Later *later = arg;
    sleep_ms(150);
    if (later->cancel) cancel_fire(later->cancel);
    if (later->conn) conn_shutdown(later->conn);
}

TEST(waits_end_in_time) {
    Arena *a = arena_new();
    Pair p = pair(a);
    Err err = {};
    char byte;
    int64_t began = mono_ms();
    CHECK_INT(conn_read(p.client, &byte, 1, 0, nullptr, &err), -1);
    CHECK_INT(err.kind, NET_TIMEOUT);
    CHECK_INT(conn_read(p.client, &byte, 1, 150, nullptr, &err), -1);
    CHECK_INT(err.kind, NET_TIMEOUT);
    CHECK(mono_ms() - began >= 140 && mono_ms() - began < 2000);
    Cancel *cancel = cancel_new();
    Later later = {.cancel = cancel};
    Thread *t = thread_start("later", act_later, &later);
    CHECK_INT(conn_read(p.client, &byte, 1, -1, cancel, &err), -1);
    CHECK_INT(err.kind, NET_CANCELLED);
    thread_join(t);
    CHECK_INT(conn_read(p.client, &byte, 1, -1, cancel, &err), -1);
    CHECK(!conn_write(p.client, "x", 1, -1, cancel, &err));
    CHECK_INT(err.kind, NET_CANCELLED);
    later = (Later){.conn = p.client};
    t = thread_start("later", act_later, &later);
    CHECK_INT(conn_read(p.client, &byte, 1, -1, nullptr, &err), 0);
    thread_join(t);
    cancel_unref(cancel);
    unpair(p);
    arena_free(a);
}

TEST(a_full_or_closed_connection_is_an_error_not_a_signal) {
    Arena *a = arena_new();
    Pair p = pair(a);
    Err err = {};
    size_t n = 64 << 20;
    char *big = arena_alloc(a, n);
    CHECK(!conn_write(p.client, big, n, 200, nullptr, &err)); // nobody reads
    CHECK_INT(err.kind, NET_TIMEOUT);
    conn_close(p.server);
    bool failed = false;
    for (int i = 0; i < 1000 && !failed; i++) failed = !conn_write(p.client, big, 65536, 1000, nullptr, &err);
    CHECK(failed);
    CHECK_INT(err.kind, NET_CLOSED);
    CHECK(err.msg.len > 0);
    conn_close(p.client);
    close(p.listener);
    arena_free(a);
}

TEST(says_why_it_could_not_connect) {
    Arena *a = arena_new();
    Err err = {};
    int fd = tcp_listen(a, S("127.0.0.1"), 0, &err);
    uint16_t port = socket_port(fd);
    CHECK(tcp_listen(a, S("127.0.0.1"), port, &err) < 0);
    CHECK(str_has(err.msg, S("cannot listen on 127.0.0.1")) && str_has(err.msg, S("(os error 98)")));
    close(fd);
    CHECK(!conn_dial(a, S("127.0.0.1"), port, false, 2000, nullptr, &err));
    CHECK_INT(err.kind, NET_REFUSED);
    CHECK(str_has(err.msg, S("Connection refused (os error 111)")));
    CHECK(tcp_listen(a, S("localhost"), 0, &err) < 0);
    CHECK_INT(err.kind, NET_NAME);
    CHECK(!conn_dial(a, S("host.invalid"), 80, false, 5000, nullptr, &err));
    CHECK(err.kind == NET_NAME || err.kind == NET_TIMEOUT);
    CHECK(!conn_dial(a, S(""), 80, false, 1000, nullptr, &err));
    CHECK_INT(err.kind, NET_NAME);
    CHECK(!conn_dial(a, (Str){"127.0.0.1\0x", 11}, 80, false, 1000, nullptr, &err));
    CHECK_INT(err.kind, NET_NAME);
    Cancel *cancel = cancel_new();
    cancel_fire(cancel);
    CHECK(!conn_dial(a, S("127.0.0.1"), port, false, 1000, cancel, &err));
    CHECK_INT(err.kind, NET_CANCELLED);
    cancel_unref(cancel);
    // IPv6, where this machine has it.
    fd = tcp_listen(a, S("::1"), 0, &err);
    if (fd >= 0) {
        Conn *c = conn_dial(a, S("::1"), socket_port(fd), false, 2000, nullptr, &err);
        CHECK(c != nullptr);
        conn_close(c);
        close(fd);
    }
    arena_free(a);
}

// ---- TLS ------------------------------------------------------------------------------------------------------------

typedef enum Mode { ECHO, HTTP, ENDS_WITH_NOTIFY, ENDS_WITHOUT, HANGS_UP } Mode;

typedef struct Tls {
    SSL_CTX *ctx;
    int listener;
    uint16_t port;
    Mode mode;
    Thread *thread;
    atomic_int connections;
    atomic_bool stopping;
} Tls;

static void tls_serve(Tls *t, SSL *ssl) {
    char chunk[8192];
    int n;
    if (t->mode == HANGS_UP) return;
    while ((n = SSL_read(ssl, chunk, sizeof chunk)) > 0) {
        if (t->mode == ECHO) {
            SSL_write(ssl, chunk, n);
            continue;
        }
        const char *reply = t->mode == HTTP ? "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nsecret"
                                            : "HTTP/1.1 200 OK\r\n\r\nto the end";
        SSL_write(ssl, reply, (int)strlen(reply));
        if (t->mode == ENDS_WITH_NOTIFY) SSL_shutdown(ssl);
        if (t->mode != HTTP) return;
    }
}

// OpenSSL's own socket BIO does not know the descriptors of our Windows layer.
static int fd_write(BIO *b, const char *data, int len) {
    return (int)send((int)(intptr_t)BIO_get_data(b), data, (size_t)len, MSG_NOSIGNAL);
}
static int fd_read(BIO *b, char *data, int len) {
    return (int)recv((int)(intptr_t)BIO_get_data(b), data, (size_t)len, 0);
}
static long fd_ctrl(BIO *b, int cmd, long num, void *ptr) { return cmd == BIO_CTRL_FLUSH; }

static void use_fd(SSL *ssl, int fd) {
    static BIO_METHOD *method;
    if (!method) {
        method = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "test");
        BIO_meth_set_write(method, fd_write);
        BIO_meth_set_read(method, fd_read);
        BIO_meth_set_ctrl(method, fd_ctrl);
    }
    BIO *bio = BIO_new(method);
    BIO_set_data(bio, (void *)(intptr_t)fd);
    BIO_set_init(bio, 1);
    SSL_set_bio(ssl, bio, bio);
}

static void tls_run(void *arg) {
    Tls *t = arg;
    int fd;
    while ((fd = accept(t->listener, nullptr, nullptr)) >= 0) {
        if (atomic_load(&t->stopping)) {
            close(fd);
            return;
        }
        atomic_fetch_add(&t->connections, 1);
        struct timeval limit = {.tv_sec = 5};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        SSL *ssl = SSL_new(t->ctx);
        use_fd(ssl, fd);
        if (SSL_accept(ssl) == 1) tls_serve(t, ssl);
        ERR_clear_error();
        SSL_free(ssl);
        close(fd);
    }
}

static Tls *tls_start(Arena *a, const char *dir, const char *name, Mode mode, int max_version) {
    Tls *t = NEW(a, Tls);
    t->mode = mode;
    t->ctx = SSL_CTX_new(TLS_server_method());
    if (max_version) {
        SSL_CTX_set_security_level(t->ctx, 0);
        SSL_CTX_set_min_proto_version(t->ctx, TLS1_VERSION);
        SSL_CTX_set_max_proto_version(t->ctx, max_version);
    }
    Str cert = str_fmt(a, "%s/%s.pem", dir, name), key = str_fmt(a, "%s/%s.key", dir, name);
    if (SSL_CTX_use_certificate_chain_file(t->ctx, cert.ptr) != 1 ||
        SSL_CTX_use_PrivateKey_file(t->ctx, key.ptr, SSL_FILETYPE_PEM) != 1)
        die("cannot load %s", cert.ptr);
    Err err = {};
    t->listener = tcp_listen(a, S("127.0.0.1"), 0, &err);
    if (t->listener < 0) die("listen: %.*s", STR_ARG(err.msg));
    t->port = socket_port(t->listener);
    t->thread = thread_start("tls", tls_run, t);
    return t;
}

static void tls_stop(Tls *t) {
    atomic_store(&t->stopping, true);
    wake_accept(t->port);
    thread_join(t->thread);
    close(t->listener);
    SSL_CTX_free(t->ctx);
}

static bool openssl(Arena *a, const char *dir, const char *const *args) {
    ProcSpec spec = {.cwd = str_from(dir), .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE};
    Str first[] = {
        S("openssl"), S("req"), S("-x509"), S("-newkey"), S("ec"), S("-pkeyopt"), S("ec_paramgen_curve:prime256v1"),
        S("-nodes")};
    for (size_t i = 0; i < COUNT_OF(first); i++) list_push(a, &spec.argv, first[i]);
    for (; *args; args++) list_push(a, &spec.argv, str_from(*args));
    ProcResult result;
    Err err = {};
    if (!proc_run(a, spec, (ProcLimits){.timeout_ms = 30000}, &result, &err) || result.exit_code != 0) {
        CHECK_FAILED("openssl: %.*s%.*s", STR_ARG(err.msg), STR_ARG(result.err));
        return false;
    }
    return true;
}

static bool certificate(Arena *a, const char *dir, const char *name, const char *alt, bool expired) {
    char *key = str_c(a, str_fmt(a, "%s.key", name)), *pem = str_c(a, str_fmt(a, "%s.pem", name));
    char *san = str_c(a, str_fmt(a, "subjectAltName=%s", alt));
    const char *args[24] = {
        "-CA", "root.pem", "-CAkey",          "root.key", "-keyout", key,       "-out",
        pem,   "-subj",    "/CN=test server", "-addext",  san,       "-addext", "basicConstraints=CA:FALSE"};
    size_t n = 14;
    if (expired) {
        args[n++] = "-not_before", args[n++] = "20200101000000Z", args[n++] = "-not_after",
        args[n++] = "20200102000000Z";
    } else {
        args[n++] = "-days", args[n++] = "2";
    }
    return openssl(a, dir, args);
}

static bool dial_tls(Arena *a, const char *host, uint16_t port, Err *err) {
    Conn *c = conn_dial(a, str_from(host), port, true, 5000, nullptr, err);
    if (!c) return false;
    char chunk[16];
    bool ok = conn_write(c, "hello", 5, 2000, nullptr, err) &&
              conn_read(c, chunk, sizeof chunk, 2000, nullptr, err) == 5 && memcmp(chunk, "hello", 5) == 0;
    conn_close(c);
    return ok;
}

TEST(tls_checks_the_certificate) {
    Arena *a = arena_new();
    if (!str_is_some(find_program(a, S("openssl"), env_get("PATH")))) {
        printf("     (no openssl program here)\n");
        arena_free(a);
        return;
    }
    char *dir = str_c(a, temp_dir(a, "physical-tls"));
    REQUIRE(
        openssl(a, dir,
                (const char *[]){"-keyout", "root.key", "-out", "root.pem", "-days", "2", "-subj",
                                 "/CN=physical test root", "-addext", "basicConstraints=critical,CA:TRUE", nullptr}));
    REQUIRE(certificate(a, dir, "good", "DNS:localhost,IP:127.0.0.1", false));
    REQUIRE(certificate(a, dir, "other", "DNS:other.test", false));
    REQUIRE(certificate(a, dir, "named", "DNS:localhost", false));
    REQUIRE(certificate(a, dir, "expired", "DNS:localhost,IP:127.0.0.1", true));
    REQUIRE(openssl(a, dir,
                    (const char *[]){"-keyout", "self.key", "-out", "self.pem", "-days", "2", "-subj", "/CN=localhost",
                                     "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", nullptr}));
    Tls *good = tls_start(a, dir, "good", ECHO, 0);
    Err err = {};

    // Only the system's roots: ours is unknown.
    unsetenv("SSL_CERT_FILE");
    CHECK(!dial_tls(a, "localhost", good->port, &err));
    CHECK_INT(err.kind, NET_TLS);
    CHECK(str_has(err.msg, S("certificate of localhost was refused")));

    setenv("SSL_CERT_FILE", str_fmt(a, "%s/root.pem", dir).ptr, 1);
    CHECK(dial_tls(a, "localhost", good->port, &err));
    CHECK(dial_tls(a, "127.0.0.1", good->port, &err));
    // More than one record, both ways.
    Conn *c = conn_dial(a, S("localhost"), good->port, true, 5000, nullptr, &err);
    REQUIRE(c);
    size_t n = 200000, got = 0;
    char *out = arena_alloc(a, n), *in = arena_alloc(a, n);
    for (size_t i = 0; i < n; i++) out[i] = (char)(i % 253);
    CHECK(conn_write(c, out, n, 10000, nullptr, &err));
    while (got < n) {
        ptrdiff_t r = conn_read(c, in + got, n - got, 10000, nullptr, &err);
        if (r <= 0) break;
        got += (size_t)r;
    }
    CHECK_INT(got, n);
    CHECK(memcmp(in, out, n) == 0);
    CHECK_INT(conn_read(c, in, 1, 50, nullptr, &err), -1);
    CHECK_INT(err.kind, NET_TIMEOUT);
    conn_close(c);
    tls_stop(good);

    static const struct {
        const char *cert, *host, *why;
    } refused[] = {
        {"other", "localhost", "hostname mismatch"},   {"other", "127.0.0.1", "IP address mismatch"},
        {"named", "127.0.0.1", "IP address mismatch"}, {"expired", "localhost", "expired"},
        {"self", "localhost", "self-signed"},
    };
    for (size_t i = 0; i < COUNT_OF(refused); i++) {
        test_context = refused[i].cert;
        Tls *t = tls_start(a, dir, refused[i].cert, ECHO, 0);
        CHECK(!dial_tls(a, refused[i].host, t->port, &err));
        CHECK_INT(err.kind, NET_TLS);
        if (!str_has(err.msg, str_from(refused[i].why))) CHECK_FAILED("message: %.*s", STR_ARG(err.msg));
        tls_stop(t);
    }
    test_context = "TLS 1.1";
    Tls *old = tls_start(a, dir, "good", ECHO, TLS1_1_VERSION);
    CHECK(!dial_tls(a, "localhost", old->port, &err));
    CHECK_INT(err.kind, NET_TLS);
    tls_stop(old);

    test_context = "https";
    Tls *web = tls_start(a, dir, "good", HTTP, 0);
    HttpClient *client = http_client_new();
    HttpReply reply;
    Str url = str_fmt(a, "https://localhost:%u/", web->port);
    for (int i = 0; i < 3; i++) {
        CHECK(http_call(a, client, &(HttpCall){.url = url}, &reply, &err));
        CHECK_STR(reply.body, S("secret"));
    }
    CHECK_INT(atomic_load(&web->connections), 1);
    http_client_free(client);
    tls_stop(web);

    // A body that ends with the connection is whole only when TLS was ended properly.
    for (int cut = 0; cut < 2; cut++) {
        Tls *t = tls_start(a, dir, "good", cut ? ENDS_WITHOUT : ENDS_WITH_NOTIFY, 0);
        HttpClient *h = http_client_new();
        bool ok = http_call(a, h, &(HttpCall){.url = str_fmt(a, "https://127.0.0.1:%u/", t->port)}, &reply, &err);
        CHECK(ok == !cut);
        if (ok) CHECK_STR(reply.body, S("to the end"));
        if (!ok) CHECK_INT(err.kind, NET_CLOSED);
        http_client_free(h);
        tls_stop(t);
    }

    test_context = "writing after the other side left";
    Tls *gone = tls_start(a, dir, "good", HANGS_UP, 0);
    c = conn_dial(a, S("localhost"), gone->port, true, 5000, nullptr, &err);
    REQUIRE(c);
    bool failed = false;
    for (int i = 0; i < 1000 && !failed; i++) {
        failed = !conn_write(c, out, n, 1000, nullptr, &err);
        sleep_ms(1);
    }
    CHECK(failed); // and no SIGPIPE ended this program
    conn_close(c);
    tls_stop(gone);

    test_context = "no TLS on the other side";
    Pair p = pair(a);
    conn_write(p.server, "HTTP/1.1 200 OK\r\n\r\n", 19, 1000, nullptr, &err);
    conn_close(p.server);
    CHECK(!conn_dial(a, S("127.0.0.1"), socket_port(p.listener), true, 300, nullptr, &err));
    CHECK(err.kind == NET_TIMEOUT || err.kind == NET_TLS); // nobody accepts: the handshake waits
    conn_close(p.client);
    close(p.listener);

    unsetenv("SSL_CERT_FILE");
    CHECK(remove_tree(a, str_from(dir), &err));
    arena_free(a);
}

TEST_MAIN
