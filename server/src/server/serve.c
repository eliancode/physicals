// `physical-server run`: bind the listeners, serve until SIGINT or SIGTERM, then shut down gracefully.
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#define COMPONENT "server::serve"

// How long running requests may take to finish. A print start is waited for before this.
enum { HTTP_GRACE_MS = 3000, MAX_LISTENERS = 2 };

// ---- signals --------------------------------------------------------------------------------------------------------

// The handler's way to the main thread. Set before the handler is installed.
static int signal_pipe[2] = {-1, -1};
static volatile sig_atomic_t stopping, interrupts;

static void on_signal(int sig) {
    if (sig == SIGINT && ++interrupts > 1) _exit(128 + sig); // Ctrl-C twice means: now.
    if (stopping++) return; // anything else after the first changes nothing, as in the Rust server
    int saved = errno;
    unsigned char byte = (unsigned char)sig;
    ssize_t written = write(signal_pipe[1], &byte, 1);
    (void)written;
    errno = saved;
}

static bool catch_signals(Arena *a, Err *err) {
    if (pipe2(signal_pipe, O_CLOEXEC) != 0) {
        Str why = os_error(a, errno);
        return fail(a, err, 0, "cannot listen for signals: %.*s", STR_ARG(why));
    }
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGINT);
    sigaddset(&action.sa_mask, SIGTERM);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    sigset_t unblocked;
    sigemptyset(&unblocked);
    sigaddset(&unblocked, SIGINT);
    sigaddset(&unblocked, SIGTERM);
    pthread_sigmask(SIG_UNBLOCK, &unblocked, nullptr);
    return true;
}

static int wait_for_signal(void) {
    unsigned char byte = 0;
    ssize_t n;
    do n = read(signal_pipe[0], &byte, 1);
    while (n < 0 && errno == EINTR);
    return n == 1 ? byte : 0;
}

// ---- listening ------------------------------------------------------------------------------------------------------

static bool every_interface(int fd) {
    struct sockaddr_storage address = {};
    socklen_t len = sizeof address;
    if (getsockname(fd, (struct sockaddr *)&address, &len) != 0) return true;
    if (address.ss_family == AF_INET) return ((struct sockaddr_in *)&address)->sin_addr.s_addr == INADDR_ANY;
    if (address.ss_family != AF_INET6) return true;
    const struct in6_addr *ip = &((struct sockaddr_in6 *)&address)->sin6_addr;
    if (IN6_IS_ADDR_V4MAPPED(ip)) return !ip->s6_addr[12] && !ip->s6_addr[13] && !ip->s6_addr[14] && !ip->s6_addr[15];
    return IN6_IS_ADDR_UNSPECIFIED(ip);
}

// Loopback always; the tailnet address only when asked. Never 0.0.0.0 (the config refuses it too).
static bool listen_all(Arena *a, const Config *c, int fds[static MAX_LISTENERS], size_t *count, Err *err) {
    Str ips[MAX_LISTENERS] = {c->listen_ip};
    size_t wanted = 1;
    if (c->tailscale) {
        Str problem;
        if (!tailscale_ipv4(a, &ips[wanted], &problem))
            return fail(a, err, 0, "tailscale = true: %.*s", STR_ARG(problem));
        wanted++;
    }
    for (size_t i = 0; i < wanted; i++) {
        int fd = tcp_listen(a, ips[i], c->listen_port, err);
        if (fd < 0) return false;
        if (every_interface(fd)) {
            close(fd);
            return fail(a, err, 0, "refusing to listen on every interface (%.*s)", STR_ARG(ips[i]));
        }
        fds[(*count)++] = fd;
        log_info("listening addr=%.*s:%u", STR_ARG(ips[i]), socket_port(fd));
    }
    return true;
}

// ---- running --------------------------------------------------------------------------------------------------------

static bool run(Arena *a, Str config_path, bool demo, Err *err) {
    LoadedConfig loaded;
    if (!config_load(a, config_path, &loaded, err)) return false;
    const Config *c = &loaded.config;
    if (loaded.from_file)
        log_info("config loaded config=%.*s", STR_ARG(loaded.path));
    else
        log_info("no config file; using the defaults (127.0.0.1 only) path=%.*s", STR_ARG(loaded.path));
    Str problem;
    if (!data_dir_writable(a, c->data_dir, &problem)) return fail(a, err, 0, "data directory: %.*s", STR_ARG(problem));

    Router *router = router_new(a);
    Cancel *shutdown = cancel_new();
    App *app = app_start(a, c, demo, router, shutdown, err);
    int fds[MAX_LISTENERS];
    size_t count = 0;
    bool ok = app && listen_all(a, c, fds, &count, err) && catch_signals(a, err);
    if (ok) {
        HttpServer *servers[MAX_LISTENERS] = {};
        for (size_t i = 0; i < count; i++) servers[i] = http_serve(fds[i], router, 0, shutdown);
        int sig = wait_for_signal();
        log_info("%s received, shutting down", sig == SIGINT ? "SIGINT" : "SIGTERM");
        cancel_fire(shutdown); // no new connections; WebSockets, tools and installs end
        app_finish_starts(app);
        int64_t deadline = mono_ms() + HTTP_GRACE_MS;
        for (size_t i = 0; i < count; i++) http_server_join(servers[i], MAX(deadline - mono_ms(), 0));
    } else {
        for (size_t i = 0; i < count; i++) close(fds[i]);
    }
    app_stop(app);
    cancel_unref(shutdown);
    if (ok) log_info("stopped");
    return ok;
}

int serve(Str config_path, bool demo) {
    signal(SIGPIPE, SIG_IGN); // a client that goes away is an error at the write, not the end of the server
    log_init();
    Arena *a = arena_new();
    Err err = {};
    bool ok = run(a, config_path, demo, &err);
    if (!ok) fprintf(stderr, "physical-server: %.*s\n", STR_ARG(err.msg));
    arena_free(a);
    return ok ? 0 : 1;
}
