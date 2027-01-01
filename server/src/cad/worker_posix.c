// The working process on Linux and macOS: a fork. See worker.h.
#include "cad/worker.h"

#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/event.h>
#include <sys/ucontext.h>
#else
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#endif

#if defined(__SANITIZE_ADDRESS__)
#define WITH_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WITH_ASAN 1
#endif
#endif

constexpr ptrdiff_t MIB = (ptrdiff_t)1 << 20;

// ---- in the working process -----------------------------------------------------------------------------------------

static struct {
    char *stack_low;
    const void *program; // where this program is loaded
    char library[4096];  // the part's
} own;

[[noreturn]] void work_exit(int code) { _exit(code); }

void work_printing(const Work *w, bool on) {
    dup2(on ? w->printed : w->noise, 1);
    // A loop that prints for ever fills the memory these files live in.
    struct rlimit limit;
    if (getrlimit(RLIMIT_FSIZE, &limit) != 0) return;
    limit.rlim_cur = on ? MIN((rlim_t)MOST_PRINTED, limit.rlim_max) : limit.rlim_max;
    setrlimit(RLIMIT_FSIZE, &limit);
}

// 1: the part, -1: this program or the kernel, 0: a library either of them may have called.
static int module_of(const void *address) {
    Dl_info info;
    if (!dladdr(address, &info) || !info.dli_fname) return 0;
    if (own.library[0] && strstr(info.dli_fname, own.library)) return 1;
    return info.dli_fbase == own.program || strstr(info.dli_fname, "/libTK") ? -1 : 0;
}

static void *crash_address(void *context) {
#if defined(__APPLE__) && defined(__aarch64__)
    return (void *)__darwin_arm_thread_state64_get_pc(((ucontext_t *)context)->uc_mcontext->__ss);
#elif defined(__APPLE__)
    return (void *)((ucontext_t *)context)->uc_mcontext->__ss.__rip;
#elif defined(__x86_64__)
    return (void *)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP]; // NOLINT(performance-no-int-to-ptr)
#elif defined(__aarch64__)
    return (void *)((ucontext_t *)context)->uc_mcontext.pc;
#else
    return nullptr;
#endif
}

static bool crashed_in_part(void *context) {
    void *pc = crash_address(context);
    int here = module_of(pc);
    if (here) return here > 0;
    // In memcpy, abort() and the like: whoever of the two called it.
    void *frames[64];
    int count = backtrace(frames, 64), i = 0;
    while (i < count && frames[i] != pc) i++;
    for (i++; i < count; i++)
        if ((here = module_of(frames[i]))) return here > 0;
    return false;
}

// Not all of this is allowed in a signal handler. The process is lost anyway, and the waiting one has a time limit.
static void on_crash(int signal_number, siginfo_t *info, void *context) {
    progress->signal = signal_number;
    const char *at = info->si_addr;
    bool memory = signal_number == SIGSEGV || signal_number == SIGBUS; // macOS calls a stack overflow either
    progress->overflow = memory && own.stack_low && at < own.stack_low + 65536 && at > own.stack_low - MIB;
    progress->in_part = progress->overflow || crashed_in_part(context);
    _exit(128 + signal_number); // not the signal itself: a crashing part is no case for the system's crash reports
}

#ifdef __linux__
static void on_exit_called(int status, void *unused) {
    if (progress->answered) return;
    progress->exited = true;
    fflush(nullptr);
    _exit(status);
}
#else // The status is only known to who waits, once all has ended by itself.
static void on_exit_called(void) { progress->exited = !progress->answered; }
#endif

static char *stack_end(void) {
#ifdef __APPLE__
    pthread_t self = pthread_self();
    return (char *)pthread_get_stackaddr_np(self) - pthread_get_stacksize_np(self);
#else
    pthread_attr_t attributes;
    void *low = nullptr;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &attributes) != 0) return nullptr;
    if (pthread_attr_getstack(&attributes, &low, &size) != 0) low = nullptr;
    pthread_attr_destroy(&attributes);
    return low;
#endif
}

static void watch_for_crashes(void) {
    static char stack[256 * 1024];
    stack_t alternate = {.ss_sp = stack, .ss_size = sizeof stack};
    sigaltstack(&alternate, nullptr);
    own.stack_low = stack_end();
    Dl_info info;
    if (dladdr((const void *)&progress, &info)) own.program = info.dli_fbase;
    void *frames[4];
    (void)backtrace(frames, 4); // loads the unwinder now, not in the handler

    struct sigaction action = {.sa_sigaction = on_crash, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    static const int SIGNALS[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGXFSZ, SIGSYS};
    for (size_t i = 0; i < COUNT_OF(SIGNALS); i++) sigaction(SIGNALS[i], &action, nullptr);
#ifdef __linux__
    on_exit(on_exit_called, nullptr);
#else
    atexit(on_exit_called);
#endif
}

void work_guard(const Work *w, Str library, size_t most_memory) {
    dup2(w->noise, 1);
    dup2(w->noise, 2);
    struct rlimit none = {0, 0};
    setrlimit(RLIMIT_CORE, &none);
#if !defined(WITH_ASAN) && defined(__linux__) // the sanitizer's shadow memory is address space without end
    // The waiting process watches the memory in use; this stops one that only reserves it.
    struct rlimit space = {most_memory * 4, most_memory * 4};
    setrlimit(RLIMIT_AS, &space);
#endif
    if (str_is_some(library)) snprintf(own.library, sizeof own.library, "%.*s", STR_ARG(library));
    watch_for_crashes();
}

#ifdef __APPLE__
// macOS cannot be asked to end this process with its parent: a thread waits for that.
static void end_with_parent(void *arg) {
    pid_t parent = (pid_t)(intptr_t)arg;
    int queue = kqueue();
    struct kevent wanted, got;
    EV_SET(&wanted, parent, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    if (queue >= 0 && getppid() == parent && kevent(queue, &wanted, 1, &got, 1, nullptr) < 0) return;
    kill(0, SIGKILL); // the group: also what the part started
}
#endif

// ---- in the process that waits --------------------------------------------------------------------------------------

bool work_resume(Arena *a, CadJob *job, Work *w) { return false; }

size_t computer_memory(void) {
    long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    return pages > 0 && page > 0 ? (size_t)pages * (size_t)page : 0;
}

bool work_start(Arena *a, const CadJob *job, Str folder, int channel, Work *w, void (*work)(const CadJob *, Work *)) {
    *w = (Work){.answer = temp_fd("answer"), .printed = temp_fd("printed"), .noise = temp_fd("noise"), .pid = -1};
    progress = mmap(nullptr, sizeof *progress, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t parent = getpid();
    if (progress == MAP_FAILED || w->answer < 0 || w->printed < 0 || w->noise < 0) return false;
#ifdef __linux__
    prctl(PR_SET_CHILD_SUBREAPER, 1);
#endif
    w->pid = fork();
    if (w->pid == 0) {
        close(channel); // nothing the part starts may hold the server's stdout open
#ifdef __linux__
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(1); // it died before the request was in place
#else
        setpgid(0, 0);
        thread_detach(thread_start("parent", end_with_parent, (void *)(intptr_t)parent));
#endif
        work(job, w);
        _exit(1); // it does not come here
    }
    return w->pid > 0;
}

static size_t resident(pid_t pid) {
#ifdef __APPLE__
    struct proc_taskinfo info;
    return proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, sizeof info) == sizeof info ? info.pti_resident_size : 0;
#else
    char path[64], text[128];
    snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, text, sizeof text - 1);
    close(fd);
    if (n <= 0) return 0;
    text[n] = 0;
    char *space = strchr(text, ' ');
    return space ? strtoull(space, nullptr, 10) * (size_t)sysconf(_SC_PAGESIZE) : 0;
#endif
}

Ended work_wait(Work *w, int64_t deadline, size_t most_memory, int *status) {
#ifdef __linux__
    int fd = (int)syscall(SYS_pidfd_open, w->pid, 0);
#else
    int fd = -1;
#endif
    Ended ended = ENDED;
    for (;;) {
        pid_t got = waitpid(w->pid, status, WNOHANG);
        if (got == w->pid || (got < 0 && errno != EINTR)) break;
        int64_t left = deadline - mono_ms();
        if (left <= 0 || resident(w->pid) > most_memory) {
            ended = left <= 0 ? OUT_OF_TIME : OUT_OF_MEMORY;
            kill(w->pid, SIGKILL);
            while (waitpid(w->pid, status, 0) < 0 && errno == EINTR) {}
            break;
        }
        struct pollfd wait = {.fd = fd, .events = POLLIN};
        poll(&wait, fd >= 0 ? 1 : 0, (int)MIN(left, fd >= 0 ? 50 : 5));
    }
    if (fd >= 0) close(fd);
    return ended;
}

#ifdef __linux__
// What the part started and left behind comes to us, as the subreaper, and ends here.
static void kill_leftovers(Arena *a) {
    for (int round = 0; round < 50; round++) {
        StrList tasks = {};
        Err err = {};
        if (!list_dir(a, S("/proc/self/task"), &tasks, &err)) return;
        int killed = 0;
        list_for(Str, task, &tasks) {
            Str children;
            Str path = str_fmt(a, "/proc/self/task/%.*s/children", STR_ARG(*task));
            if (!file_read(a, path, 1 << 20, &children, &err)) continue;
            Str word;
            while (str_next_word(&children, &word)) {
                int64_t pid;
                if (str_to_i64(word, &pid) && pid > 1 && kill((pid_t)pid, SIGKILL) == 0) killed++;
            }
        }
        while (waitpid(-1, nullptr, killed ? 0 : WNOHANG) > 0) {}
        if (!killed) return;
    }
}
#endif

void work_end(Arena *a, Work *w) {
#ifdef __linux__
    kill_leftovers(a);
#else
    kill(-w->pid, SIGKILL); // its group
#endif
    close(w->answer);
    close(w->printed);
    close(w->noise);
    munmap(progress, sizeof *progress);
    progress = nullptr;
}
