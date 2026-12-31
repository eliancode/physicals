// How Windows runs the server: `physical-serverw keep-running`, started when the person logs in. It runs the server and
// starts it again when it fails, which Windows does by itself only for services of the whole computer. physical-serverw
// is the same program without a console window.
#include "win/win.h"
// clang-format off: win.h has to come before anything that includes <windows.h>
#include "server/install.h"
// clang-format on
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/file.h>
#include <unistd.h>

#define WINDOWLESS "physical-serverw.exe"
#define RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define RUN_NAME L"Physical tools"

enum { AGAIN_MS = 5000, STARTED_MS = 10000, OLD_FILES = 10 };

// ---- the programs ---------------------------------------------------------------------------------------------------

Str service_programs(Arena *a) {
    Str local = env_get("LOCALAPPDATA");
    local = local.len ? path_from_outside(a, local) : path_join(a, home_dir(a), S("AppData/Local"));
    return path_join(a, local, S("Programs/physical-tools"));
}

// Our programs, the libraries physical-cad brings, and what a part is linked with. The names end in .old and a digit
// when an earlier install put them aside.
bool service_is_program(Str name) {
    static const char *const ends[] = {".dll", ".lib"};
    if (name.len > 5 && str_eq(str_sub(name, name.len - 5, name.len - 1), S(".old"))) return true;
    if (str_starts(name, S("physical-")) && str_ends(name, S(".exe"))) return true;
    for (size_t i = 0; i < COUNT_OF(ends); i++)
        if (name.len > 4 && str_eq_nocase(str_from_pos(name, name.len - 4), str_from(ends[i]))) return true;
    return false;
}

// A program that runs cannot be written or deleted, only renamed. It is deleted by the next install.
bool service_place(Arena *a, Str from, Str to, Err *err) {
    Str data;
    if (!file_read(a, from, 1U << 30U, &data, err)) return false;
    Str aside = STR_NONE;
    for (int i = 0; i < OLD_FILES; i++) {
        Str old = str_fmt(a, "%.*s.old%d", STR_ARG(to), i);
        if (remove_tree(a, old, nullptr)) aside = old;
    }
    if (file_exists(to) && !remove_tree(a, to, nullptr) &&
        (!str_is_some(aside) || rename(str_c(a, to), str_c(a, aside)) != 0))
        return fail(a, err, errno, "cannot replace %.*s", STR_ARG(to));
    return file_write_atomic(a, to, data, 0755, err);
}

bool service_remove(Arena *a, Str path, Err *err) {
    if (remove_tree(a, path, err)) return true;
    // This very program. Windows cleans the folder for temporary files now and then.
    Str away = path_join(a, temp_root(a), str_fmt(a, "physical-tools-removed-%.*s.exe", STR_ARG(uuid4(a))));
    if (rename(str_c(a, path), str_c(a, away)) != 0) return false;
    setup_say("%.*s still runs: moved to %.*s", STR_ARG(path_name(path)), STR_ARG(away));
    return true;
}

// ---- starting at login ----------------------------------------------------------------------------------------------

static bool registered(void) {
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, RUN_NAME, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) ==
           ERROR_SUCCESS;
}

static bool registry_failed(Arena *a, Err *err, const char *what, LSTATUS error) {
    return fail(a, err, 0, "cannot %s the entry that starts the server at login: error %ld", what, (long)error);
}

bool service_enable(Arena *a, const Setup *s, Err *err) {
    Str program = path_join(a, path_dir(s->server), S(WINDOWLESS));
    program = str_replace(a, program, S("/"), S("\\"));
    wchar_t *command = px_wide(str_c(a, str_fmt(a, "\"%.*s\" keep-running", STR_ARG(program))));
    if (!command) return fail(a, err, EILSEQ, "the path of the program is not text");
    LSTATUS error = RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, RUN_NAME, REG_SZ, command,
                                    (DWORD)((wcslen(command) + 1) * sizeof *command));
    free(command);
    return error == ERROR_SUCCESS || registry_failed(a, err, "write", error);
}

bool service_disable(Arena *a, const Setup *s, Err *err) {
    if (!service_stop(a, s, err)) return false;
    LSTATUS error = RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, RUN_NAME);
    return error == ERROR_SUCCESS || error == ERROR_FILE_NOT_FOUND || registry_failed(a, err, "delete", error);
}

// ---- the one that runs ----------------------------------------------------------------------------------------------

static Str pid_file(Arena *a, const Setup *s) { return path_join(a, s->data, S("service.pid")); }

// Its process number, or 0. The start time tells it from a later process of the same number.
static uint32_t keeper(Arena *a, const Setup *s) {
    Str text = S(""), pid = S(""), start = S("");
    uint64_t number, began, now;
    if (!file_read(a, pid_file(a, s), 100, &text, nullptr)) return 0;
    if (!str_next_word(&text, &pid) || !str_next_word(&text, &start)) return 0;
    if (!str_to_u64(pid, &number) || number > UINT32_MAX || !str_to_u64(start, &began)) return 0;
    return proc_alive((uint32_t)number, &now) && now == began ? (uint32_t)number : 0;
}

ServiceState service_state(Arena *a, const Setup *s) {
    if (keeper(a, s)) return STATE_RUNNING;
    return registered() ? STATE_STOPPED : STATE_NOT_ENABLED;
}

bool service_start(Arena *a, const Setup *s, Err *err) {
    if (keeper(a, s)) return true;
    ProcSpec spec = {
        .cwd = s->home, .in = FD_NULL, .out = FD_NULL, .err = FD_NULL, .own_group = true, .outlives = true};
    list_push(a, &spec.argv, path_join(a, path_dir(s->server), S(WINDOWLESS)));
    list_push(a, &spec.argv, S("keep-running"));
    Proc p;
    if (!proc_start(a, &spec, &p, err)) return false;
    for (int64_t until = mono_ms() + STARTED_MS; mono_ms() < until; sleep_ms(50)) {
        if (keeper(a, s)) return true; // `p` is left alone: it goes on when this program ends
        if (proc_wait(&p, 0, nullptr)) break;
    }
    return fail(a, err, 0, "the server did not start: its log is %.*s", STR_ARG(s->log));
}

bool service_stop(Arena *a, const Setup *s, Err *err) {
    uint32_t pid = keeper(a, s);
    if (!pid) return true;
    proc_signal_pid(pid, SIGTERM);
    for (int64_t until = mono_ms() + SERVICE_STOP_MS; mono_ms() < until; sleep_ms(100)) {
        Arena *t = arena_new();
        bool gone = keeper(t, s) != pid;
        arena_free(t);
        if (gone) return true;
    }
    return fail(a, err, 0, "the server did not end");
}

// ---- keep-running ---------------------------------------------------------------------------------------------------

static Cancel *asked_to_end;
static void on_end(int sig) { cancel_fire(asked_to_end); } // on a thread of its own

[[gnu::format(printf, 3, 4)]] static void note(Arena *a, const Setup *s, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    Str text = str_vfmt(a, fmt, args);
    va_end(args);
    file_append(a, s->log,
                str_fmt(a, "%.*s service: %.*s\n", STR_ARG(time_rfc3339_z(a, now_ms(), true)), STR_ARG(text)), nullptr);
}

// Runs the server once. False when it is not to be started again.
static bool run_server(Arena *a, const Setup *s) {
    ProcSpec spec = {
        .cwd = STR_NONE, .in = FD_NULL, .out = FD_NULL, .err = FD_NULL, .own_group = true, .die_with_parent = true};
    list_push(a, &spec.argv, self_exe(a));
    list_push(a, &spec.argv, S("run"));
    list_push(a, &spec.argv, S("--log-file"));
    list_push(a, &spec.argv, s->log);
    Proc p;
    Err err = {};
    if (!proc_start(a, &spec, &p, &err)) {
        note(a, s, "the server cannot be started: %.*s", STR_ARG(err.msg));
        return true;
    }
    if (!proc_wait(&p, -1, asked_to_end)) {
        proc_signal_pid((uint32_t)p.pid, SIGTERM); // it finishes a print start that is being sent
        proc_wait(&p, SERVICE_STOP_MS, nullptr);
    }
    int status = p.reaped ? p.status : -1;
    proc_close(&p);
    if (cancel_fired(asked_to_end) || status == 0) return false;
    note(a, s, "the server ended with status %d and is started again", status);
    return true;
}

int command_keep_running(void) {
    Arena *a = arena_new();
    Setup s = setup_places(a, self_exe(a));
    Err err = {};
    uint64_t start = 0;
    uint32_t pid = (uint32_t)getpid();
    asked_to_end = cancel_new();
    int only = -1;
    if (make_dirs(a, s.data, 0777, &err))
        only = open(str_c(a, path_join(a, s.data, S("service.lock"))), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (only < 0 || flock(only, LOCK_EX | LOCK_NB) != 0) return 1; // another one runs
    catch_signal(SIGTERM, on_end);
    catch_signal(SIGINT, on_end);
    proc_alive(pid, &start);
    if (!file_write_atomic(a, pid_file(a, &s), str_fmt(a, "%u %llu\n", pid, (unsigned long long)start), 0644, &err)) {
        note(a, &s, "%.*s", STR_ARG(err.msg));
        return 1;
    }
    for (bool again = true; again;) {
        Arena *t = arena_new();
        again = run_server(t, &s) && !cancel_wait(asked_to_end, AGAIN_MS);
        arena_free(t);
    }
    remove_tree(a, pid_file(a, &s), nullptr);
    close(only);
    arena_free(a);
    return 0;
}
