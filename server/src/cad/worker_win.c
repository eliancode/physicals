// The working process on Windows, which has no fork: this program again, with the same command line and a folder in the
// environment. In the folder are the compiled part, the files both sides use and the memory they share. See worker.h.
#include "win/win.h"
// clang-format off: win.h has to come before anything that includes <windows.h>
#include "cad/worker.h"
// clang-format on
#include <fcntl.h>
#include <psapi.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#define FOLDER "PHYSICAL_CAD_WORKER"

static bool map_progress(Arena *a, Str folder) {
    wchar_t *path = px_wide_path(str_c(a, path_join(a, folder, S("progress"))));
    HANDLE file = path ? CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_ALWAYS, 0, nullptr)
                       : INVALID_HANDLE_VALUE;
    free(path);
    if (file == INVALID_HANDLE_VALUE) return false;
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, sizeof *progress, nullptr);
    progress = mapping ? MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *progress) : nullptr;
    if (mapping) CloseHandle(mapping);
    CloseHandle(file);
    return progress != nullptr;
}

static bool open_files(Arena *a, Str folder, Work *w) {
    int *const files[] = {&w->answer, &w->printed, &w->noise};
    static const char *const names[] = {"answer", "printed", "noise"};
    bool ok = true;
    // Appending: several descriptors with positions of their own write to them.
    for (size_t i = 0; i < COUNT_OF(files); i++) {
        *files[i] =
            open(str_c(a, path_join(a, folder, str_from(names[i]))), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        ok = ok && *files[i] >= 0;
    }
    return ok;
}

// ---- in the working process -----------------------------------------------------------------------------------------

// A signal handler here is a function that abort() calls, in the thread that aborted: it may call what others may.
// NOLINTBEGIN(bugprone-signal-handler)

[[noreturn]] void work_exit(int code) {
    TerminateProcess(GetCurrentProcess(), (UINT)code); // ExitProcess would still run every library's ending
    for (;;) Sleep(INFINITE);
}

// In place of the C library's, for this program and for the part, which gets them from here. The real ones stop all
// other threads and then let every library run its ending. One that OpenCASCADE brings along, libsrt, takes a lock
// there: when a stopped thread had it, the process never ends.
void exit(int code) {
    if (progress) progress->exited = !progress->answered;
    fflush(nullptr);
    work_exit(code);
}
void _exit(int code) { work_exit(code); }
// By name: what the linker exports as "all symbols" leaves these two out, and the part would use the real ones.
__asm__(".section .drectve\n\t.ascii \" -export:exit -export:_exit\"\n\t.text");

bool work_resume(Arena *a, CadJob *job, Work *w) {
    Str folder = str_dup(a, env_get(FOLDER));
    if (!str_is_some(folder) || !folder.len) return false;
    unsetenv(FOLDER);
    *w = (Work){.folder = folder, .pid = -1};
    if (!open_files(a, folder, w) || !map_progress(a, folder)) work_exit(1);
    if (job->command == CAD_BUILD) job->library = path_join(a, folder, S("part.dll"));
    Str warnings, line;
    Err err = {};
    if (file_read(a, path_join(a, folder, S("warnings")), 1 << 20, &warnings, &err))
        while (str_next_line(&warnings, &line)) list_push(a, &job->warnings, line);
    return true;
}

void work_printing(const Work *w, bool on) { dup2(on ? w->printed : w->noise, 1); }

// 1: the part, -1: this program or the kernel, 0: a library either of them may have called.
static int module_of(const void *address) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, address,
                       &module);
    if (!module) return 0;
    if (module == GetModuleHandleW(nullptr)) return -1;
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    const wchar_t *name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    if (_wcsicmp(name, L"part.dll") == 0) return 1;
    return _wcsnicmp(name, L"libTK", 5) == 0 || _wcsnicmp(name, L"TK", 2) == 0 ? -1 : 0;
}

// Whoever of the two is nearest on the stack: a crash in memcpy() or abort() is the caller's.
static bool in_part(CONTEXT context) {
    for (int depth = 0; depth < 64; depth++) {
#ifdef __aarch64__
        DWORD64 *pc = &context.Pc;
#else
        DWORD64 *pc = &context.Rip;
#endif
        if (!*pc) return false;
        int here = module_of((const void *)(uintptr_t)*pc); // NOLINT(performance-no-int-to-ptr)
        if (here) return here > 0;
        DWORD64 base = 0, frame = 0;
        void *data = nullptr;
        RUNTIME_FUNCTION *function = RtlLookupFunctionEntry(*pc, &base, nullptr);
        if (function) {
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, *pc, function, &context, &data, &frame, nullptr);
        } else { // a function that calls nothing keeps no record: the return address is on top
#ifdef __aarch64__
            if (context.Pc == context.Lr) return false;
            context.Pc = context.Lr;
#else
            context.Rip = *(const DWORD64 *)(uintptr_t)context.Rsp; // NOLINT(performance-no-int-to-ptr)
            context.Rsp += 8;
#endif
        }
    }
    return false;
}

// Before anything looks for a handler up the stack, which would need more of what has just run out.
static LONG WINAPI on_overflow(EXCEPTION_POINTERS *crash) {
    if (crash->ExceptionRecord->ExceptionCode != EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH;
    progress->signal = SIGSEGV;
    progress->overflow = progress->in_part = true;
    work_exit(128 + SIGSEGV);
}

static LONG WINAPI on_crash(EXCEPTION_POINTERS *crash) {
    DWORD code = crash->ExceptionRecord->ExceptionCode;
    int signal_number = SIGSEGV;
    if (code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_PRIV_INSTRUCTION) signal_number = SIGILL;
    if (code == EXCEPTION_BREAKPOINT) signal_number = SIGTRAP;
    if (code >= EXCEPTION_FLT_DENORMAL_OPERAND && code <= EXCEPTION_INT_OVERFLOW) signal_number = SIGFPE;
    progress->signal = signal_number;
    progress->in_part = in_part(*crash->ContextRecord);
    work_exit(128 + signal_number);
}

static void on_abort(int signal_number) {
    CONTEXT here;
    RtlCaptureContext(&here);
    // Past this handler, which is ours, and so would be the answer.
    progress->signal = signal_number;
    void *frames[64];
    USHORT count = CaptureStackBackTrace(1, 64, frames, nullptr);
    for (USHORT i = 0; i < count; i++) {
        int module = module_of(frames[i]);
        if (!module) continue;
        progress->in_part = module > 0;
        break;
    }
    work_exit(128 + signal_number);
}

// NOLINTEND(bugprone-signal-handler)

// The process that waits looks at our memory twenty times a second and stops us with a message. This is for what gets
// past it: Windows gives nothing beyond this, so a part can never use up the computer's memory.
static void limit_memory(size_t most) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {.ProcessMemoryLimit = most};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    HANDLE job = CreateJobObjectW(nullptr, nullptr); // open for as long as we run
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
        !AssignProcessToJobObject(job, GetCurrentProcess()))
        fprintf(stderr, "no limit for memory: error %lu\n", GetLastError());
}

void work_guard(const Work *w, Str library, size_t most_memory) {
    dup2(w->noise, 1);
    dup2(w->noise, 2);
    setvbuf(stderr, nullptr, _IONBF, 0);
    limit_memory(most_memory + most_memory / 4);
    ULONG room = 64 * 1024; // for the handler, when the stack is what ran out
    SetThreadStackGuarantee(&room);
    AddVectoredExceptionHandler(1, on_overflow);
    SetUnhandledExceptionFilter(on_crash);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, on_abort);
}

// ---- in the process that waits --------------------------------------------------------------------------------------

size_t computer_memory(void) {
    MEMORYSTATUSEX all = {.dwLength = sizeof all};
    return GlobalMemoryStatusEx(&all) ? all.ullTotalPhys : 0;
}

bool work_start(Arena *a, const CadJob *job, Str folder, int channel, Work *w, void (*work)(const CadJob *, Work *)) {
    *w = (Work){.folder = str_is_some(folder) ? folder : temp_dir(a, "physical-cad-"), .pid = -1};
    if (!open_files(a, w->folder, w) || !map_progress(a, w->folder)) return false;
    Err err = {};
    if (job->warnings.len) {
        Str all = str_join(a, job->warnings.items, job->warnings.len, S("\n"));
        if (!file_write(a, path_join(a, w->folder, S("warnings")), all, 0600, &err)) return false;
    }
    ProcSpec spec = {.in = FD_NULL, .out = w->noise, .err = w->noise, .own_group = true, .die_with_parent = true};
    // The command line as this process got it.
    for (int i = 0; i < __argc; i++) list_push(a, &spec.argv, i ? str_from(__argv[i]) : self_exe(a));
    StrMap *env = env_all(a);
    strmap_set(a, env, S(FOLDER), w->folder);
    spec.env = env;
    if (!proc_start(a, &spec, &w->proc, &err)) {
        errno = err.kind;
        return false;
    }
    w->pid = w->proc.pid;
    return true;
}

static size_t memory_of(pid_t pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, (DWORD)pid);
    if (!h) return 0;
    PROCESS_MEMORY_COUNTERS_EX used = {.cb = sizeof used};
    bool known = K32GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&used, sizeof used);
    CloseHandle(h);
    return known ? used.PrivateUsage : 0;
}

Ended work_wait(Work *w, int64_t deadline, size_t most_memory, int *status) {
    Ended ended = ENDED;
    while (!proc_wait(&w->proc, MAX(MIN(deadline - mono_ms(), 50), 0), nullptr)) {
        bool late = mono_ms() >= deadline;
        if (!late && lseek(w->printed, 0, SEEK_END) > MOST_PRINTED) { // Windows has no limit for a file
            progress->signal = SIGXFSZ;
        } else if (!late && memory_of(w->pid) <= most_memory) {
            continue;
        } else {
            ended = late ? OUT_OF_TIME : OUT_OF_MEMORY;
        }
        proc_signal(&w->proc, SIGKILL);
        proc_wait(&w->proc, -1, nullptr);
        break;
    }
    *status = w->proc.status;
    return ended;
}

void work_end(Arena *a, Work *w) {
    proc_close(&w->proc); // and what is left in its job
    close(w->answer);
    close(w->printed);
    close(w->noise);
    UnmapViewOfFile(progress);
    progress = nullptr;
    Err err = {};
    remove_tree(a, w->folder, &err); // cad_main's own folder is empty then, which is fine
}
