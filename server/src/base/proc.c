// Processes. Children are started with fork and execve; between the two only async-signal-safe calls are made.
#include "base/os.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_OUTPUT ((size_t)16 * 1024 * 1024)
#define PIPE_GRACE_MS 1000 // for what a grandchild still holds open after the program ended

extern char **environ;

// ---- starting -------------------------------------------------------------------------------------------------------

// Everything the child needs, made before the fork.
typedef struct Launch {
    char **argv, **envp;
    char **programs; // the files to try, in order; ends with null
    const char *cwd; // or null
    int fds[3];      // what becomes 0, 1 and 2; -1 leaves ours
    int report;      // the child writes a Report here when it cannot start the program
    bool own_group, die_with_parent;
    pid_t parent;
    pid_t pid;      // out
    int fork_errno; // out
} Launch;

typedef struct Report {
    int errnum;
    bool in_cwd;
} Report;

[[noreturn]] static void child_fail(int fd, int errnum, bool in_cwd) {
    Report r = {.errnum = errnum, .in_cwd = in_cwd};
    while (write(fd, &r, sizeof r) < 0 && errno == EINTR) {}
    _exit(127);
}

// Runs in the child of a process with threads: no allocation, no locks.
[[noreturn]] static void child_run(const Launch *l) {
    struct sigaction standard = {};
    standard.sa_handler = SIG_DFL;
    for (int sig = 1; sig < NSIG; sig++) sigaction(sig, &standard, nullptr); // fails for SIGKILL and the like
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);

    if (l->die_with_parent) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != l->parent) _exit(127); // it died before the request was in place
    }
    if (l->own_group) setpgid(0, 0);
    // Every descriptor here is above 2, so these cannot overwrite one another.
    for (int i = 0; i < 3; i++)
        if (l->fds[i] >= 0 && dup2(l->fds[i], i) < 0) child_fail(l->report, errno, false);
    if (l->cwd && chdir(l->cwd) != 0) child_fail(l->report, errno, true);

    int errnum = ENOENT;
    bool denied = false;
    for (char **program = l->programs; *program; program++) {
        execve(*program, l->argv, l->envp);
        errnum = errno;
        if (errnum == EACCES)
            denied = true;
        else if (errnum != ENOENT && errnum != ENOTDIR)
            break;
    }
    if (denied && (errnum == ENOENT || errnum == ENOTDIR)) errnum = EACCES;
    child_fail(l->report, errnum, false);
}

static void fork_now(Launch *l) {
    // No handler of ours may run in the child before it has reset them.
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    l->parent = getpid();
    l->pid = fork();
    if (l->pid == 0) child_run(l);
    l->fork_errno = l->pid < 0 ? errno : 0;
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
}

// PR_SET_PDEATHSIG fires when the *thread* that forked ends, not the process. Children that are to die with the server
// are therefore forked by one thread that lives as long as the process.
static struct {
    Mutex mutex; // guards the rest
    Cond changed;
    pid_t owner; // the process the thread runs in; a forked copy of us has to start its own
    Launch *request;
    bool done;
} spawner = {.mutex = MUTEX_INIT, .changed = PTHREAD_COND_INITIALIZER};
static Mutex spawner_turn = MUTEX_INIT; // one request at a time

static void spawner_main(void *unused) {
    lock(&spawner.mutex);
    for (;;) {
        while (!spawner.request || spawner.done) pthread_cond_wait(&spawner.changed, &spawner.mutex);
        fork_now(spawner.request);
        spawner.done = true;
        cond_wake(&spawner.changed);
    }
}

// In a forked copy the locks may have been taken by a thread that does not exist there.
static void spawner_forked(void) {
    mutex_init(&spawner.mutex);
    mutex_init(&spawner_turn);
    pthread_cond_init(&spawner.changed, nullptr);
    spawner.owner = 0;
    spawner.request = nullptr;
}

static void spawner_register(void) { pthread_atfork(nullptr, nullptr, spawner_forked); }

static void fork_on_spawner(Launch *l) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, spawner_register);
    lock(&spawner_turn);
    lock(&spawner.mutex);
    if (spawner.owner != getpid()) {
        spawner.owner = getpid();
        thread_detach(thread_start("spawner", spawner_main, nullptr));
    }
    spawner.request = l;
    spawner.done = false;
    cond_wake(&spawner.changed);
    while (!spawner.done) pthread_cond_wait(&spawner.changed, &spawner.mutex);
    spawner.request = nullptr;
    unlock(&spawner.mutex);
    unlock(&spawner_turn);
}

// Moves a descriptor out of the range of stdin, stdout and stderr (only reached when ours are closed).
static int above_stdio(int fd) {
    if (fd < 0 || fd > 2) return fd;
    int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    int e = errno;
    close(fd);
    errno = e;
    return moved;
}

static bool pipe_above_stdio(int ends[2]) {
    if (pipe2(ends, O_CLOEXEC) != 0) return false;
    ends[0] = above_stdio(ends[0]);
    ends[1] = above_stdio(ends[1]);
    if (ends[0] >= 0 && ends[1] >= 0) return true;
    int e = errno;
    if (ends[0] >= 0) close(ends[0]);
    if (ends[1] >= 0) close(ends[1]);
    errno = e;
    return false;
}

static char **argv_of(Arena *a, const StrList *list) {
    char **out = NEW_N(a, char *, list->len + 1);
    for (size_t i = 0; i < list->len; i++) out[i] = str_c(a, list->items[i]);
    return out;
}

static bool has_nul(Str s) { return s.len && memchr(s.ptr, '\0', s.len); }

// The files execve should try, like execvp would.
static char **programs_of(Arena *a, const ProcSpec *spec) {
    Str name = spec->argv.items[0];
    StrList found = {};
    if (str_find_char(name, '/') >= 0) {
        list_push(a, &found, name);
    } else if (name.len) {
        Str path = spec->env ? strmap_get(spec->env, S("PATH")) : env_get("PATH");
        if (!str_is_some(path)) path = S("/bin:/usr/bin");
        Str dir;
        while (str_next_split(&path, ':', &dir)) list_push(a, &found, path_join(a, dir.len ? dir : S("."), name));
    }
    return argv_of(a, &found);
}

bool proc_start(Arena *a, const ProcSpec *spec, Proc *out, Err *err) {
    *out = (Proc){.pid = -1, .in = -1, .out = -1, .err = -1, .own_group = spec->own_group, .reaped = true};
    if (spec->argv.len == 0) return fail(a, err, EINVAL, "cannot start a program: no name was given");
    Str name = spec->argv.items[0];

    bool nul = has_nul(spec->cwd);
    list_for(Str, arg, &spec->argv) if (has_nul(*arg)) nul = true;
    StrList env = {};
    if (spec->env) {
        list_for(StrPair, pair, spec->env) {
            if (has_nul(pair->key) || has_nul(pair->value)) nul = true;
            list_push(a, &env, str_fmt(a, "%.*s=%.*s", STR_ARG(pair->key), STR_ARG(pair->value)));
        }
    }
    if (nul) return fail(a, err, EINVAL, "cannot start `%.*s`: an argument contains a NUL byte", STR_ARG(name));

    Launch l = {.argv = argv_of(a, &spec->argv),
                .envp = spec->env ? argv_of(a, &env) : environ,
                .programs = programs_of(a, spec),
                .cwd = str_is_some(spec->cwd) ? str_c(a, spec->cwd) : nullptr,
                .fds = {-1, -1, -1},
                .report = -1,
                .own_group = spec->own_group,
                .die_with_parent = spec->die_with_parent};

    const int wanted[3] = {spec->in, spec->out, spec->err};
    int ours[3] = {-1, -1, -1}, report[2] = {-1, -1}, errnum = 0;
    for (int i = 0; i < 3 && !errnum; i++) {
        if (wanted[i] == FD_INHERIT) continue;
        if (wanted[i] == FD_PIPE) {
            int ends[2];
            if (!pipe_above_stdio(ends)) {
                errnum = errno;
                break;
            }
            l.fds[i] = ends[i == 0 ? 0 : 1];
            ours[i] = ends[i == 0 ? 1 : 0];
        } else {
            // A copy, so that it is above 2 and ours to close.
            if (wanted[i] != FD_NULL)
                l.fds[i] = fcntl(wanted[i], F_DUPFD_CLOEXEC, 3);
            else if (i == 0)
                l.fds[i] = above_stdio(open("/dev/null", O_RDONLY | O_CLOEXEC));
            else
                l.fds[i] = above_stdio(open("/dev/null", O_WRONLY | O_CLOEXEC));
            if (l.fds[i] < 0) errnum = errno;
        }
    }
    if (!errnum && !pipe_above_stdio(report)) errnum = errno;

    Report failure = {};
    if (!errnum) {
        l.report = report[1];
        if (spec->die_with_parent)
            fork_on_spawner(&l);
        else
            fork_now(&l);
        errnum = l.fork_errno;
    }
    for (int i = 0; i < 3; i++)
        if (l.fds[i] >= 0) close(l.fds[i]);
    if (report[1] >= 0) close(report[1]);
    if (!errnum) {
        ssize_t n;
        do n = read(report[0], &failure, sizeof failure);
        while (n < 0 && errno == EINTR);
        // Nothing to read: the exec closed the other end.
        if (n == (ssize_t)sizeof failure) {
            errnum = failure.errnum;
            while (waitpid(l.pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }
    if (report[0] >= 0) close(report[0]);

    if (errnum) {
        for (int i = 0; i < 3; i++)
            if (ours[i] >= 0) close(ours[i]);
        Str os = os_error(a, errnum);
        if (failure.in_cwd)
            return fail(a, err, errnum, "cannot start `%.*s` in `%.*s`: %.*s", STR_ARG(name), STR_ARG(spec->cwd),
                        STR_ARG(os));
        return fail(a, err, errnum, "cannot start `%.*s`: %.*s", STR_ARG(name), STR_ARG(os));
    }
    *out = (Proc){.pid = l.pid, .in = ours[0], .out = ours[1], .err = ours[2], .own_group = spec->own_group};
    return true;
}

// ---- waiting and stopping -------------------------------------------------------------------------------------------

static int pidfd_of(pid_t pid) { return (int)syscall(SYS_pidfd_open, pid, 0); } // always close-on-exec

// Reaps the child if it has ended. With `block` it waits for that.
static bool reap(Proc *p, bool block) {
    int status = 0;
    pid_t r;
    do r = waitpid(p->pid, &status, block ? 0 : WNOHANG);
    while (r < 0 && errno == EINTR);
    if (r == 0) return false;
    // It can only be gone already when someone made the system reap children by itself; how it ended is then lost.
    p->status = r == p->pid ? status : SIGKILL;
    p->reaped = true;
    return true;
}

bool proc_wait(Proc *p, int64_t timeout_ms, Cancel *cancel) {
    if (p->reaped) return true;
    if (reap(p, false)) return true;
    int pidfd = pidfd_of(p->pid);
    int64_t end = timeout_ms < 0 ? -1 : mono_ms() + MIN(timeout_ms, INT64_MAX / 2);
    bool ended = false;
    while (!(ended = reap(p, false)) && !cancel_fired(cancel)) {
        int64_t left = end < 0 ? INT32_MAX : end - mono_ms();
        if (left <= 0) break;
        // Without a pidfd (no descriptors left) look again every few milliseconds.
        if (pidfd < 0) left = MIN(left, 10);
        struct pollfd fds[2] = {{.fd = pidfd, .events = POLLIN}, {.fd = cancel_fd(cancel), .events = POLLIN}};
        poll(fds, 2, (int)MIN(left, INT32_MAX));
    }
    if (pidfd >= 0) close(pidfd);
    return ended;
}

void proc_signal(Proc *p, int sig) {
    if (p->pid <= 0) return;
    // A group outlives its leader, and its number is not given out again while anything is in it.
    if (p->own_group)
        kill(-p->pid, sig);
    else if (!p->reaped)
        kill(p->pid, sig);
}

static void close_fd(int *fd) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

void proc_close(Proc *p) {
    close_fd(&p->in);
    close_fd(&p->out);
    close_fd(&p->err);
    if (p->pid <= 0 || p->reaped) return;
    proc_signal(p, SIGKILL);
    reap(p, true);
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

// Writes without letting a program that stopped reading end us with SIGPIPE, whatever this process does with it.
static ssize_t write_to_pipe(int fd, const char *data, size_t len) {
    sigset_t pipe_only, old, pending;
    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_only, &old);
    sigpending(&pending);
    bool was_pending = sigismember(&pending, SIGPIPE);
    ssize_t n = write(fd, data, len);
    int e = errno;
    if (n < 0 && e == EPIPE && !was_pending) {
        struct timespec none = {};
        while (sigtimedwait(&pipe_only, nullptr, &none) < 0 && errno == EINTR) {}
    }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    errno = e;
    return n;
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

    int pidfd = pidfd_of(p.pid);
    int64_t deadline = limits.timeout_ms > 0 ? mono_ms() + MIN(limits.timeout_ms, INT64_MAX / 2) : -1;
    int64_t pipes_end = -1; // set once the program has ended
    size_t written = 0;
    bool killed = false;
    for (;;) {
        if (!p.reaped && reap(&p, false)) {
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
        if (!p.reaped && pidfd < 0) wait = wait < 0 ? 10 : MIN(wait, 10);
        struct pollfd fds[5] = {
            {.fd = p.out, .events = POLLIN},
            {.fd = p.err, .events = POLLIN},
            {.fd = p.in, .events = POLLOUT},
            {.fd = p.reaped ? -1 : pidfd, .events = POLLIN},
            {.fd = killed || p.reaped ? -1 : cancel_fd(limits.cancel), .events = POLLIN},
        };
        if (poll(fds, 5, wait < 0 ? -1 : (int)MIN(wait, INT32_MAX)) <= 0) continue;
        if (fds[0].revents) drain(&p.out, &captured_out);
        if (fds[1].revents) drain(&p.err, &captured_err);
        if (p.in >= 0 && fds[2].revents) {
            ssize_t n = write_to_pipe(p.in, limits.input.ptr + written, limits.input.len - written);
            if (n > 0) written += (size_t)n;
            // All written, or the program does not want any more.
            if (written == limits.input.len || (n < 0 && errno != EAGAIN && errno != EINTR)) close_fd(&p.in);
        }
    }
    if (pidfd >= 0) close(pidfd);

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
