// What only macOS has for processes: kqueue, and a way for children to die with their parent.
#include "base/proc_parts.h"

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <sys/event.h>
#include <sys/proc.h>
#include <sys/wait.h>
#include <unistd.h>

// ---- children that die with us --------------------------------------------------------------------------------------

// macOS cannot tie a child to its parent. A small process beside each such child does it: it holds the read end of a
// pipe whose write end only we have, so the pipe ends when we do, however that happens. Then it kills the child.
static int alive[2] = {-1, -1}; // nothing is ever written; copies of the write end are close-on-exec
static pid_t alive_owner;
static Mutex alive_mutex = MUTEX_INIT;

// Runs in a forked copy of a process with threads: only async-signal-safe calls.
[[noreturn]] static void keep_watch(pid_t child, bool group) {
    int queue = kqueue();
    struct kevent watched[2];
    EV_SET(&watched[0], (uintptr_t)child, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
    EV_SET(&watched[1], (uintptr_t)alive[0], EVFILT_READ, EV_ADD, 0, 0, nullptr);
    for (;;) {
        struct kevent got;
        int n = kevent(queue, watched, 2, &got, 1, nullptr);
        if (n < 0 && errno == EINTR) continue;
        // The child has ended, or was gone before the watch began. Its number may soon be someone else's.
        if (n < 0 || got.filter == EVFILT_PROC || (got.flags & EV_ERROR)) _exit(0);
        kill(group ? -child : child, SIGKILL);
        _exit(0);
    }
}

static bool alive_ready(void) {
    lock(&alive_mutex);
    if (alive_owner != getpid()) {
        // A forked copy of us makes its own; the one it has says when the original ends.
        if (alive_owner) {
            close(alive[0]);
            close(alive[1]);
        }
        alive_owner = pipe2(alive, O_CLOEXEC) == 0 ? getpid() : 0;
    }
    bool ok = alive_owner != 0;
    unlock(&alive_mutex);
    return ok;
}

void launch_tied(Launch *l) {
    if (!alive_ready() || pipe2(l->go, O_CLOEXEC) != 0) {
        l->pid = -1;
        l->fork_errno = errno;
        return;
    }
    launch_fork(l);
    if (l->pid > 0) {
        // Forked twice, so that the system reaps the watcher and nobody here has to.
        pid_t between = fork();
        if (between == 0) {
            pid_t watcher = fork();
            if (watcher != 0) _exit(watcher < 0);
            setsid();
            // Everything else we have open must not stay open through it.
            for (int fd = 0; fd < 10240; fd++)
                if (fd != alive[0]) close(fd);
            keep_watch(l->pid, l->own_group);
        }
        int status = 1;
        while (between > 0 && waitpid(between, &status, 0) < 0 && errno == EINTR) {}
        // Without a byte the child ends by itself, and the caller learns that it did not start.
        if (between > 0 && status == 0)
            while (write(l->go[1], "", 1) < 0 && errno == EINTR) {}
        else
            l->fork_errno = EAGAIN;
    }
    close(l->go[0]);
    close(l->go[1]);
    if (l->pid > 0 && l->fork_errno)
        while (waitpid(l->pid, nullptr, 0) < 0 && errno == EINTR) {}
}

bool child_tie(const Launch *l) {
    close(l->go[1]);
    char byte;
    ssize_t n;
    do n = read(l->go[0], &byte, 1);
    while (n < 0 && errno == EINTR);
    return n == 1;
}

// ---- looking at a process -------------------------------------------------------------------------------------------

int proc_end_fd(const Proc *p) {
    int queue = kqueue();
    if (queue < 0) return -1;
    fcntl(queue, F_SETFD, FD_CLOEXEC);
    struct kevent watched;
    EV_SET(&watched, (uintptr_t)p->pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    if (kevent(queue, &watched, 1, nullptr, 0, nullptr) == 0) return queue;
    close(queue);
    if (errno != ESRCH) return -1;
    // It has ended already.
    int fd = event_new();
    event_set(fd);
    return fd;
}

bool proc_alive(uint32_t pid, uint64_t *start) {
    struct proc_bsdinfo info;
    if (proc_pidinfo((int)pid, PROC_PIDTBSDINFO, 1, &info, sizeof info) != (int)sizeof info) return false;
    *start = info.pbi_start_tvsec * 1000000 + info.pbi_start_tvusec;
    return info.pbi_status != SZOMB;
}

// ---- pipes ----------------------------------------------------------------------------------------------------------

void launch_quiet(int fd) { fcntl(fd, F_SETNOSIGPIPE, 1); }

ssize_t write_pipe(int fd, const void *data, size_t len) { return write(fd, data, len); }
