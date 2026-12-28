// Conda activation and the smoke check. A program of an engine gets a fixed, small environment plus what the
// environment's activation adds: its own PATH and prefix, the variables its packages declare and whatever its
// activate.d scripts export, found by running them with bash, as rattler does.
#include "sims/parts.h"

#include <ctype.h>
#include <sys/stat.h>

#define COMPONENT "sims"
#define BASE_PATH "/usr/local/bin:/usr/bin:/bin"
#define SEPARATOR "____RATTLER_ENV_START____"
#define ACTIVATION_TIMEOUT_MS (120 * 1000)
#define CHECK_TIMEOUT_MS (120 * 1000)
#define CHECK_TAIL_LINES 20
#define MAX_VARS_BYTES ((size_t)4 * 1024 * 1024)

void sim_base_env(Arena *a, StrMap *out) {
    static const char *const kept[] = {"HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "TERM", "TMPDIR"};
    *out = (StrMap){};
    strmap_set(a, out, S("PATH"), S(BASE_PATH));
    strmap_set(a, out, S("SHELL"), S("/bin/sh"));
    for (size_t i = 0; i < COUNT_OF(kept); i++) {
        Str value = env_get(kept[i]);
        if (str_is_some(value)) strmap_set(a, out, str_from(kept[i]), utf8_lossy(a, value));
    }
}

// ---- the variables the packages declare -----------------------------------------------------------------------------

typedef LIST(StrPair) Vars;

// A variable set again keeps its place in the order.
static void put_var(Arena *a, Vars *vars, Str key, Str value) {
    list_for(StrPair, v, vars) if (str_eq(v->key, key)) {
        v->value = value;
        return;
    }
    list_push(a, vars, (StrPair){key, value});
}

// The files of `dir` that have `ext` (none: all), sorted.
static bool files_of(Arena *a, Str dir, const char *ext, StrList *out, Err *err) {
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
static bool declared_vars(Arena *a, Str prefix, Vars *out, Err *err) {
    StrList files;
    if (!files_of(a, path_join(a, prefix, S("etc/conda/env_vars.d")), nullptr, &files, err)) return false;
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

// ---- the script -----------------------------------------------------------------------------------------------------

// As the shell reads it back. A value with "$" is left to expand.
static void add_quoted(Buf *b, Str value) {
    if (str_find_char(value, '$') >= 0) {
        buf_char(b, '"');
        for (size_t i = 0; i < value.len; i++) {
            if (value.ptr[i] == '"') buf_char(b, '\\');
            buf_char(b, value.ptr[i]);
        }
        buf_char(b, '"');
        return;
    }
    bool plain = value.len > 0, single = true;
    for (size_t i = 0; i < value.len; i++) {
        unsigned char c = (unsigned char)value.ptr[i];
        if (!(c < 128 && isalnum(c)) && !(c && strchr("+-./:@]_", c))) plain = false;
        if (c == '\'' || c == '\\' || c == '^') single = false;
    }
    if (plain) {
        buf_str(b, value);
    } else if (single) {
        buf_char(b, '\'');
        buf_str(b, value);
        buf_char(b, '\'');
    } else {
        buf_char(b, '"');
        for (size_t i = 0; i < value.len; i++) {
            if (value.ptr[i] && strchr("\"\\`", value.ptr[i])) buf_char(b, '\\');
            buf_char(b, value.ptr[i]);
        }
        buf_char(b, '"');
    }
}

static bool add_export(Arena *a, Buf *b, Str name, Str value, Err *err) {
    bool ok = name.len > 0;
    for (size_t i = 0; ok && i < name.len; i++) {
        unsigned char c = (unsigned char)name.ptr[i];
        ok = c >= 32 && c != 127 && c != '=';
    }
    if (!ok) return fail(a, err, SIM_DATA, "`%.*s` cannot name an environment variable", STR_ARG(name));
    buf_fmt(b, "export %.*s=", STR_ARG(name));
    add_quoted(b, value);
    buf_char(b, '\n');
    return true;
}

Str activation_script(Arena *a, Str prefix, const StrMap *base, Err *err) {
    Vars vars = {};
    StrList scripts;
    if (!declared_vars(a, prefix, &vars, err) ||
        !files_of(a, path_join(a, prefix, S("etc/conda/activate.d")), "sh", &scripts, err))
        return STR_NONE;
    Buf b = {};
    Str path = str_fmt(a, "%.*s/bin:${PATH}", STR_ARG(prefix));
    bool ok = add_export(a, &b, S("PATH"), path, err) && add_export(a, &b, S("CONDA_SHLVL"), S("1"), err) &&
              add_export(a, &b, S("CONDA_PREFIX"), prefix, err);
    for (size_t i = 0; ok && i < vars.len; i++) {
        Str old = strmap_get(base, vars.items[i].key);
        if (str_is_some(old))
            ok = add_export(a, &b, str_fmt(a, "CONDA_ENV_SHLVL_1_%.*s", STR_ARG(vars.items[i].key)), old, err);
        ok = ok && add_export(a, &b, vars.items[i].key, vars.items[i].value, err);
    }
    list_for(Str, script, &scripts) {
        buf_str(&b, S(". "));
        add_quoted(&b, *script);
        buf_char(&b, '\n');
    }
    if (ok) return buf_take(&b, a);
    buf_free(&b);
    return STR_NONE;
}

// ---- running it -----------------------------------------------------------------------------------------------------

// The NUL-separated records of `env -0`.
static void parse_env(Arena *a, Str text, StrMap *out) {
    Str rest = text, record;
    while (str_next_split(&rest, '\0', &record)) {
        while (str_starts(record, S("\n"))) record = str_from_pos(record, 1);
        Str key, value;
        if (str_cut(record, S("="), &key, &value) && key.len)
            strmap_set(a, out, utf8_lossy(a, key), utf8_lossy(a, value));
    }
}

// Runs activation with exactly `base` and merges what it added or changed into `env`.
static bool activate(Arena *a, Str prefix, const StrMap *base, StrMap *env, Err *err) {
    Str script = activation_script(a, prefix, base, err);
    if (!str_is_some(script)) return false;
    Str full =
        str_fmt(a, "/usr/bin/env -0\necho " SEPARATOR "\n%.*secho " SEPARATOR "\n/usr/bin/env -0\n", STR_ARG(script));
    Str dir = temp_dir(a, "physical-activate");
    Str file = path_join(a, dir, S("activation.sh"));
    ProcSpec spec = {
        .env = base, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true, .die_with_parent = true};
    list_push(a, &spec.argv, S("bash"));
    list_push(a, &spec.argv, file);
    ProcResult r = {};
    bool ok = file_write(a, file, full, 0600, err) &&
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
    parse_env(a, str_sub(r.out, 0, (size_t)first), &before);
    if (last >= 0) parse_env(a, str_from_pos(rest, (size_t)last + strlen(SEPARATOR)), &after);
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
    strmap_set(a, out, S("PATH"), str_fmt(a, "%.*s/bin:" BASE_PATH, STR_ARG(prefix)));
    strmap_set(a, out, S("CONDA_PREFIX"), str_dup(a, prefix));
    return true;
}

// ---- the smoke check ------------------------------------------------------------------------------------------------

// The environment's copy of `program`, not a system one.
static Str resolve(Arena *a, Str program, const StrMap *env) {
    if (str_find_char(program, '/') >= 0) return program;
    Str dirs = strmap_get(env, S("PATH")), dir;
    while (str_next_split(&dirs, ':', &dir)) {
        Str candidate = path_join(a, dir, program);
        struct stat st;
        if (stat(str_c(a, candidate), &st) == 0 && S_ISREG(st.st_mode)) return candidate;
    }
    return program;
}

bool sim_run_check(Arena *a, Str prefix, const Simulator *e, Cancel *cancel, Str *output, Err *err) {
    StrMap env;
    if (!sim_activated_env(a, prefix, &env, err)) return false;
    Str program = resolve(a, e->check.program, &env);
    ProcSpec spec = {
        .env = &env, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true, .die_with_parent = true};
    list_push(a, &spec.argv, program);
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
