#include "_fake.h"

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

// ---- the fake printer -----------------------------------------------------------------------------------------------

static Str fake_line(Arena *a, Fake *f) {
    for (;;) {
        const char *end = f->pending.len ? memchr(f->pending.ptr, '\n', f->pending.len) : nullptr;
        if (end) {
            size_t len = (size_t)(end - f->pending.ptr);
            Str line = str_dup(a, (Str){f->pending.ptr, len});
            memmove(f->pending.ptr, end + 1, f->pending.len - len - 1);
            f->pending.len -= len + 1;
            return line;
        }
        struct pollfd p = {.fd = f->proc.out, .events = POLLIN};
        if (poll(&p, 1, 10000) <= 0) die("the fake printer does not answer");
        char chunk[4096];
        ssize_t n = read(f->proc.out, chunk, sizeof chunk);
        if (n <= 0) die("the fake printer ended");
        buf_add(&f->pending, chunk, (size_t)n);
    }
}

static Json parsed_line(Arena *a, Fake *f) {
    Json v;
    Err err = {};
    if (!json_parse(a, fake_line(a, f), &v, &err)) die("the fake printer: %.*s", STR_ARG(err.msg));
    return v;
}

void fake_start(Arena *a, Fake *f, const char *flag, const char *value) {
    *f = (Fake){};
    ProcSpec spec = {.in = FD_PIPE, .out = FD_PIPE, .err = FD_INHERIT, .die_with_parent = true};
    list_push(a, &spec.argv, S("python3"));
    list_push(a, &spec.argv, S("-I"));
    list_push(a, &spec.argv, golden(a, "cc2/fake_printer.py"));
    if (flag) list_push(a, &spec.argv, str_from(flag));
    if (value) list_push(a, &spec.argv, str_from(value));
    Err err = {};
    if (!proc_start(a, &spec, &f->proc, &err)) die("cannot start the fake printer: %.*s", STR_ARG(err.msg));
    Json ports = parsed_line(a, f);
    const struct {
        const char *name;
        uint16_t *into;
    } each[] = {{"mqtt", &f->mqtt}, {"http", &f->http}, {"camera", &f->camera}, {"discovery", &f->discovery}};
    for (size_t i = 0; i < COUNT_OF(each); i++) {
        int64_t port = 0;
        if (!json_i64(json_get(&ports, each[i].name), &port)) die("the fake printer gave no %s port", each[i].name);
        *each[i].into = (uint16_t)port;
    }
}

Json fake_command(Arena *a, Fake *f, const Json *command) {
    Str line = str_fmt(a, "%.*s\n", STR_ARG(json_text(a, command)));
    for (size_t done = 0; done < line.len;) {
        ssize_t n = write(f->proc.in, line.ptr + done, line.len - done);
        if (n <= 0) die("cannot write to the fake printer");
        done += (size_t)n;
    }
    return parsed_line(a, f);
}

void fake_apply(Arena *a, Fake *f, const Json *settings) {
    Json command = json_copy(a, settings);
    json_set(a, &command, "cmd", json_lit("set"));
    Json reply = fake_command(a, f, &command);
    if (!json_bool(json_get(&reply, "ok"), false)) die("the fake printer refused a setting");
}

void fake_set_text(Arena *a, Fake *f, const char *settings_json) {
    Json settings = json_const(a, settings_json);
    fake_apply(a, f, &settings);
}

size_t fake_requests(Arena *a, Fake *f, int method) {
    Json ask = json_const(a, "{\"cmd\":\"requests\"}");
    Json reply = fake_command(a, f, &ask);
    const Json *list = json_get(&reply, "requests");
    size_t n = 0;
    for (size_t i = 0; i < json_len(list); i++) {
        int64_t m = 0;
        if (json_i64(json_at(json_at(list, i), 0), &m) && m == method) n++;
    }
    return n;
}

void fake_end(Fake *f) {
    proc_close(&f->proc);
    buf_free(&f->pending);
}

// ---- sockets --------------------------------------------------------------------------------------------------------

static int listen_local(uint16_t *port) {
    Arena *a = arena_new();
    Err err = {};
    int fd = tcp_listen(a, S("127.0.0.1"), 0, &err);
    if (fd < 0) die("cannot listen: %.*s", STR_ARG(err.msg));
    *port = socket_port(fd);
    arena_free(a);
    return fd;
}

static bool send_all(int fd, const void *data, size_t len) {
    const char *p = data;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
            struct pollfd w = {.fd = fd, .events = POLLOUT};
            poll(&w, 1, 100);
            continue;
        }
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

uint16_t closed_port(int *fd) {
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    // Bound but never listening.
    if (s < 0 || bind(s, (const struct sockaddr *)&at, sizeof at) != 0) die("cannot hold a port");
    uint16_t port = socket_port(s);
#ifdef __APPLE__ // it stays silent for a port that is held; only a free one is refused
    close(s);
    s = -1;
#endif
    *fd = s;
    return port;
}

// ---- the recording proxy --------------------------------------------------------------------------------------------

#define MAX_LINKS 128

typedef struct Link {
    struct Proxy *proxy;
    int client, server; // server -1: the proxy answers itself
    Thread *thread;
    Buf sent; // under the proxy's mutex
} Link;

struct Proxy {
    int fd;
    uint16_t port, upstream;
    Thread *acceptor;
    Cancel *stop;
    Mutex mu;
    // under `mu`:
    Link *links[MAX_LINKS];
    size_t count;
    bool refuse, swallow;
    int reject;
    int64_t accepted[MAX_LINKS];
    size_t accepts;
};

// Closes one direction after the other; ends when both are done or the sockets were shut down.
static void pump(void *arg) {
    Link *l = arg;
    Proxy *p = l->proxy;
    const int server = l->server; // fixed for the link's life
    bool client_open = true, server_open = server >= 0;
    char *chunk = xmalloc(65536);
    while (client_open || server_open) {
        struct pollfd fds[3] = {{.fd = client_open ? l->client : -1, .events = POLLIN},
                                {.fd = server_open ? server : -1, .events = POLLIN},
                                {.fd = cancel_fd(p->stop), .events = POLLIN}};
        if (poll(fds, 3, -1) < 0 && errno != EINTR) break;
        if (cancel_fired(p->stop)) break;
        if (fds[0].revents) {
            ssize_t n = recv(l->client, chunk, 65536, 0);
            if (n > 0) {
                lock(&p->mu);
                buf_add(&l->sent, chunk, (size_t)n);
                int reject = p->reject;
                unlock(&p->mu);
                if (server >= 0)
                    send_all(server, chunk, (size_t)n);
                else if (reject) {
                    const uint8_t connack[4] = {0x20, 2, 0, (uint8_t)reject};
                    send_all(l->client, connack, sizeof connack);
                    break;
                }
            } else {
                client_open = false;
                if (server >= 0) shutdown(server, SHUT_WR);
            }
        }
        if (server_open && fds[1].revents) {
            ssize_t n = recv(server, chunk, 65536, 0);
            lock(&p->mu);
            bool swallow = p->swallow;
            unlock(&p->mu);
            if (n > 0) {
                if (!swallow) send_all(l->client, chunk, (size_t)n);
            } else {
                server_open = false;
                shutdown(l->client, SHUT_WR);
            }
        }
    }
    shutdown(l->client, SHUT_RDWR);
    if (server >= 0) shutdown(server, SHUT_RDWR);
    free(chunk);
}

static void accept_loop(void *arg) {
    Proxy *p = arg;
    for (;;) {
        struct pollfd fds[2] = {{.fd = p->fd, .events = POLLIN}, {.fd = cancel_fd(p->stop), .events = POLLIN}};
        if (poll(fds, 2, -1) < 0 && errno != EINTR) return;
        if (cancel_fired(p->stop)) return;
        if (!fds[0].revents) continue;
        int client = accept(p->fd, nullptr, nullptr);
        if (client < 0) continue;
        lock(&p->mu);
        if (p->accepts < MAX_LINKS) p->accepted[p->accepts++] = mono_ms();
        bool refuse = p->refuse || p->count == MAX_LINKS;
        int reject = p->reject;
        unlock(&p->mu);
        if (refuse) {
            close(client);
            continue;
        }
        Link *l = xmalloc(sizeof *l);
        l->proxy = p;
        l->client = client;
        l->server = -1;
        if (!reject) {
            Arena *a = arena_new();
            Err err = {};
            Conn *c = conn_dial(a, S("127.0.0.1"), p->upstream, false, 2000, nullptr, &err);
            if (c) {
                l->server = dup(conn_fd(c));
                conn_close(c);
            }
            arena_free(a);
            if (l->server < 0) {
                close(client);
                free(l);
                continue;
            }
        }
        lock(&p->mu);
        p->links[p->count++] = l;
        l->thread = thread_start("proxy-link", pump, l);
        unlock(&p->mu);
    }
}

Proxy *proxy_new(uint16_t upstream) {
    Proxy *p = xmalloc(sizeof *p);
    p->upstream = upstream;
    p->fd = listen_local(&p->port);
    p->stop = cancel_new();
    mutex_init(&p->mu);
    p->acceptor = thread_start("proxy", accept_loop, p);
    return p;
}

uint16_t proxy_port(const Proxy *p) { return p->port; }

void proxy_free(Proxy *p) {
    cancel_fire(p->stop);
    thread_join(p->acceptor);
    for (size_t i = 0; i < p->count; i++) {
        Link *l = p->links[i];
        shutdown(l->client, SHUT_RDWR);
        if (l->server >= 0) shutdown(l->server, SHUT_RDWR);
        thread_join(l->thread);
        close(l->client);
        if (l->server >= 0) close(l->server);
        buf_free(&l->sent);
        free(l);
    }
    close(p->fd);
    cancel_unref(p->stop);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

void proxy_kill(Proxy *p) {
    lock(&p->mu);
    for (size_t i = 0; i < p->count; i++) {
        shutdown(p->links[i]->client, SHUT_RDWR);
        if (p->links[i]->server >= 0) shutdown(p->links[i]->server, SHUT_RDWR);
    }
    unlock(&p->mu);
}

void proxy_refuse(Proxy *p, bool refuse) {
    lock(&p->mu);
    p->refuse = refuse;
    unlock(&p->mu);
}

void proxy_swallow(Proxy *p, bool swallow) {
    lock(&p->mu);
    p->swallow = swallow;
    unlock(&p->mu);
}

void proxy_reject_login(Proxy *p, int connack_code) {
    lock(&p->mu);
    p->reject = connack_code;
    unlock(&p->mu);
}

size_t proxy_connections(Proxy *p) {
    size_t n = 0;
    lock(&p->mu);
    for (size_t i = 0; i < p->count; i++) n += p->links[i]->sent.len > 0;
    unlock(&p->mu);
    return n;
}

Str proxy_sent(Arena *a, Proxy *p, size_t conn) {
    Str out = S("");
    lock(&p->mu);
    for (size_t i = 0, n = 0; i < p->count; i++) {
        if (!p->links[i]->sent.len) continue;
        if (n++ != conn) continue;
        out = str_dup(a, buf_view(&p->links[i]->sent));
        break;
    }
    unlock(&p->mu);
    return out;
}

size_t proxy_accept_times(Proxy *p, int64_t *ms, size_t max) {
    lock(&p->mu);
    size_t n = MIN(max, p->accepts);
    memcpy(ms, p->accepted, n * sizeof *ms);
    unlock(&p->mu);
    return n;
}

// ---- one-shot servers -----------------------------------------------------------------------------------------------

struct OneShot {
    int fd;
    uint16_t port;
    const Script *script;
    Thread *thread;
    Cancel *stop;
    Mutex mu;
    Buf request; // under `mu`
};

static bool wait_readable(const OneShot *s, int fd) {
    struct pollfd fds[2] = {{.fd = fd, .events = POLLIN}, {.fd = cancel_fd(s->stop), .events = POLLIN}};
    while (poll(fds, 2, -1) < 0)
        if (errno != EINTR) return false;
    return !cancel_fired(s->stop);
}

static void serve_once(void *arg) {
    OneShot *s = arg;
    if (!wait_readable(s, s->fd)) return;
    int client = accept(s->fd, nullptr, nullptr);
    if (client < 0) return;
    char chunk[4096];
    bool complete = false;
    while (!complete && wait_readable(s, client)) {
        ssize_t n = recv(client, chunk, sizeof chunk, 0);
        if (n <= 0) break;
        lock(&s->mu);
        buf_add(&s->request, chunk, (size_t)n);
        ptrdiff_t head = str_find(buf_view(&s->request), S("\r\n\r\n"));
        complete = s->script->body_bytes == ANY_REQUEST ||
                   (head >= 0 && s->request.len - (size_t)head - 4 >= s->script->body_bytes);
        unlock(&s->mu);
    }
    bool sending = true;
    for (size_t i = 0; sending && i < s->script->count; i++) {
        sending = send_all(client, s->script->segments[i].ptr, s->script->segments[i].len);
        // Separate packets, so that the client reads them one at a time.
        if (s->script->count > 1 && s->script->count <= 8) sleep_ms(15);
    }
    if (!s->script->close)
        while (wait_readable(s, client) && recv(client, chunk, sizeof chunk, 0) > 0) {}
    close(client);
}

OneShot *one_shot(const Script *script) {
    OneShot *s = xmalloc(sizeof *s);
    s->script = script;
    s->fd = listen_local(&s->port);
    s->stop = cancel_new();
    mutex_init(&s->mu);
    s->thread = thread_start("one-shot", serve_once, s);
    return s;
}

uint16_t one_shot_port(const OneShot *s) { return s->port; }

Str one_shot_request(Arena *a, OneShot *s) {
    lock(&s->mu);
    Str out = str_dup(a, buf_view(&s->request));
    unlock(&s->mu);
    return out;
}

void one_shot_free(OneShot *s) {
    cancel_fire(s->stop);
    thread_join(s->thread);
    close(s->fd);
    cancel_unref(s->stop);
    buf_free(&s->request);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

// ---- the driver's surroundings --------------------------------------------------------------------------------------

Str secret_file(Arena *a, const char *content) {
    Str path = path_join(a, temp_dir(a, "cc2-test"), S("code"));
    Err err = {};
    if (!file_write(a, path, str_from(content), 0600, &err)) die("%.*s", STR_ARG(err.msg));
    return path;
}

Json make_config(Arena *a, Str code_path, uint16_t mqtt, uint16_t http, uint16_t camera, uint16_t discovery) {
    Json c = json_obj();
    json_set(a, &c, "host", json_lit("127.0.0.1"));
    json_set(a, &c, "serial", json_lit(SERIAL));
    json_set(a, &c, "access_code_file", json_from_str(code_path));
    json_set(a, &c, "mqtt_port", json_from_u64(mqtt));
    json_set(a, &c, "http_port", json_from_u64(http));
    json_set(a, &c, "camera_port", json_from_u64(camera));
    json_set(a, &c, "discovery_port", json_from_u64(discovery));
    json_set(a, &c, "poll_interval_ms", json_from_u64(60000));
    json_set(a, &c, "request_timeout_ms", json_from_u64(1000));
    return c;
}

Json status_value(Arena *a, const DeviceStatus *s) {
    Json v;
    Err err = {};
    if (!json_parse(a, type_to_text(a, &T_DEVICE_STATUS, s), &v, &err)) die("a status that is not JSON");
    // Not json_remove: it moves the last member into the gap, and the order is what is compared.
    Json out = json_obj();
    for (size_t i = 0; i < v.obj.len; i++)
        if (!str_eq(v.obj.fields[i].key, S("ts"))) json_set_str(a, &out, v.obj.fields[i].key, v.obj.fields[i].value);
    return out;
}

bool wait_state(Sub *sub, PrinterState state, int64_t ms) {
    int64_t until = mono_ms() + ms;
    while (mono_ms() < until) {
        Msg *m;
        uint64_t missed;
        SubResult r = sub_recv(sub, until - mono_ms(), &m, &missed);
        if (r == SUB_CLOSED || r == SUB_TIMEOUT) return false;
        if (r != SUB_OK) continue;
        bool hit = ((const DeviceStatus *)msg_data(m))->state == state;
        msg_unref(m);
        if (hit) return true;
    }
    return false;
}
