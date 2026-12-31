// Processes: what is the same on every system. Starting and ending them is in proc_posix.c and proc_win.c.
#include "base/proc_parts.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEFAULT_OUTPUT ((size_t)16 * 1024 * 1024)
#define PIPE_GRACE_MS 1000 // for what a grandchild still holds open after the program ended

// ---- starting -------------------------------------------------------------------------------------------------------

static bool has_nul(Str s) { return s.len && memchr(s.ptr, '\0', s.len); }

bool proc_check(Arena *a, const ProcSpec *spec, Err *err) {
    if (spec->argv.len == 0) return fail(a, err, EINVAL, "cannot start a program: no name was given");
    bool nul = has_nul(spec->cwd);
    list_for(Str, arg, &spec->argv) if (has_nul(*arg)) nul = true;
    if (spec->env) list_for(StrPair, pair, spec->env) if (has_nul(pair->key) || has_nul(pair->value)) nul = true;
    Str name = spec->argv.items[0];
    return !nul || fail(a, err, EINVAL, "cannot start `%.*s`: an argument contains a NUL byte", STR_ARG(name));
}

bool proc_not_started(Arena *a, const ProcSpec *spec, int errnum, bool in_cwd, Err *err) {
    Str name = spec->argv.items[0], os = os_error(a, errnum);
    if (in_cwd)
        return fail(a, err, errnum, "cannot start `%.*s` in `%.*s`: %.*s", STR_ARG(name), STR_ARG(spec->cwd),
                    STR_ARG(os));
    return fail(a, err, errnum, "cannot start `%.*s`: %.*s", STR_ARG(name), STR_ARG(os));
}

const char *signal_name(int sig) {
    static const struct {
        int sig;
        const char *name;
    } names[] = {{SIGHUP, "HUP"},   {SIGINT, "INT"},   {SIGILL, "ILL"},   {SIGTRAP, "TRAP"}, {SIGABRT, "ABRT"},
                 {SIGBUS, "BUS"},   {SIGFPE, "FPE"},   {SIGKILL, "KILL"}, {SIGSEGV, "SEGV"}, {SIGPIPE, "PIPE"},
                 {SIGTERM, "TERM"}, {SIGXCPU, "XCPU"}, {SIGXFSZ, "XFSZ"}, {SIGSYS, "SYS"},
#ifndef _WIN32
                 {SIGQUIT, "QUIT"}, {SIGUSR1, "USR1"}, {SIGUSR2, "USR2"}, {SIGALRM, "ALRM"}
#endif
    };
    for (size_t i = 0; i < COUNT_OF(names); i++)
        if (names[i].sig == sig) return names[i].name;
    return nullptr;
}

// ---- waiting and stopping -------------------------------------------------------------------------------------------

bool proc_wait(Proc *p, int64_t timeout_ms, Cancel *cancel) {
    if (p->reaped) return true;
    if (proc_reap(p, false)) return true;
    int end_fd = proc_end_fd(p);
    int64_t end = timeout_ms < 0 ? -1 : mono_ms() + MIN(timeout_ms, INT64_MAX / 2);
    bool ended = false;
    while (!(ended = proc_reap(p, false)) && !cancel_fired(cancel)) {
        int64_t left = end < 0 ? INT32_MAX : end - mono_ms();
        if (left <= 0) break;
        // Without one (no descriptors left) look again every few milliseconds.
        if (end_fd < 0) left = MIN(left, 10);
        struct pollfd fds[2] = {{.fd = end_fd, .events = POLLIN}, {.fd = cancel_fd(cancel), .events = POLLIN}};
        poll(fds, 2, (int)MIN(left, INT32_MAX));
    }
    if (end_fd >= 0) close(end_fd);
    return ended;
}

static void close_fd(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

void proc_close(Proc *p) {
    close_fd(&p->in);
    close_fd(&p->out);
    close_fd(&p->err);
    if (p->pid > 0 && !p->reaped) {
        proc_signal(p, SIGKILL);
        proc_reap(p, true);
    }
    proc_release(p);
}

// ---- running to the end ---------------------------------------------------------------------------------------------

typedef struct Capture {
    Buf buf;
    size_t max;
    bool keep_tail, cut;
} Capture;

static void capture_add(Capture *c, const char *data, size_t len) {
    if (!c->keep_tail) {
        size_t take = MIN(len, c->max - c->buf.len);
        if (take < len) c->cut = true;
        if (take) buf_add(&c->buf, data, take);
        return;
    }
    buf_add(&c->buf, data, len);
    // Trimmed only when twice the limit has gathered, so that each byte moves once.
    if (c->buf.len / 2 >= c->max) {
        memmove(c->buf.ptr, c->buf.ptr + c->buf.len - c->max, c->max);
        c->buf.len = c->max;
        c->cut = true;
    }
}

static Str capture_take(Capture *c, Arena *a) {
    size_t from = c->buf.len > c->max ? c->buf.len - c->max : 0;
    if (from) c->cut = true;
    size_t len = c->buf.len - from;
    char *copy = arena_alloc(a, len + 1);
    if (len) memcpy(copy, c->buf.ptr + from, len);
    buf_free(&c->buf);
    return (Str){copy, len};
}

// Reads what is there, a bounded amount so that the timeout is still looked at while a program prints without end.
static void drain(int *fd, Capture *c) {
    char chunk[65536];
    for (int i = 0; i < 16; i++) {
        ssize_t n = read(*fd, chunk, sizeof chunk);
        if (n > 0) {
            capture_add(c, chunk, (size_t)n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            if (n == 0 || errno != EAGAIN) close_fd(fd);
            return;
        }
    }
}

bool proc_run(Arena *a, ProcSpec spec, ProcLimits limits, ProcResult *out, Err *err) {
    *out = (ProcResult){.exit_code = -1};
    spec.in = limits.input.len ? FD_PIPE : (spec.in == FD_PIPE ? FD_NULL : spec.in);
    Proc p;
    if (!proc_start(a, &spec, &p, err)) return false;

    if (p.in >= 0) fcntl(p.in, F_SETFL, O_NONBLOCK);
    if (p.out >= 0) fcntl(p.out, F_SETFL, O_NONBLOCK);
    if (p.err >= 0) fcntl(p.err, F_SETFL, O_NONBLOCK);
    Capture captured_out = {.max = limits.max_out ? limits.max_out : DEFAULT_OUTPUT, .keep_tail = limits.keep_tail};
    Capture captured_err = {.max = limits.max_err ? limits.max_err : DEFAULT_OUTPUT, .keep_tail = limits.keep_tail};

    int end_fd = proc_end_fd(&p);
    int64_t deadline = limits.timeout_ms > 0 ? mono_ms() + MIN(limits.timeout_ms, INT64_MAX / 2) : -1;
    int64_t pipes_end = -1; // set once the program has ended
    size_t written = 0;
    bool killed = false;
    for (;;) {
        if (!p.reaped && proc_reap(&p, false)) {
            pipes_end = mono_ms() + PIPE_GRACE_MS;
            close_fd(&p.in);
        }
        if (p.reaped && (p.out < 0 && p.err < 0)) break;
        int64_t now = mono_ms();
        if (p.reaped && now >= pipes_end) break;
        if (!killed && !p.reaped) {
            out->cancelled = cancel_fired(limits.cancel);
            out->timed_out = !out->cancelled && deadline >= 0 && now >= deadline;
            if (out->cancelled || out->timed_out) {
                killed = true;
                proc_signal(&p, SIGKILL);
                close_fd(&p.in);
            }
        }

        int64_t wait = -1;
        if (p.reaped)
            wait = pipes_end - now;
        else if (!killed && deadline >= 0)
            wait = deadline - now;
        if (!p.reaped && end_fd < 0) wait = wait < 0 ? 10 : MIN(wait, 10);
        struct pollfd fds[5] = {
            {.fd = p.out, .events = POLLIN},
            {.fd = p.err, .events = POLLIN},
            {.fd = p.in, .events = POLLOUT},
            {.fd = p.reaped ? -1 : end_fd, .events = POLLIN},
            {.fd = killed || p.reaped ? -1 : cancel_fd(limits.cancel), .events = POLLIN},
        };
        if (poll(fds, 5, wait < 0 ? -1 : (int)MIN(wait, INT32_MAX)) <= 0) continue;
        if (fds[0].revents) drain(&p.out, &captured_out);
        if (fds[1].revents) drain(&p.err, &captured_err);
        if (p.in >= 0 && fds[2].revents) {
            ssize_t n = write_pipe(p.in, limits.input.ptr + written, limits.input.len - written);
            if (n > 0) written += (size_t)n;
            // All written, or the program does not want any more.
            if (written == limits.input.len || (n < 0 && errno != EAGAIN && errno != EINTR)) close_fd(&p.in);
        }
    }
    if (end_fd >= 0) close(end_fd);

    if (WIFEXITED(p.status))
        out->exit_code = WEXITSTATUS(p.status);
    else if (WIFSIGNALED(p.status))
        out->signal = WTERMSIG(p.status);
    out->out = capture_take(&captured_out, a);
    out->err = capture_take(&captured_err, a);
    out->out_cut = captured_out.cut;
    out->err_cut = captured_err.cut;
    proc_close(&p);
    return true;
}
