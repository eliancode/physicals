// Processes on Linux and macOS: started with fork and execve; between the two only async-signal-safe calls are made.
#include "base/proc_parts.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

// ---- starting -------------------------------------------------------------------------------------------------------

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

    if (l->own_group) setpgid(0, 0);
    if (l->die_with_parent && !child_tie(l)) _exit(127);
#ifdef __APPLE__
    // Descriptors are opened and marked close-on-exec in two steps there; another thread may have been between them.
    for (int fd = 3; fd < 10240; fd++) fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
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

void launch_fork(Launch *l) {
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
    if (!proc_check(a, spec, err)) return false;
    StrList env = {};
    if (spec->env)
        list_for(StrPair, pair, spec->env)
            list_push(a, &env, str_fmt(a, "%.*s=%.*s", STR_ARG(pair->key), STR_ARG(pair->value)));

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
            launch_tied(&l);
        else
            launch_fork(&l);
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
        return proc_not_started(a, spec, errnum, failure.in_cwd, err);
    }
    for (int i = 0; i < 3; i++)
        if (ours[i] >= 0) launch_quiet(ours[i]);
    *out = (Proc){.pid = l.pid, .in = ours[0], .out = ours[1], .err = ours[2], .own_group = spec->own_group};
    return true;
}

// ---- waiting and stopping -------------------------------------------------------------------------------------------

// Reaps the child if it has ended. With `block` it waits for that.
bool proc_reap(Proc *p, bool block) {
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

void proc_signal(Proc *p, int sig) {
    if (p->pid <= 0) return;
    // A group outlives its leader, and its number is not given out again while anything is in it.
    if (p->own_group)
        kill(-p->pid, sig);
    else if (!p->reaped)
        kill(p->pid, sig);
}

bool proc_group_alive(const Proc *p) {
    if (p->pid <= 0) return false;
    return p->own_group ? kill(-p->pid, 0) == 0 : !p->reaped;
}

void proc_signal_pid(uint32_t pid, int sig) {
    if (pid > 1 && pid <= INT32_MAX) kill(-(pid_t)pid, sig);
}

void proc_release(Proc *p) {}

void catch_signal(int sig, void (*fn)(int sig)) {
    struct sigaction action = {.sa_handler = fn, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    // One at a time, whichever comes first.
    sigaddset(&action.sa_mask, SIGINT);
    sigaddset(&action.sa_mask, SIGTERM);
    sigaction(sig, &action, nullptr);
    sigset_t unblocked;
    sigemptyset(&unblocked);
    sigaddset(&unblocked, sig);
    pthread_sigmask(SIG_UNBLOCK, &unblocked, nullptr);
}
