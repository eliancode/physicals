// Every error text of the simulation manager. Each says what happened and the next call to make.
#include "sims/internal.h"

bool sim_err_is_failure(int kind) {
    switch ((SimErr)kind) {
    case SIM_OTHER:
    case SIM_CHECK_FAILED:
    case SIM_RESOLVE:
    case SIM_DOWNLOAD:
    case SIM_PYPI:
    case SIM_BUILD:
    case SIM_CATALOG:
    case SIM_DATA:
    case SIM_IO: return true;
    default: return false;
    }
}

// Not through fail(): a text may hold bytes (a program's output) that "%.*s" would cut at a NUL.
static bool put(Err *err, SimErr kind, Str msg) {
    if (err) *err = (Err){kind, msg};
    return false;
}

static Str commas(Arena *a, const StrList *l) { return str_join(a, l->items, l->len, S(", ")); }

bool err_unknown_simulator(Arena *a, Err *err, Str id, const Catalog *c) {
    StrList known = {};
    list_for(Simulator, s, &c->entries) list_push(a, &known, s->id);
    Str list = commas(a, &known);
    return put(err, SIM_UNKNOWN,
               str_fmt(a,
                       "`%.*s` is not in the simulator catalog. Known simulators: %.*s. Call `list_simulators` to "
                       "see them with their status.",
                       STR_ARG(id), STR_ARG(list)));
}

bool err_not_installed(Arena *a, Err *err, Str id, uint64_t approx_size_mb) {
    return put(err, SIM_NOT_INSTALLED,
               str_fmt(a,
                       "`%.*s` is not installed. Install it with `install_simulator {\"simulator\":\"%.*s\"}` (about "
                       "%llu MB) or `physical-server sim install %.*s`, then run again.",
                       STR_ARG(id), STR_ARG(id), (unsigned long long)approx_size_mb, STR_ARG(id)));
}

bool err_broken(Arena *a, Err *err, Str id, Str reason) {
    return put(err, SIM_BROKEN,
               str_fmt(a,
                       "`%.*s` is broken: %.*s. Reinstall it with `install_simulator "
                       "{\"simulator\":\"%.*s\",\"force\":true}`.",
                       STR_ARG(id), STR_ARG(reason), STR_ARG(id)));
}

bool err_busy(Arena *a, Err *err, Str id, Str what) {
    return put(err, SIM_BUSY, str_fmt(a, "`%.*s` is %.*s.", STR_ARG(id), STR_ARG(what)));
}

bool err_no_disk(Arena *a, Err *err, uint64_t needed_mb, uint64_t free_mb) {
    return put(err, SIM_NO_DISK,
               str_fmt(a,
                       "Not enough disk space: the install needs %llu MB free (twice the simulator's size) and the "
                       "disk holding the store has %llu MB free. Free disk space, or point `[sims] dir` in "
                       "server.toml at a bigger disk, then install again.",
                       (unsigned long long)needed_mb, (unsigned long long)free_mb));
}

bool err_platform(Arena *a, Err *err, Str id, Str platform, const StrList *supported) {
    Str list = commas(a, supported);
    return put(err, SIM_PLATFORM,
               str_fmt(a,
                       "This machine (%.*s) cannot run `%.*s`. It supports: %.*s. Pick a simulator that lists this "
                       "platform.",
                       STR_ARG(platform), STR_ARG(id), STR_ARG(list)));
}

bool err_already_installed(Arena *a, Err *err, Str id) {
    return put(err, SIM_ALREADY_INSTALLED,
               str_fmt(a,
                       "`%.*s` is already installed. Run it with `run_simulation`, or reinstall with "
                       "`install_simulator` and `force` set to true.",
                       STR_ARG(id)));
}

bool err_check_failed(Arena *a, Err *err, Str id, Str output) {
    Str parts[] = {S("The smoke check of `"),
                   id,
                   S("` failed, so the install did not complete and `"),
                   id,
                   S("` is broken. Last lines of the check output:\n"),
                   output,
                   S("\nReinstall with `install_simulator` and `force` set to true after the cause is fixed.")};
    return put(err, SIM_CHECK_FAILED, str_join(a, parts, COUNT_OF(parts), S("")));
}

static bool around(Arena *a, Err *err, SimErr kind, const char *before, Str detail, const char *after) {
    Str parts[] = {str_from(before), detail, str_from(after)};
    return put(err, kind, str_join(a, parts, COUNT_OF(parts), S("")));
}

bool err_resolve(Arena *a, Err *err, Str detail) {
    return around(a, err, SIM_RESOLVE, "Solving the conda environment failed: ", detail,
                  ". Check the specs in the simulator's catalog file.");
}

bool err_download(Arena *a, Err *err, Str detail) {
    return around(a, err, SIM_DOWNLOAD, "Fetching or linking the packages failed: ", detail,
                  ". Run `install_simulator` again; downloads already made are kept in the cache.");
}

bool err_pypi(Arena *a, Err *err, Str detail) {
    return around(a, err, SIM_PYPI, "Installing the PyPI packages failed: ", detail,
                  ". Fix the entry's `pypi` or `specs` and install again.");
}

bool err_build(Arena *a, Err *err, Str id, size_t step, Str command, Str tail, Str log) {
    Str head = str_fmt(a, "Building `%.*s` from source failed at step %zu (`", STR_ARG(id), step);
    Str parts[] = {head, command, S("`). Last lines of the build log:\n"), tail, S("\nThe whole log is in "),
                   log,  S(".")};
    return put(err, SIM_BUILD, str_join(a, parts, COUNT_OF(parts), S("")));
}

bool err_invalid_request(Arena *a, Err *err, Str detail) {
    return around(a, err, SIM_INVALID_REQUEST, "The run request is not valid: ", detail, "");
}

bool err_program_not_allowed(Arena *a, Err *err, Str id, Str program, const StrList *allowed) {
    Str list = commas(a, allowed);
    return put(err, SIM_PROGRAM_NOT_ALLOWED,
               str_fmt(a,
                       "`%.*s` is not a program that `%.*s` allows to run. Allowed: %.*s. Call `simulator_info` for "
                       "its usage notes, then run one of the allowed programs.",
                       STR_ARG(program), STR_ARG(id), STR_ARG(list)));
}

#ifdef _WIN32
#define ITS_PROGRAMS "Its programs are:"
#else
#define ITS_PROGRAMS "Its bin/ has:"
#endif
bool err_program_not_found(Arena *a, Err *err, Str id, Str program, const StrList *in_bin) {
    Str list = in_bin->len ? commas(a, in_bin) : S("nothing");
    return put(err, SIM_PROGRAM_NOT_FOUND,
               str_fmt(a,
                       "`%.*s` is not in the environment of `%.*s`. " ITS_PROGRAMS " %.*s. Check the program name; if "
                       "the environment is incomplete, reinstall with `install_simulator` and `force` set to true.",
                       STR_ARG(program), STR_ARG(id), STR_ARG(list)));
}

bool err_too_many_runs(Arena *a, Err *err, size_t max, const StrList *running) {
    Str list = commas(a, running);
    return put(err, SIM_TOO_MANY_RUNS,
               str_fmt(a,
                       "The server already runs %zu simulation(s) at once (%.*s). Wait for one to finish with "
                       "`simulation_status`, or stop one with `cancel_simulation`, then start this run again.",
                       max, STR_ARG(list)));
}

bool err_run_not_found(Arena *a, Err *err, Str id) {
    return put(err, SIM_RUN_NOT_FOUND,
               str_fmt(a, "There is no run `%.*s`. Call `simulation_status` without a run id to list the recent runs.",
                       STR_ARG(id)));
}

bool err_run_not_running(Arena *a, Err *err, Str id, Str state) {
    return put(err, SIM_RUN_NOT_RUNNING,
               str_fmt(a,
                       "Run `%.*s` has already ended (%.*s), so there is nothing to cancel. Its result is in "
                       "`simulation_status`.",
                       STR_ARG(id), STR_ARG(state)));
}

bool err_catalog(Arena *a, Err *err, Str detail) {
    return around(a, err, SIM_CATALOG, "The built-in simulator catalog is invalid: ", detail, "");
}

bool err_data(Arena *a, Err *err, Str what, Str detail) {
    Str parts[] = {S("The data in "), what, S(" is not valid: "), detail};
    return put(err, SIM_DATA, str_join(a, parts, COUNT_OF(parts), S("")));
}

static bool io_error(Arena *a, Err *err, Str what, Str source) {
    Str parts[] = {what, S(": "), source, S(". Check that the store directory is writable by this user.")};
    return put(err, SIM_IO, str_join(a, parts, COUNT_OF(parts), S("")));
}

bool err_io(Arena *a, Err *err, Str what, int errnum) { return io_error(a, err, what, os_error(a, errnum)); }

bool err_io_at(Arena *a, Err *err, Str path, int errnum) {
    return err_io(a, err, str_fmt(a, "Cannot use `%.*s`", STR_ARG(path)), errnum);
}

// A view of the text (there is no arena to join into), so a "\r\n" between two of the kept lines stays as it is.
Str tail_lines(Str text, size_t lines) {
    size_t end = text.len;
    if (end && text.ptr[end - 1] == '\n') {
        end--;
        if (end && text.ptr[end - 1] == '\r') end--;
    }
    size_t from = end;
    for (size_t seen = 0; from > 0; from--)
        if (text.ptr[from - 1] == '\n' && ++seen == lines) break;
    return lines ? str_sub(text, from, end) : str_sub(text, end, end);
}
