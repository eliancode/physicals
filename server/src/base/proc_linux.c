// What only Linux has for processes: pidfds, children that die with their parent, /proc.
#include "base/proc_parts.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// ---- children that die with us --------------------------------------------------------------------------------------

bool child_tie(const Launch *l) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    return getppid() == l->parent; // otherwise it died before the request was in place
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
        launch_fork(spawner.request);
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

void launch_tied(Launch *l) {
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

// ---- looking at a process -------------------------------------------------------------------------------------------

int proc_end_fd(const Proc *p) { return (int)syscall(SYS_pidfd_open, p->pid, 0); } // always close-on-exec

// The state letter and start time (field 22) of /proc/<pid>/stat.
bool proc_alive(uint32_t pid, uint64_t *start) {
    char path[32], text[1024];
    snprintf(path, sizeof path, "/proc/%u/stat", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, text, sizeof text - 1);
    close(fd);
    if (n <= 0) return false;
    text[n] = '\0';
    // The command name is in parentheses and may hold anything.
    char *after = strrchr(text, ')');
    if (!after) return false;
    Str rest = str_from(after + 1), word = {};
    char state = 0;
    for (int field = 3; field <= 22; field++) {
        if (!str_next_word(&rest, &word)) return false;
        if (field == 3) state = word.ptr[0];
    }
    return str_to_u64(word, start) && state != 'Z' && state != 'X';
}

// ---- pipes ----------------------------------------------------------------------------------------------------------

void launch_quiet(int fd) {}

// Writes without letting a program that stopped reading end us with SIGPIPE, whatever this process does with it.
ssize_t write_pipe(int fd, const void *data, size_t len) {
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
