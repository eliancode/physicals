// The command line, the two processes and the one-line answer.
//
// This process reads the command line, has the part compiled and then only waits. A second one loads the part and does
// all the work with the kernel. So a crash or a hang, in the agent's code or inside OpenCASCADE, costs that process
// and not the answer. Nothing of the kernel runs here: a fork of a process whose kernel threads are running can hang.
#include "cad/run.h"
#include "base/os.h"

#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#define WITH_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WITH_ASAN 1
#endif
#endif

constexpr size_t OUTPUT_CHARS = 4000;
constexpr size_t OUTPUT_BYTES = 4 * OUTPUT_CHARS; // the end of what was printed, from which the characters are taken
constexpr rlim_t MOST_PRINTED = (rlim_t)256 << 20;
constexpr size_t MIB = (size_t)1 << 20;

typedef struct Progress {
    CadPhase phase;
    bool answered, ok;
    // the last call of cad.h
    bool has_call;
    int line;
    char function[48];
    char file[512];
    // how it ended, when it did not answer
    int signal;
    bool in_part, overflow, exited;
    int exit_status;
    char staging[4096];
} Progress;

static Progress *progress; // shared with the working process

// ---- the answer -----------------------------------------------------------------------------------------------------

// Compact JSON with everything outside ASCII as \uXXXX, as Python's json.dumps writes it.
static Str answer_line(Arena *a, const Json *answer) {
    Str text = json_text(a, answer);
    Buf out = {};
    for (size_t at = 0; at < text.len;) {
        unsigned char c = (unsigned char)text.ptr[at];
        if (c < 0x7f) {
            buf_char(&out, (char)c);
            at++;
            continue;
        }
        uint32_t code = utf8_next(text, &at); // only strings hold such bytes
        if (code < 0x10000) {
            buf_fmt(&out, "\\u%04x", code);
        } else {
            code -= 0x10000;
            buf_fmt(&out, "\\u%04x\\u%04x", 0xd800 + (code >> 10), 0xdc00 + (code & 0x3ff));
        }
    }
    buf_char(&out, '\n');
    return buf_take(&out, a);
}

static Json failure(Arena *a, Str error, Str tail) {
    Json out = json_obj();
    json_set(a, &out, "ok", json_from_bool(false));
    json_set(a, &out, "error", json_from_str(error));
    json_set(a, &out, "traceback_tail", json_from_str(str_is_some(tail) ? tail : S("")));
    return out;
}

static bool write_all(int fd, Str data) {
    for (size_t at = 0; at < data.len;) {
        ssize_t n = write(fd, data.ptr + at, data.len - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += (size_t)n;
    }
    return true;
}

// The last `most` bytes of a file.
static Str file_end(Arena *a, int fd, size_t most) {
    off_t size = lseek(fd, 0, SEEK_END);
    if (size <= 0) return S("");
    size_t len = MIN((size_t)size, most);
    char *data = arena_alloc(a, len + 1);
    ssize_t n = pread(fd, data, len, size - (off_t)len);
    return (Str){data, n > 0 ? (size_t)n : 0};
}

// What the script printed, as the answer shows it: without colour codes, the last 4000 characters.
static Str printed_text(Arena *a, int fd) {
    Str all = utf8_lossy(a, file_end(a, fd, OUTPUT_BYTES));
    Buf out = {};
    for (size_t at = 0; at < all.len;) {
        if (all.ptr[at] == 0x1b && at + 1 < all.len && all.ptr[at + 1] == '[') {
            size_t end = at + 2;
            while (end < all.len && ((all.ptr[end] >= '0' && all.ptr[end] <= '9') || all.ptr[end] == ';')) end++;
            if (end < all.len && all.ptr[end] == 'm') {
                at = end + 1;
                continue;
            }
        }
        buf_char(&out, all.ptr[at++]);
    }
    Str text = str_trim(buf_take(&out, a));
    size_t count = utf8_count(text);
    if (count <= OUTPUT_CHARS) return text;
    return str_fmt(a, "...%.*s", STR_ARG(str_chars(text, count - OUTPUT_CHARS, OUTPUT_CHARS)));
}

// ---- in the working process -----------------------------------------------------------------------------------------

static struct {
    const CadJob *job;
    int result, printed, noise; // files of memory: the answer, the agent's prints, everything else on stdout and stderr
    char *stack_low;
    const void *program; // where this program is loaded
    char library[4096];  // the part's
} worker;

void cad_phase(CadPhase phase) {
    if (progress) progress->phase = phase;
}

void cad_staging(Str folder) {
    if (progress) snprintf(progress->staging, sizeof progress->staging, "%.*s", STR_ARG(folder));
}

void cad_printing(bool on) {
    fflush(nullptr);
    dup2(on ? worker.printed : worker.noise, 1);
    // A loop that prints for ever fills the memory these files live in.
    struct rlimit limit;
    if (getrlimit(RLIMIT_FSIZE, &limit) != 0) return;
    limit.rlim_cur = on ? MIN(MOST_PRINTED, limit.rlim_max) : limit.rlim_max;
    setrlimit(RLIMIT_FSIZE, &limit);
}

[[noreturn]] static void finish(Json answer, bool ok) {
    Str printed = printed_text(cad_arena, worker.printed);
    if (printed.len) json_set(cad_arena, &answer, "output", json_from_str(printed));
    fflush(nullptr);
    progress->ok = ok;
    progress->answered = write_all(worker.result, answer_line(cad_arena, &answer));
    _exit(0);
}

static Str without_dot_slash(Str file) { return str_starts(file, S("./")) ? str_from_pos(file, 2) : file; }

static void on_entered(CadAt at, const char *function) {
    progress->has_call = true;
    progress->line = at.line;
    Str file = at.file ? without_dot_slash(str_from(at.file)) : S("");
    snprintf(progress->file, sizeof progress->file, "%.*s", STR_ARG(file));
    Str name = str_from(function ? function : "");
    if (str_starts(name, S("cad_"))) name = str_from_pos(name, 4);
    if (str_ends(name, S("_"))) name = str_sub(name, 0, name.len - 1);
    snprintf(progress->function, sizeof progress->function, "%.*s", STR_ARG(name));
}

// Where in the agent's file something happened, with the line itself, then what happened.
static Str traceback(Arena *a, const CadJob *job, Str file, int line, const char *what, Str error) {
    Buf tail = {};
    list_for(const Str, warning, &job->warnings) buf_fmt(&tail, "the compiler warns: %.*s\n", STR_ARG(*warning));
    if (file.len) {
        Str source = cad_source_line(a, path_join(a, path_dir(job->source), file), line);
        buf_fmt(&tail, "%.*s, line %d%s\n", STR_ARG(file), line, what);
        if (source.len) buf_fmt(&tail, "    %.*s\n", STR_ARG(source));
    }
    buf_str(&tail, error);
    return buf_take(&tail, a);
}

// check() and every error of cad.h end here.
[[noreturn]] static void on_failed(CadAt at, Str message) {
    Arena *a = cad_arena;
    Str file = at.file ? without_dot_slash(str_from(at.file)) : S("");
    Str error = file.len ? str_fmt(a, "%.*s:%d: %.*s", STR_ARG(file), at.line, STR_ARG(message)) : message;
    finish(failure(a, error, file.len ? traceback(a, worker.job, file, at.line, ":", error) : S("")), false);
}

// ---- crashes ----

// 1: the part, -1: this program or the kernel, 0: a library either of them may have called.
static int module_of(const void *address) {
    Dl_info info;
    if (!dladdr(address, &info) || !info.dli_fname) return 0;
    if (worker.library[0] && strstr(info.dli_fname, worker.library)) return 1;
    return info.dli_fbase == worker.program || strstr(info.dli_fname, "/libTK") ? -1 : 0;
}

static bool crashed_in_part(void *context) {
#if defined(__x86_64__)
    void *pc = (void *)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP]; // NOLINT(performance-no-int-to-ptr)
#elif defined(__aarch64__)
    void *pc = (void *)((ucontext_t *)context)->uc_mcontext.pc;
#else
    void *pc = nullptr;
#endif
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
    progress->overflow =
        signal_number == SIGSEGV && worker.stack_low && at < worker.stack_low + 65536 && at > worker.stack_low - MIB;
    progress->in_part = progress->overflow || crashed_in_part(context);
    _exit(128 + signal_number); // not the signal itself: a crashing part is no case for the system's crash reports
}

static void on_exit_called(int status, void *unused) {
    if (progress->answered) return;
    progress->exited = true;
    progress->exit_status = status;
    fflush(nullptr);
    _exit(status);
}

static void watch_for_crashes(void) {
    static char stack[256 * 1024];
    stack_t alternate = {.ss_sp = stack, .ss_size = sizeof stack};
    sigaltstack(&alternate, nullptr);
    pthread_attr_t attributes;
    if (pthread_getattr_np(pthread_self(), &attributes) == 0) {
        void *low = nullptr;
        size_t size = 0;
        if (pthread_attr_getstack(&attributes, &low, &size) == 0) worker.stack_low = low;
        pthread_attr_destroy(&attributes);
    }
    Dl_info info;
    if (dladdr((const void *)&progress, &info)) worker.program = info.dli_fbase;
    void *frames[4];
    (void)backtrace(frames, 4); // loads the unwinder now, not in the handler

    struct sigaction action = {.sa_sigaction = on_crash, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    static const int SIGNALS[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGXFSZ, SIGSYS};
    for (size_t i = 0; i < COUNT_OF(SIGNALS); i++) sigaction(SIGNALS[i], &action, nullptr);
    on_exit(on_exit_called, nullptr);
}

static size_t memory_limit(void) {
    int64_t set;
    Str wanted = env_get("PHYSICAL_CAD_MEMORY_MB"); // for tests
    if (str_is_some(wanted) && str_to_i64(wanted, &set) && set > 0 && set < (1 << 24)) return (size_t)set * MIB;
    long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    size_t half = pages > 0 && page > 0 ? (size_t)pages / 2 * (size_t)page : 4096 * MIB;
    return MAX(MIN(half, 16384 * MIB), 2048 * MIB);
}

[[noreturn]] static void work(const CadJob *job, pid_t parent) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent) _exit(1); // it died before the request was in place
    worker.job = job;
    dup2(worker.noise, 1);
    dup2(worker.noise, 2);
    setvbuf(stdout, nullptr, _IONBF, 0); // what was printed before a crash is in the answer
    struct rlimit none = {0, 0};
    setrlimit(RLIMIT_CORE, &none);
#ifndef WITH_ASAN // its shadow memory is address space without end
    // The waiting process watches the memory in use; this stops one that only reserves it.
    struct rlimit space = {memory_limit() * 4, memory_limit() * 4};
    setrlimit(RLIMIT_AS, &space);
#endif
    if (str_is_some(job->library)) snprintf(worker.library, sizeof worker.library, "%.*s", STR_ARG(job->library));
    watch_for_crashes();
    cad_entered = on_entered;
    cad_failed = on_failed;

    Json answer = json_obj();
    Err err = {};
    bool ok = cad_work(job, &answer, &err);
    finish(ok ? answer : failure(cad_arena, err.msg, S("")), ok);
}

// ---- waiting for it -------------------------------------------------------------------------------------------------

typedef enum Ended { ENDED, OUT_OF_TIME, OUT_OF_MEMORY } Ended;

static size_t resident(pid_t pid) {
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
}

static Ended wait_for(pid_t pid, int64_t deadline, size_t most_memory, int *status) {
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    Ended ended = ENDED;
    for (;;) {
        pid_t got = waitpid(pid, status, WNOHANG);
        if (got == pid || (got < 0 && errno != EINTR)) break;
        int64_t left = deadline - mono_ms();
        if (left <= 0 || resident(pid) > most_memory) {
            ended = left <= 0 ? OUT_OF_TIME : OUT_OF_MEMORY;
            kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR) {}
            break;
        }
        struct pollfd wait = {.fd = fd, .events = POLLIN};
        poll(&wait, fd >= 0 ? 1 : 0, (int)MIN(left, fd >= 0 ? 50 : 5));
    }
    if (fd >= 0) close(fd);
    return ended;
}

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

static const char *signal_words(int number) {
    switch (number) {
    case SIGSEGV: return "segmentation fault";
    case SIGBUS: return "bus error";
    case SIGFPE: return "arithmetic error, such as a division by zero";
    case SIGILL: return "illegal instruction";
    case SIGABRT: return "abort";
    case SIGTRAP: return "trap";
    case SIGXFSZ: return "more than 256 MB printed or written";
    case SIGKILL: return "killed, usually because memory ran out";
    default: return "stopped by a signal";
    }
}

static const char *doing(CadPhase phase) {
    switch (phase) {
    case PHASE_START: return "starting";
    case PHASE_RUN: return "running the part";
    case PHASE_CHECK: return "checking the design";
    case PHASE_STEP: return "writing the STEP file";
    case PHASE_STL: return "meshing the part";
    case PHASE_MEASURE: return "measuring the part";
    case PHASE_DESCRIBE: return "reading holes and walls";
    case PHASE_PARTS: return "exporting the parts";
    case PHASE_COMPARE: return "comparing with the last build";
    case PHASE_DESIGN: return "drawing the design card";
    case PHASE_PICTURE: return "drawing the pictures";
    case PHASE_READ: return "reading the STEP files";
    case PHASE_INSPECT: return "inspecting the part";
    }
    return "working";
}

static Str last_line(Str text) {
    Str line, found = S("");
    while (str_next_line(&text, &line))
        if (str_trim(line).len) found = str_trim(line);
    return found;
}

// The answer for a working process that did not give one.
static Json explain_end(Arena *a, const CadJob *job, Ended ended, int status, Str noise) {
    CadPhase phase = progress->phase;
    bool running = phase == PHASE_RUN;
    Str file = str_dup(a, str_from(progress->file));
    Str call =
        progress->has_call ? str_fmt(a, "%s() at %.*s:%d", progress->function, STR_ARG(file), progress->line) : S("");
    Str error;
    if (ended == OUT_OF_TIME) {
        if (running && call.len)
            error = str_fmt(a, "it took over %d s; the last call was %.*s", job->timeout_s, STR_ARG(call));
        else if (running)
            error = str_fmt(a, "it took over %d s in `part()`, before its first call of cad.h", job->timeout_s);
        else
            error = str_fmt(a, "it took over %d s, while %s", job->timeout_s, doing(phase));
    } else if (ended == OUT_OF_MEMORY) {
        size_t most = memory_limit() / MIB;
        error = str_fmt(a, "it used over %zu MB of memory and was stopped", most);
        if (running && call.len) error = str_fmt(a, "%.*s; the last call was %.*s", STR_ARG(error), STR_ARG(call));
    } else if (progress->exited) {
        error = running ? str_fmt(a, "the part called exit(%d)", progress->exit_status)
                        : str_fmt(a, "exit(%d) was called while %s", progress->exit_status, doing(phase));
    } else if (progress->signal || WIFSIGNALED(status)) {
        int number = progress->signal ? progress->signal : WTERMSIG(status);
        const char *what =
            progress->overflow ? "the stack overflowed: a recursion that does not end?" : signal_words(number);
        if (job->command == CAD_COMPARE || job->command == CAD_CLASHES)
            error = S("it crashed");
        else if (!running)
            error = str_fmt(a, "the geometry kernel crashed (%s) while %s", what, doing(phase));
        else if (progress->in_part && call.len)
            error = str_fmt(a, "the part crashed (%s) after %.*s:%d", what, STR_ARG(file), progress->line);
        else if (progress->in_part || !call.len)
            error = str_fmt(a, "the part crashed (%s) before its first call of cad.h returned", what);
        else
            error = str_fmt(
                a, "the geometry kernel crashed in %.*s: %s. Try smaller values, or build that feature another way",
                STR_ARG(call), what);
        // assert() and the C library say what was wrong before they abort.
        Str said = last_line(noise);
        // "program: part.c:3: part: Assertion `x > 0' failed." without the program's name
        ptrdiff_t colon = str_find(said, S(": "));
        if (str_has(said, S("Assertion")) && colon >= 0) said = str_from_pos(said, (size_t)colon + 2);
        if (number == SIGABRT && said.len)
            error = str_fmt(a, "%.*s: %.*s", STR_ARG(error), STR_ARG(str_chars(utf8_lossy(a, said), 0, 300)));
    } else {
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        error = running ? str_fmt(a, "the part ended the process with status %d", code)
                        : str_fmt(a, "the process ended with status %d while %s", code, doing(phase));
    }
    bool shows = running && (progress->has_call || job->warnings.len);
    return failure(
        a, error,
        shows ? traceback(a, job, progress->has_call ? file : S(""), progress->line, ", the last call of cad.h:", error)
              : S(""));
}

static int reply(int channel, const Json *answer) {
    write_all(channel, answer_line(cad_arena, answer));
    return json_bool(json_get(answer, "ok"), false) ? 0 : 1;
}

// Runs the job in a process of its own and writes the one answer.
static int supervise(CadJob *job, int channel, int64_t deadline) {
    Arena *a = cad_arena;
    progress = mmap(nullptr, sizeof *progress, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    worker.result = memfd_create("answer", MFD_CLOEXEC);
    worker.printed = memfd_create("printed", MFD_CLOEXEC);
    worker.noise = memfd_create("noise", MFD_CLOEXEC);
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    pid_t parent = getpid(), pid = -1;
    fflush(nullptr);
    if (progress != MAP_FAILED && worker.result >= 0 && worker.printed >= 0 && worker.noise >= 0) pid = fork();
    if (pid == 0) {
        close(channel); // nothing the part starts may hold the server's stdout open
        work(job, parent);
    }
    if (pid < 0) {
        Json answer = failure(a, str_fmt(a, "cannot start a process: %.*s", STR_ARG(os_error(a, errno))), S(""));
        return reply(channel, &answer);
    }
    int status = 0;
    Ended ended = wait_for(pid, deadline, memory_limit(), &status);
    kill_leftovers(a);
    Str noise = file_end(a, worker.noise, OUTPUT_BYTES);
    write_all(2, noise);
    if (progress->staging[0]) {
        Err err = {};
        if (!remove_tree(a, str_from(progress->staging), &err)) fprintf(stderr, "%.*s\n", STR_ARG(err.msg));
    }
    int code;
    if (ended == ENDED && progress->answered) {
        off_t size = lseek(worker.result, 0, SEEK_END);
        write_all(channel, file_end(a, worker.result, size > 0 ? (size_t)size : 0));
        code = progress->ok ? 0 : 1;
    } else {
        Json answer = explain_end(a, job, ended, status, noise);
        Str printed = printed_text(a, worker.printed);
        if (printed.len) json_set(a, &answer, "output", json_from_str(printed));
        code = reply(channel, &answer);
    }
    close(worker.result);
    close(worker.printed);
    close(worker.noise);
    munmap(progress, sizeof *progress);
    progress = nullptr;
    return code;
}

// ---- the command line -----------------------------------------------------------------------------------------------

static const char USAGE[] =
    "usage: physical-cad build --source /abs/part.c --out-dir /abs/dir, or inspect, look or compare";

// As Path.resolve(): absolute, links followed as far as the path exists.
static Str resolve(Arena *a, Str path) {
    if (!str_starts(path, S("/"))) {
        char here[4096];
        if (getcwd(here, sizeof here)) path = path_join(a, str_from(here), path);
    }
    Str real = path_real(a, path);
    if (str_is_some(real)) return real;
    Str parent = path_dir(path);
    if (!str_is_some(parent) || !parent.len) return path;
    Str name = path_name(path);
    Str base = resolve(a, parent);
    if (str_is_some(name)) return path_join(a, base, name);
    Str above = path_dir(base);
    return str_ends(path, S("..")) && str_is_some(above) ? above : base;
}

typedef struct Option {
    const char *name;
    Str *value;     // the last one wins
    StrList *every; // or all of them
    bool required, given;
} Option;

static bool negative_number(Str s) {
    double value;
    return s.len > 1 && s.ptr[0] == '-' && str_to_f64(str_from_pos(s, 1), &value);
}

// As argparse: `--name value` or `--name=value`, a unique beginning of a name is enough.
static bool parse(Arena *a, int argc, char **argv, Option *options, size_t count, Err *err) {
    for (int i = 0; i < argc; i++) {
        Str arg = str_from(argv[i]), name = arg, value = STR_NONE;
        ptrdiff_t equals = str_find_char(arg, '=');
        if (str_starts(arg, S("--")) && equals >= 0) {
            name = str_sub(arg, 0, (size_t)equals);
            value = str_from_pos(arg, (size_t)equals + 1);
        }
        Option *found = nullptr;
        size_t matches = 0;
        for (size_t k = 0; k < count && name.len > 2; k++) {
            if (str_eq(name, str_from(options[k].name))) {
                found = &options[k];
                matches = 1;
                break;
            }
            if (str_starts(str_from(options[k].name), name)) {
                found = &options[k];
                matches++;
            }
        }
        if (matches != 1) return fail(a, err, 0, "%s", USAGE);
        if (!str_is_some(value)) {
            if (i + 1 >= argc) return fail(a, err, 0, "%s", USAGE);
            value = str_from(argv[++i]);
            if (value.len > 1 && value.ptr[0] == '-' && !negative_number(value)) return fail(a, err, 0, "%s", USAGE);
        }
        found->given = true;
        if (found->every)
            list_push(a, found->every, value);
        else
            *found->value = value;
    }
    for (size_t k = 0; k < count; k++)
        if (options[k].required && !options[k].given) return fail(a, err, 0, "%s", USAGE);
    return true;
}

static bool parse_command(Arena *a, int argc, char **argv, CadJob *job, Err *err) {
    // Building is what it does without a command too, as the program before it did.
    bool named = argc && str_eq(str_from(argv[0]), S("build"));
    argc -= named;
    argv += named;
    Str command = argc ? str_from(argv[0]) : S("");
    bool building = named || argc == 0 || command.len == 0 || command.ptr[0] == '-';
    Str timeout = STR_NONE, views = STR_NONE;
    Option options[7];
    size_t count = 0;
#define OPTION(...) (options[count++] = (Option){__VA_ARGS__})
    if (building) {
        job->command = CAD_BUILD;
        OPTION("--source", &job->source, .required = true);
        OPTION("--out-dir", &job->out_dir, .required = true);
        OPTION("--name", &job->name);
        OPTION("--views", &views);
        OPTION("--design", &job->design);
    } else if (str_eq(command, S("inspect"))) {
        job->command = CAD_INSPECT;
        OPTION("--file", &job->file, .required = true);
        OPTION("--against", .every = &job->others);
        OPTION("--compare-to", &job->compare_to);
    } else if (str_eq(command, S("look"))) {
        job->command = CAD_LOOK;
        OPTION("--file", &job->file, .required = true);
        OPTION("--views", &views, .required = true);
        OPTION("--with", .every = &job->others);
        OPTION("--zoom", &job->zoom);
    } else if (str_eq(command, S("compare"))) {
        job->command = CAD_COMPARE;
        OPTION("--old", &job->old_file, .required = true);
        OPTION("--new", &job->new_file, .required = true);
    } else if (str_eq(command, S("clashes"))) {
        job->command = CAD_CLASHES;
        OPTION("--folder", &job->folder, .required = true);
    } else {
        return fail(a, err, 0, "%s", USAGE);
    }
    OPTION("--timeout-s", &timeout);
#undef OPTION
    if (!parse(a, argc - !building, argv + !building, options, count, err)) return false;
    job->timeout_s = 120;
    if (str_is_some(timeout)) {
        int64_t seconds;
        if (!str_to_i64(str_trim(timeout), &seconds)) return fail(a, err, 0, "%s", USAGE);
        job->timeout_s = (int)MAX(-1, MIN(seconds, 1000000));
    }
    if (str_is_some(views)) {
        Json parsed;
        Err bad = {};
        if (!json_parse(a, views, &parsed, &bad)) return fail(a, err, 0, "%s", USAGE);
        if (!views_parse(a, views, &job->views, err)) return false;
    }
    if (job->timeout_s <= 0) return fail(a, err, 0, "--timeout-s must be positive");
    return true;
}

// Python's NAME_RE: ^[A-Za-z0-9_][A-Za-z0-9_.-]{0,99}$
static bool name_is_safe(Str name) {
    if (!name.len || name.len > 100) return false;
    for (size_t i = 0; i < name.len; i++) {
        char c = name.ptr[i];
        bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!word && (i == 0 || (c != '.' && c != '-'))) return false;
    }
    return true;
}

static bool check_build(Arena *a, CadJob *job, Err *err) {
    job->source = resolve(a, job->source);
    job->out_dir = resolve(a, job->out_dir);
    if (!file_exists(job->source) || dir_exists(job->source))
        return fail(a, err, 0, "source file not found: %.*s", STR_ARG(job->source));
    if (!str_eq(path_ext(job->source), S("c")))
        return fail(a, err, 0, "source must be a .c file: %.*s", STR_ARG(job->source));
    if (!job->name.len) job->name = path_stem(job->source);
    if (!name_is_safe(job->name))
        return fail(a, err, 0, "invalid --name %.*s: use letters, digits, '_', '-', '.'",
                    STR_ARG(repr_text(a, job->name)));
    return true;
}

int cad_main(int argc, char **argv) {
    // The kernel and the part print to stdout, also at exit, after everything else. So the answer gets one of its own.
    int channel = fcntl(1, F_DUPFD_CLOEXEC, 3);
    if (channel < 0) return 1;
    dup2(2, 1);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL); // waiting for a child needs it
    if (!cad_arena) cad_arena = arena_new();
    Arena *a = cad_arena;

    CadJob job = {};
    Err err = {};
    bool ok = parse_command(a, argc - 1, argv + 1, &job, &err);
    int64_t deadline = mono_ms() + (int64_t)job.timeout_s * 1000;
    if (ok && job.command == CAD_BUILD) ok = check_build(a, &job, &err);
    if (!ok) {
        Json answer = failure(a, err.msg, S(""));
        int code = reply(channel, &answer);
        close(channel);
        return code;
    }

    Str scratch = STR_NONE;
    int code = -1;
    if (job.command == CAD_BUILD) {
        scratch = temp_dir(a, "physical-cad-");
        CadCompiled compiled;
        if (cad_compile(a, job.source, scratch, deadline - mono_ms(), &compiled)) {
            job.library = compiled.library;
            job.warnings = compiled.warnings;
        } else {
            Str error = compiled.timed_out ? str_fmt(a, "it took over %d s to compile", job.timeout_s) : compiled.error;
            Json answer = failure(a, error, compiled.timed_out ? S("") : compiled.tail);
            code = reply(channel, &answer);
        }
    }
    if (code < 0) code = supervise(&job, channel, deadline);
    if (str_is_some(scratch) && !remove_tree(a, scratch, &err)) fprintf(stderr, "%.*s\n", STR_ARG(err.msg));
    close(channel);
    return code;
}
