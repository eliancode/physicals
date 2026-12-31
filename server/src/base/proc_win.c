// Processes on Windows. Each child is in a job object of its own when it leads a group or is to die with us, which is
// what ends everything it started. Its pipes are real pipes, as programs expect; a thread for each carries the bytes to
// and from a socket pair, because poll() can only wait for sockets.
#include "win/win.h"
// clang-format off: win.h has to come before anything that includes <windows.h>
#include "base/proc_parts.h"
// clang-format on
#include <fcntl.h>
#include <process.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <tlhelp32.h>
#include <unistd.h>

typedef struct Handles {
    HANDLE process, job; // job: null when it has none
    int end;             // set when it has ended; -1 until somebody waits
    bool ends_with_us;   // closing the job ends what is in it
} Handles;

// Ended by us. The code says with which signal, so that how a process ended reads as it does elsewhere.
enum { KILLED = 0x50580000 };

// ---- how it ended ---------------------------------------------------------------------------------------------------

static int status_of(DWORD code) {
    if ((code & 0xffffff00) == KILLED) return W_EXITCODE(0, (int)(code & 0x7f));
    switch (code) {
    case STATUS_ACCESS_VIOLATION:
    case STATUS_STACK_OVERFLOW:
    case STATUS_IN_PAGE_ERROR: return W_EXITCODE(0, SIGSEGV);
    case STATUS_ILLEGAL_INSTRUCTION:
    case STATUS_PRIVILEGED_INSTRUCTION: return W_EXITCODE(0, SIGILL);
    case STATUS_INTEGER_DIVIDE_BY_ZERO:
    case STATUS_FLOAT_DIVIDE_BY_ZERO:
    case STATUS_FLOAT_INVALID_OPERATION: return W_EXITCODE(0, SIGFPE);
    case STATUS_CONTROL_C_EXIT: return W_EXITCODE(0, SIGINT);
    case 0xC0000409: return W_EXITCODE(0, SIGABRT); // a failed check of the C runtime, and its abort()
    default: break;
    }
    // Eight bits is what the rest of the server keeps. A larger code must not turn into a success.
    return W_EXITCODE(code > 255 ? 255 : (int)code, 0);
}

bool proc_reap(Proc *p, bool block) {
    Handles *h = p->os;
    if (!h) return true;
    if (WaitForSingleObject(h->process, block ? INFINITE : 0) == WAIT_TIMEOUT) return false;
    DWORD code = 1;
    GetExitCodeProcess(h->process, &code);
    p->status = status_of(code);
    p->reaped = true;
    return true;
}

// Ends what is in a job and waits until it is gone. Windows only begins that when told to: the job counts as empty
// before the last process has ended, and until then that one holds its files open.
static void end_job(HANDLE job, int sig) {
    constexpr DWORD MOST = MAXIMUM_WAIT_OBJECTS;
    ULONG_PTR space[1 + MOST]; // two counts, then the numbers
    JOBOBJECT_BASIC_PROCESS_ID_LIST *list = (JOBOBJECT_BASIC_PROCESS_ID_LIST *)space;
    int64_t deadline = mono_ms() + 5000; // for one that Windows cannot end
    do {
        HANDLE running[MOST];
        DWORD count = 0;
        list->NumberOfProcessIdsInList = 0;
        // With more than fit it fails, and lists those that do.
        QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, sizeof space, nullptr);
        for (DWORD i = 0; i < list->NumberOfProcessIdsInList && count < MOST; i++) {
            HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)list->ProcessIdList[i]);
            if (h) running[count++] = h;
        }
        TerminateJobObject(job, KILLED | (UINT)sig);
        if (count) WaitForMultipleObjects(count, running, TRUE, (DWORD)MAX(deadline - mono_ms(), 0));
        for (DWORD i = 0; i < count; i++) CloseHandle(running[i]);
    } while (list->NumberOfProcessIdsInList && mono_ms() < deadline); // it may have started another meanwhile
}

void proc_release(Proc *p) {
    Handles *h = p->os;
    if (!h) return;
    if (h->ends_with_us) end_job(h->job, SIGKILL);
    CloseHandle(h->process);
    if (h->job) CloseHandle(h->job);
    if (h->end >= 0) close(h->end);
    free(h);
    p->os = nullptr;
}

void proc_signal(Proc *p, int sig) {
    Handles *h = p->os;
    if (!h) return;
    if (p->own_group)
        end_job(h->job, sig);
    else if (!p->reaped)
        TerminateProcess(h->process, KILLED | (UINT)sig);
}

bool proc_group_alive(const Proc *p) {
    const Handles *h = p->os;
    if (!h) return false;
    if (!p->own_group) return !p->reaped;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info = {};
    return QueryInformationJobObject(h->job, JobObjectBasicAccountingInformation, &info, sizeof info, nullptr) &&
           info.ActiveProcesses > 0;
}

// ---- waiting for the end --------------------------------------------------------------------------------------------

typedef struct EndWatch {
    HANDLE process;
    int fd;
} EndWatch;

static void watch_end(void *arg) {
    EndWatch *w = arg;
    WaitForSingleObject(w->process, INFINITE);
    event_set(w->fd);
    close(w->fd);
    CloseHandle(w->process);
    free(w);
}

// One thread and one event for each process, however often it is waited for: a build looks twenty times a second.
int proc_end_fd(const Proc *p) {
    Handles *h = p->os;
    if (h && h->end >= 0) return dup(h->end);
    int fd = event_new();
    HANDLE copy;
    if (!h || !DuplicateHandle(GetCurrentProcess(), h->process, GetCurrentProcess(), &copy, 0, FALSE,
                               DUPLICATE_SAME_ACCESS)) {
        event_set(fd);
        return fd;
    }
    EndWatch *w = xmalloc(sizeof *w);
    *w = (EndWatch){.process = copy, .fd = dup(fd)}; // its own number: the others may be closed first
    thread_detach(thread_start("process-end", watch_end, w));
    h->end = fd;
    return dup(fd);
}

// ---- pipes ----------------------------------------------------------------------------------------------------------

typedef struct Pump {
    HANDLE pipe;
    int socket;
    bool to_child;
} Pump;

static void pump(void *arg) {
    Pump *p = arg;
    char *chunk = xmalloc(65536);
    for (;;) {
        DWORD n = 0;
        if (p->to_child) {
            ssize_t got = recv(p->socket, chunk, 65536, 0);
            if (got <= 0) break;
            size_t done = 0;
            while (done < (size_t)got && WriteFile(p->pipe, chunk + done, (DWORD)((size_t)got - done), &n, nullptr))
                done += n;
            if (done < (size_t)got) break; // the child does not read any more
        } else {
            if (!ReadFile(p->pipe, chunk, 65536, &n, nullptr)) break; // everyone who could write is gone
            ssize_t sent = 0;
            for (size_t done = 0; done < n; done += (size_t)sent)
                if ((sent = send(p->socket, chunk + done, n - done, 0)) <= 0) break;
            if (n && sent <= 0) break; // we have closed our end: the child is to learn that
        }
    }
    CloseHandle(p->pipe);
    close(p->socket);
    free(chunk);
    free(p);
}

// The child's end of a new pipe, and ours as a descriptor.
static bool pipe_to_child(bool to_child, HANDLE *theirs, int *ours) {
    int ends[2];
    HANDLE read_end, write_end;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0) return false;
    if (!CreatePipe(&read_end, &write_end, nullptr, 65536)) {
        px_fail(GetLastError());
        close(ends[0]);
        close(ends[1]);
        return false;
    }
    Pump *p = xmalloc(sizeof *p);
    *p = (Pump){.pipe = to_child ? write_end : read_end, .socket = ends[1], .to_child = to_child};
    *theirs = to_child ? read_end : write_end;
    *ours = ends[0];
    thread_detach(thread_start("pipe", pump, p));
    return true;
}

ssize_t write_pipe(int fd, const void *data, size_t len) { return write(fd, data, len); }

// ---- starting -------------------------------------------------------------------------------------------------------

// One argument, quoted so that the C runtime of the program reads back exactly this.
static void add_argument(Buf *b, Str arg) {
    if (b->len) buf_char(b, ' ');
    // Quoted unless it surely means nothing to anybody: some programs look for the files of an unquoted pattern, and
    // those of MSYS2 and Cygwin read braces, "~" and "@" as well.
    bool plain = arg.len > 0;
    for (size_t i = 0; i < arg.len; i++) {
        unsigned char c = (unsigned char)arg.ptr[i];
        if (!isalnum(c) && !(c && strchr("-_./\\:=,+", c))) plain = false;
    }
    if (plain) {
        buf_str(b, arg);
        return;
    }
    buf_char(b, '"');
    size_t slashes = 0;
    for (size_t i = 0; i <= arg.len; i++) {
        char c = i < arg.len ? arg.ptr[i] : '"';
        if (i < arg.len && c == '\\') {
            slashes++;
            continue;
        }
        // Backslashes count double before a quote, and only there.
        for (size_t k = 0; k < (c == '"' ? 2 * slashes : slashes); k++) buf_char(b, '\\');
        slashes = 0;
        if (i < arg.len && c == '"') buf_char(b, '\\');
        if (i < arg.len) buf_char(b, c);
    }
    buf_char(b, '"');
}

static wchar_t *command_line(Arena *a, const StrList *argv) {
    Buf b = {};
    // The program's own name is quoted by simpler rules: it cannot hold a quote.
    buf_fmt(&b, "\"%.*s\"", STR_ARG(argv->items[0]));
    for (size_t i = 1; i < argv->len; i++) add_argument(&b, argv->items[i]);
    return px_wide(str_c(a, buf_take(&b, a)));
}

// "NAME=value" one after the other, ended by an empty one, in UTF-16.
static wchar_t *environment_block(Arena *a, const StrMap *env) {
    static const char *const needed[] = {"SystemRoot", "SystemDrive"}; // without these hardly any program starts
    StrMap all = {};
    list_for(StrPair, pair, env) list_push(a, &all, *pair);
    for (size_t i = 0; i < COUNT_OF(needed); i++) {
        bool given = false;
        list_for(StrPair, pair, env) given = given || str_eq_nocase(pair->key, str_from(needed[i]));
        if (!given && str_is_some(env_get(needed[i])))
            list_push(a, &all, (StrPair){str_from(needed[i]), env_get(needed[i])});
    }
    size_t cap = 2;
    list_for(StrPair, pair, &all) cap += pair->key.len + pair->value.len + 2;
    wchar_t *block = xmalloc(cap * sizeof *block);
    size_t at = 0;
    list_for(StrPair, pair, &all) {
        wchar_t *line = px_wide(str_c(a, str_fmt(a, "%.*s=%.*s", STR_ARG(pair->key), STR_ARG(pair->value))));
        if (!line) continue; // not UTF-8: Windows could not hold it
        size_t len = wcslen(line) + 1;
        memcpy(block + at, line, len * sizeof *block);
        at += len;
        free(line);
    }
    return block; // the rest is zero
}

static bool is_batch(Str path) {
    Str ext = path_ext(path);
    return str_is_some(ext) && (str_eq_nocase(ext, S("bat")) || str_eq_nocase(ext, S("cmd")));
}

// The standard streams of the child, as handles it inherits.
static bool stream(int wanted, int i, HANDLE *theirs, int *ours) {
    HANDLE h = INVALID_HANDLE_VALUE;
    if (wanted == FD_PIPE) {
        if (!pipe_to_child(i == 0, &h, ours)) return false;
        if (SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
            *theirs = h;
            return true;
        }
        px_fail(GetLastError());
        CloseHandle(h);
        return false;
    }
    int fd = wanted == FD_INHERIT ? i : wanted == FD_NULL ? open("/dev/null", O_RDWR) : wanted;
    PxFile *f = px_fd_get(fd);
    bool ok = f && f->kind != PX_SOCKET;
    if (f && !ok) errno = EINVAL; // hardly any program can use a socket there
    if (ok &&
        !DuplicateHandle(GetCurrentProcess(), f->handle, GetCurrentProcess(), theirs, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        px_fail(GetLastError());
        ok = false;
    }
    if (f) px_file_put(f);
    if (wanted == FD_NULL && fd >= 0) close(fd);
    return ok;
}

// The job of a group has a name, so that another process of ours can end the group too.
static void job_name(DWORD pid, wchar_t name[static 64]) { swprintf(name, 64, L"Local\\physical-group-%lu", pid); }

static HANDLE job_for(const PROCESS_INFORMATION *child, bool die_with_parent) {
    wchar_t name[64];
    job_name(child->dwProcessId, name);
    HANDLE job = CreateJobObjectW(nullptr, name);
    // Left from a process that had the number before.
    if (job && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(job);
        job = CreateJobObjectW(nullptr, nullptr);
    }
    if (!job) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK; // for ProcSpec.outlives
    // Only we have the job's handle, and it closes with us however we end.
    if (die_with_parent) limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) &&
        AssignProcessToJobObject(job, child->hProcess))
        return job;
    DWORD e = GetLastError();
    CloseHandle(job);
    SetLastError(e);
    return nullptr;
}

static DWORD create(const wchar_t *program, wchar_t *line, wchar_t *env, const wchar_t *cwd, HANDLE streams[3],
                    bool window, bool outlives, PROCESS_INFORMATION *child) {
    // Exactly these three are inherited, whatever other threads have open.
    alignas(16) char space[256];
    SIZE_T size = sizeof space;
    LPPROC_THREAD_ATTRIBUTE_LIST list = (LPPROC_THREAD_ATTRIBUTE_LIST)space;
    if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) return GetLastError();
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, streams, 3 * sizeof *streams, nullptr,
                              nullptr);
    STARTUPINFOEXW info = {.StartupInfo = {.cb = sizeof info,
                                           .dwFlags = STARTF_USESTDHANDLES,
                                           .hStdInput = streams[0],
                                           .hStdOutput = streams[1],
                                           .hStdError = streams[2]},
                           .lpAttributeList = list};
    DWORD flags =
        CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | (window ? 0 : CREATE_NO_WINDOW);
    // Out of the job we are in, unless whoever made that job does not allow it.
    DWORD e = ERROR_ACCESS_DENIED;
    for (int out = outlives ? 1 : 0; e == ERROR_ACCESS_DENIED && out >= 0; out--)
        e = CreateProcessW(program, line, nullptr, nullptr, TRUE, flags | (out ? CREATE_BREAKAWAY_FROM_JOB : 0), env,
                           cwd, &info.StartupInfo, child)
                ? 0
                : GetLastError();
    DeleteProcThreadAttributeList(list);
    return e;
}

bool proc_start(Arena *a, const ProcSpec *spec, Proc *out, Err *err) {
    *out = (Proc){.pid = -1, .in = -1, .out = -1, .err = -1, .own_group = spec->own_group, .reaped = true};
    if (!proc_check(a, spec, err)) return false;
    Str name = path_from_outside(a, spec->argv.items[0]);
    Str search = spec->env ? strmap_get(spec->env, S("PATH")) : env_get("PATH");
    Str found = find_program(a, name, str_is_some(search) ? search : S(""));
    if (!str_is_some(found)) return proc_not_started(a, spec, ENOENT, false, err);
    // cmd.exe would read the arguments once more, by rules under which text can become a command.
    if (is_batch(found)) return proc_not_started(a, spec, ENOEXEC, false, err);
    if (str_is_some(spec->cwd) && !dir_exists(spec->cwd)) return proc_not_started(a, spec, ENOENT, true, err);

    // Children take this over: one that crashes ends, as elsewhere, and no window asks anybody about it.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    const int wanted[3] = {spec->in, spec->out, spec->err};
    HANDLE streams[3] = {};
    int ours[3] = {-1, -1, -1}, errnum = 0;
    for (int i = 0; i < 3 && !errnum; i++)
        if (!stream(wanted[i], i, &streams[i], &ours[i])) errnum = errno;

    PROCESS_INFORMATION child = {};
    HANDLE job = nullptr;
    if (!errnum) {
        // Neither can be longer than 260 characters for every program, so they go without the long-path prefix.
        wchar_t *program = px_wide(str_c(a, str_replace(a, found, S("/"), S("\\")))),
                *line = command_line(a, &spec->argv);
        wchar_t *cwd = str_is_some(spec->cwd) ? px_wide(str_c(a, str_replace(a, spec->cwd, S("/"), S("\\")))) : nullptr;
        wchar_t *env = spec->env ? environment_block(a, spec->env) : nullptr;
        bool window = spec->in == FD_INHERIT || spec->out == FD_INHERIT;
        DWORD e = program && line ? create(program, line, env, cwd, streams, window, spec->outlives, &child)
                                  : ERROR_INVALID_PARAMETER;
        free(program);
        free(line);
        free(cwd);
        free(env);
        if (!e && (spec->own_group || spec->die_with_parent)) {
            job = job_for(&child, spec->die_with_parent);
            if (!job) {
                e = GetLastError();
                TerminateProcess(child.hProcess, KILLED | SIGKILL);
                CloseHandle(child.hProcess);
                CloseHandle(child.hThread);
            }
        }
        if (e) errnum = px_errno_of(e);
    }
    for (int i = 0; i < 3; i++)
        if (streams[i]) CloseHandle(streams[i]);
    if (errnum) {
        for (int i = 0; i < 3; i++)
            if (ours[i] >= 0) close(ours[i]);
        return proc_not_started(a, spec, errnum, false, err);
    }
    ResumeThread(child.hThread);
    CloseHandle(child.hThread);
    Handles *h = xmalloc(sizeof *h);
    *h = (Handles){.process = child.hProcess, .job = job, .end = -1, .ends_with_us = spec->die_with_parent};
    *out = (Proc){.pid = (pid_t)child.dwProcessId,
                  .in = ours[0],
                  .out = ours[1],
                  .err = ours[2],
                  .own_group = spec->own_group,
                  .os = h};
    return true;
}

// ---- processes of others --------------------------------------------------------------------------------------------

static uint64_t started_at(HANDLE process) {
    FILETIME made, ended, kernel, user;
    if (!GetProcessTimes(process, &made, &ended, &kernel, &user)) return 0;
    return (uint64_t)made.dwHighDateTime << 32U | made.dwLowDateTime;
}

bool proc_alive(uint32_t pid, uint64_t *start) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    *start = started_at(h);
    bool alive = *start && WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}

// Ends a process and what it started, found by their parents' numbers: for a group whose job nobody has open any more.
// A child is younger than its parent; one that is older belongs to an earlier process of the same number.
static void end_tree(uint32_t pid, UINT code, int depth) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid);
    if (!h) return;
    uint64_t start = started_at(h);
    HANDLE all = depth < 32 ? CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0) : INVALID_HANDLE_VALUE;
    TerminateProcess(h, code);
    CloseHandle(h);
    if (all == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W entry = {.dwSize = sizeof entry};
    for (BOOL more = Process32FirstW(all, &entry); more; more = Process32NextW(all, &entry)) {
        uint64_t child_start;
        if (entry.th32ParentProcessID == pid && entry.th32ProcessID != pid &&
            proc_alive(entry.th32ProcessID, &child_start) && child_start >= start)
            end_tree(entry.th32ProcessID, code, depth + 1);
    }
    CloseHandle(all);
}

// ---- signals --------------------------------------------------------------------------------------------------------

static void (*_Atomic on_int)(int), (*_Atomic on_term)(int);

static void end_name(uint32_t pid, wchar_t name[static 64]) { _snwprintf(name, 64, L"Local\\physical-end-%u", pid); }

static BOOL WINAPI console_event(DWORD what) {
    bool interrupt = what == CTRL_C_EVENT || what == CTRL_BREAK_EVENT;
    void (*fn)(int) = interrupt ? on_int : on_term;
    if (!fn) return FALSE;
    fn(interrupt ? SIGINT : SIGTERM);
    // The console is going away, and Windows ends the process as soon as this returns: the main thread gets the seconds
    // Windows allows.
    if (!interrupt) Sleep(INFINITE);
    return TRUE;
}

static unsigned __stdcall wait_for_end(void *event) {
    for (;;) {
        WaitForSingleObject(event, INFINITE);
        on_term(SIGTERM);
    }
}

// A console has Ctrl-C and closing. Another process asks through an event with this one's number in its name: Windows
// has no other way to ask a program without windows to end.
void catch_signal(int sig, void (*fn)(int sig)) {
    static bool listens;
    if (sig == SIGINT) {
        on_int = fn;
    } else if (!atomic_exchange(&on_term, fn)) {
        wchar_t name[64];
        end_name(GetCurrentProcessId(), name);
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, name);
        uintptr_t thread = event ? _beginthreadex(nullptr, 0, wait_for_end, event, 0, nullptr) : 0;
        if (thread) CloseHandle((HANDLE)thread);
    }
    if (!listens) SetConsoleCtrlHandler(console_event, TRUE);
    listens = true;
}

void proc_signal_pid(uint32_t pid, int sig) {
    if (!pid) return;
    UINT code = KILLED | (UINT)sig;
    wchar_t name[64];
    if (sig == SIGTERM) {
        end_name(pid, name);
        HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        if (event) {
            SetEvent(event);
            CloseHandle(event);
            return;
        }
    }
    job_name(pid, name);
    HANDLE job = OpenJobObjectW(JOB_OBJECT_TERMINATE, FALSE, name);
    if (job) {
        TerminateJobObject(job, code);
        CloseHandle(job);
    } else {
        end_tree(pid, code, 0);
    }
}
