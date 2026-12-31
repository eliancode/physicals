// Conda activation and the smoke check. A program of an engine gets a fixed, small environment plus what the
// environment's activation adds: its own PATH and prefix, the variables its packages declare and whatever its
// activate.d scripts export, found by running them, as rattler does (activate_posix.c, activate_win.c).
#include "sims/parts.h"

#include <ctype.h>
#include <sys/stat.h>

#define COMPONENT "sims"
#define SEPARATOR ACTIVATION_SEPARATOR
#define ACTIVATION_TIMEOUT_MS (120 * 1000)
#define CHECK_TIMEOUT_MS (120 * 1000)
#define CHECK_TAIL_LINES 20
#define MAX_VARS_BYTES ((size_t)4 * 1024 * 1024)

void sim_base_env(Arena *a, StrMap *out) {
    *out = (StrMap){};
#ifdef _WIN32
    // What programs there cannot do without, or ask for where things are.
    static const char *const kept[] = {"SystemRoot",
                                       "SystemDrive",
                                       "windir",
                                       "ComSpec",
                                       "PATHEXT",
                                       "TEMP",
                                       "TMP",
                                       "OS",
                                       "NUMBER_OF_PROCESSORS",
                                       "PROCESSOR_ARCHITECTURE",
                                       "PROCESSOR_IDENTIFIER",
                                       "USERNAME",
                                       "USERPROFILE",
                                       "HOMEDRIVE",
                                       "HOMEPATH",
                                       "APPDATA",
                                       "LOCALAPPDATA",
                                       "ProgramData",
                                       "ProgramFiles",
                                       "ProgramFiles(x86)",
                                       "ProgramW6432",
                                       "CommonProgramFiles",
                                       "LANG",
                                       "LC_ALL"};
    Str windows = env_get("SystemRoot");
    if (!str_is_some(windows)) windows = S("C:\\Windows");
    strmap_set(
        a, out, S("PATH"),
        str_fmt(a, "%.*s\\System32;%.*s;%.*s\\System32\\Wbem", STR_ARG(windows), STR_ARG(windows), STR_ARG(windows)));
    strmap_set(a, out, S("PYTHONUTF8"), S("1")); // what a script prints is read as UTF-8 here
#else
    static const char *const kept[] = {"HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "TERM", "TMPDIR"};
    strmap_set(a, out, S("PATH"), S("/usr/local/bin:/usr/bin:/bin"));
    strmap_set(a, out, S("SHELL"), S("/bin/sh"));
#endif
    for (size_t i = 0; i < COUNT_OF(kept); i++) {
        Str value = env_get(kept[i]);
        if (str_is_some(value)) strmap_set(a, out, str_from(kept[i]), utf8_lossy(a, value));
    }
}

// ---- the variables the packages declare -----------------------------------------------------------------------------

// A variable set again keeps its place in the order.
static void put_var(Arena *a, ActivationVars *vars, Str key, Str value) {
    list_for(StrPair, v, vars) if (str_eq(v->key, key)) {
        v->value = value;
        return;
    }
    list_push(a, vars, (StrPair){key, value});
}

bool activation_files(Arena *a, Str dir, const char *ext, StrList *out, Err *err) {
    *out = (StrList){};
    if (!dir_exists(dir)) return true;
    StrList names;
    if (!list_dir(a, dir, &names, err)) return false;
    list_for(Str, name, &names) {
        Str path = path_join(a, dir, *name);
        if (ext && !str_eq(path_ext(path), str_from(ext))) continue;
        struct stat st;
        if (stat(str_c(a, path), &st) == 0 && S_ISREG(st.st_mode)) list_push(a, out, path);
    }
    return true;
}

static bool read_json(Arena *a, Str path, Json *out, Err *err) {
    Str text;
    return file_read(a, path, MAX_VARS_BYTES, &text, err) && json_parse(a, text, out, err);
}

// etc/conda/env_vars.d/*.json, then conda-meta/state, whose names are made upper case.
bool activation_vars(Arena *a, Str prefix, ActivationVars *out, Err *err) {
    StrList files;
    if (!activation_files(a, path_join(a, prefix, S("etc/conda/env_vars.d")), nullptr, &files, err)) return false;
    list_for(Str, file, &files) {
        Json v;
        if (!read_json(a, *file, &v, err)) return false;
        if (!json_is(&v, J_OBJ)) return fail(a, err, SIM_DATA, "%.*s does not hold a JSON object", STR_ARG(*file));
        for (size_t i = 0; i < v.obj.len; i++)
            if (json_is(&v.obj.fields[i].value, J_STR)) put_var(a, out, v.obj.fields[i].key, v.obj.fields[i].value.s);
    }
    Str state = path_join(a, prefix, S("conda-meta/state"));
    if (!file_exists(state)) return true;
    Json v;
    if (!read_json(a, state, &v, err)) return false;
    const Json *vars = json_get(&v, "env_vars");
    if (!json_is(vars, J_OBJ)) return fail(a, err, SIM_DATA, "%.*s has no object env_vars", STR_ARG(state));
    for (size_t i = 0; i < vars->obj.len; i++) {
        if (!json_is(&vars->obj.fields[i].value, J_STR)) continue;
        Str key = str_dup(a, vars->obj.fields[i].key);
        char *upper = str_c(a, key);
        for (size_t c = 0; c < key.len; c++) upper[c] = (char)toupper((unsigned char)upper[c]);
        put_var(a, out, (Str){upper, key.len}, vars->obj.fields[i].value.s);
    }
    return true;
}

// ---- running it -----------------------------------------------------------------------------------------------------

// The records of `env -0`, or the lines of cmd.exe's `set`.
static void parse_env(Arena *a, Str text, char end, StrMap *out) {
    Str rest = text, record;
    while (str_next_split(&rest, end, &record)) {
        while (str_starts(record, S("\n"))) record = str_from_pos(record, 1);
        if (end == '\n' && str_ends(record, S("\r"))) record = str_sub(record, 0, record.len - 1);
        Str key, value;
        if (str_cut(record, S("="), &key, &value) && key.len)
            strmap_set(a, out, utf8_lossy(a, key), utf8_lossy(a, value));
    }
}

// Runs activation with exactly `base` and merges what it added or changed into `env`.
static bool activate(Arena *a, Str prefix, const StrMap *base, StrMap *env, Err *err) {
    Str script = activation_script(a, prefix, base, err);
    if (!str_is_some(script)) return false;
    ActivationRun run;
    activation_run(a, script, &run);
    Str dir = temp_dir(a, "physical-activate");
    ProcSpec spec = {.argv = run.argv,
                     .cwd = dir,
                     .env = base,
                     .in = FD_NULL,
                     .out = FD_PIPE,
                     .err = FD_PIPE,
                     .own_group = true,
                     .die_with_parent = true};
    ProcResult r = {};
    bool ok = file_write(a, path_join(a, dir, run.file), run.text, 0600, err) &&
              proc_run(a, spec, (ProcLimits){.timeout_ms = ACTIVATION_TIMEOUT_MS}, &r, err);
    remove_tree(a, dir, nullptr);
    if (!ok) return false;
    if (r.timed_out || r.exit_code != 0)
        return fail(a, err, SIM_OTHER, "the activation script %s: %.*s", r.timed_out ? "did not finish" : "failed",
                    STR_ARG(tail_lines(utf8_lossy(a, r.err), 5)));
    ptrdiff_t first = str_find(r.out, S(SEPARATOR));
    if (first < 0) return fail(a, err, SIM_OTHER, "the activation script printed no environment");
    Str rest = str_from_pos(r.out, (size_t)first + strlen(SEPARATOR));
    ptrdiff_t last = -1, next;
    for (size_t at = 0; (next = str_find(str_from_pos(rest, at), S(SEPARATOR))) >= 0;) {
        last = (ptrdiff_t)at + next;
        at = (size_t)last + strlen(SEPARATOR);
    }
    StrMap before = {}, after = {};
    parse_env(a, str_sub(r.out, 0, (size_t)first), run.record_end, &before);
    if (last >= 0) parse_env(a, str_from_pos(rest, (size_t)last + strlen(SEPARATOR)), run.record_end, &after);
    list_for(StrPair, v, &after) {
        Str old = strmap_get(&before, v->key);
        if (!str_is_some(old) || !str_eq(old, v->value)) strmap_set(a, env, v->key, v->value);
    }
    return true;
}

bool sim_activated_env(Arena *a, Str prefix, StrMap *out, Err *err) {
    StrMap base;
    sim_base_env(a, &base);
    sim_base_env(a, out);
    Err why = {};
    if (activate(a, prefix, &base, out, &why)) return true;
    log_warn("activation of %.*s failed, using PATH only: %.*s", STR_ARG(prefix), STR_ARG(why.msg));
    sim_base_env(a, out);
    strmap_set(a, out, S("PATH"),
               str_fmt(a, "%.*s" PATH_SEP "%.*s", STR_ARG(env_path(a, prefix)), STR_ARG(strmap_get(&base, S("PATH")))));
    strmap_set(a, out, S("CONDA_PREFIX"), native_path(a, prefix));
    return true;
}

// ---- the smoke check ------------------------------------------------------------------------------------------------

// The words that start `program`: the environment's copy, else one on PATH.
static StrList resolve(Arena *a, Str prefix, Str program, const StrMap *env) {
    StrList argv;
    if (str_find_char(program, '/') < 0 && env_program(a, prefix, program, &argv)) return argv;
    argv = (StrList){};
    Str found = find_program(a, program, strmap_get(env, S("PATH")));
    list_push(a, &argv, str_is_some(found) ? found : program);
    return argv;
}

bool sim_run_check(Arena *a, Str prefix, const Simulator *e, Cancel *cancel, Str *output, Err *err) {
    StrMap env;
    if (!sim_activated_env(a, prefix, &env, err)) return false;
    ProcSpec spec = {.argv = resolve(a, prefix, e->check.program, &env),
                     .env = &env,
                     .in = FD_NULL,
                     .out = FD_PIPE,
                     .err = FD_PIPE,
                     .own_group = true,
                     .die_with_parent = true};
    Str program = spec.argv.items[0];
    list_for(Str, arg, &e->check.args) list_push(a, &spec.argv, *arg);
    ProcResult r = {};
    Err why = {};
    Str text;
    bool passed = false;
    if (!proc_run(a, spec, (ProcLimits){.timeout_ms = CHECK_TIMEOUT_MS, .cancel = cancel}, &r, &why)) {
        text = str_fmt(a, "`%.*s` could not be started: %.*s", STR_ARG(program), STR_ARG(os_error(a, why.kind)));
    } else if (r.timed_out || r.cancelled) {
        text =
            str_fmt(a, "`%.*s` did not finish within %d s and was stopped", STR_ARG(program), CHECK_TIMEOUT_MS / 1000);
    } else {
        Str parts[] = {utf8_lossy(a, r.out), utf8_lossy(a, r.err)};
        text = str_join(a, parts, COUNT_OF(parts), S(""));
        passed = str_has(text, e->check.expect);
    }
    if (!passed) return err_check_failed(a, err, e->id, tail_lines(text, CHECK_TAIL_LINES));
    *output = text;
    return true;
}
