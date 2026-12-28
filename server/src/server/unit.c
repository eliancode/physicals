// The systemd unit's write access to the project folders and the print log's folder.
//
// The unit mounts the home directory read-only and opens ~/Repos. A folder the person adds to `roots` has to be opened
// too, or every tool that writes there fails. `physical-server allow-roots` writes the configured roots and an enabled
// print log's folder, and nothing else, into a drop-in of the unit. The server cannot do it for itself, since the same
// sandbox keeps it from changing its own unit.
#include "server/server.h"

#include <stdio.h>

#define UNIT "physical-server.service"

static Str show_value(Str show, const char *key) {
    Str rest = show, line;
    while (str_next_line(&rest, &line)) {
        Str name, value;
        if (str_cut(line, S("="), &name, &value) && str_eq(name, str_from(key))) return value;
    }
    return S("");
}

// Without its last slashes, and STR_NONE when nothing but the root is left.
static Str folder(Str path) {
    while (path.len > 1 && path.ptr[path.len - 1] == '/') path.len--;
    return path.len && !str_eq(path, S("/")) ? path : STR_NONE;
}

// systemd separates the paths with spaces and does not mark spaces inside one, so look for whole paths in the text
// instead of splitting it.
static bool is_open(Str open, Str dir) {
    size_t from = 0;
    for (;;) {
        ptrdiff_t at = str_find(str_from_pos(open, from), dir);
        if (at < 0) return false;
        size_t i = from + (size_t)at, end = i + dir.len;
        bool before = i == 0 || open.ptr[i - 1] == ' ' || open.ptr[i - 1] == '-' || open.ptr[i - 1] == '+';
        if (before && (end == open.len || open.ptr[end] == ' ')) return true;
        from = i + 1;
    }
}

static bool below(Str path, Str parent) {
    parent = folder(parent);
    if (!str_is_some(parent)) return str_starts(path, S("/"));
    return str_starts(path, parent) && (path.len == parent.len || path.ptr[parent.len] == '/');
}

void closed_folders(Arena *a, const StrList *folders, StrList *out) {
    static const char *const args[] = {"systemctl", "--user",        "show", UNIT,
                                       "-p",        "LoadState",     "-p",   "ProtectHome",
                                       "-p",        "ProtectSystem", "-p",   "ReadWritePaths"};
    ProcSpec spec = {.in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .die_with_parent = true};
    for (size_t i = 0; i < COUNT_OF(args); i++) list_push(a, &spec.argv, str_from(args[i]));
    ProcResult r;
    Err err = {};
    if (!proc_run(a, spec, (ProcLimits){}, &r, &err)) return;
    Str show = r.out;
    if (!str_eq(show_value(show, "LoadState"), S("loaded"))) return;
    bool strict = str_eq(show_value(show, "ProtectSystem"), S("strict"));
    Str protect_home = show_value(show, "ProtectHome");
    bool home_closed = protect_home.len && !str_eq(protect_home, S("no"));
    Str open = show_value(show, "ReadWritePaths");
    Str home = env_get("HOME");
    if (!home.len) home = S("/");
    list_for(Str, root, folders) {
        bool shut = strict || (home_closed && below(*root, home));
        for (Str dir = folder(*root); shut && str_is_some(dir) && dir.len; dir = folder(path_dir(dir)))
            if (is_open(open, dir)) shut = false;
        if (shut) list_push(a, out, *root);
    }
}

static bool drop_in(Arena *a, const StrList *roots, Str *out, Err *err) {
    Buf b = {};
    buf_str(&b, S("# Written by `physical-server allow-roots` from `roots` and `[print_log]` in server.toml. Change "
                  "them there and run it again.\n[Service]\n"));
    list_for(Str, root, roots) {
        if (!str_starts(*root, S("/")) || str_find_char(*root, '\n') >= 0 || str_find_char(*root, '\r') >= 0) {
            buf_free(&b);
            return fail(a, err, 0, "the root %.*s is not an absolute path", STR_ARG(*root));
        }
        // "-": a folder that does not exist (yet) must not keep the service from starting.
        buf_str(&b, S("ReadWritePaths=\"-"));
        for (size_t i = 0; i < root->len; i++) {
            char c = root->ptr[i];
            if (c == '\\' || c == '"') buf_char(&b, '\\');
            if (c == '%') buf_char(&b, '%');
            buf_char(&b, c);
        }
        buf_str(&b, S("\"\n"));
    }
    *out = buf_take(&b, a);
    return true;
}

static bool cannot(Arena *a, Err *err, const char *verb, Str path, int errnum) {
    Str why = os_error(a, errnum);
    return fail(a, err, 0, "cannot %s %.*s: %.*s", verb, STR_ARG(path), STR_ARG(why));
}

static bool allow_roots(Arena *a, Str config_path, bool *reloaded, Err *err) {
    LoadedConfig loaded;
    if (!config_load(a, config_path, &loaded, err)) return false;
    StrList roots = {};
    config_roots(a, &loaded.config, &roots);
    Err cause = {};
    if (loaded.config.print_log.enabled) {
        // The service can only be given a folder that exists, and cannot make this one itself.
        Str log = config_print_log_folder(a, &loaded.config);
        if (!make_dirs(a, log, 0700, &cause)) return cannot(a, err, "create", log, cause.kind);
        list_push(a, &roots, log);
    }
    Str base = env_get("XDG_CONFIG_HOME");
    if (!base.len) {
        Str home = env_get("HOME");
        base = path_join(a, home.len ? home : S("/"), S(".config"));
    }
    Str dir = path_join(a, base, S("systemd/user/" UNIT ".d"));
    Str file = path_join(a, dir, S("roots.conf"));
    Str text = S("");
    if (!drop_in(a, &roots, &text, err)) return false;
    if (!make_dirs(a, dir, 0777, &cause)) return cannot(a, err, "create", dir, cause.kind);
    if (!file_write(a, file, text, 0666, &cause)) return cannot(a, err, "write", file, cause.kind);

    ProcSpec spec = {.in = FD_INHERIT, .out = FD_INHERIT, .err = FD_INHERIT};
    list_push(a, &spec.argv, S("systemctl"));
    list_push(a, &spec.argv, S("--user"));
    list_push(a, &spec.argv, S("daemon-reload"));
    fflush(stdout);
    Proc p;
    *reloaded = false;
    if (proc_start(a, &spec, &p, &cause)) {
        proc_wait(&p, -1, nullptr);
        *reloaded = p.reaped && p.status == 0;
        proc_close(&p);
    }
    list_for(Str, root, &roots) printf("writable for the service: %.*s\n", STR_ARG(*root));
    if (!*reloaded) {
        fflush(stdout);
        fputs("physical-server: `systemctl --user daemon-reload` failed; run it yourself\n", stderr);
    }
    puts("Restart to apply it: systemctl --user restart physical-server");
    return true;
}

// Open the configured roots to the installed service. Takes effect when the service starts next.
int command_allow_roots(Str config_path) {
    Arena *a = arena_new();
    Err err = {};
    bool reloaded = false;
    bool ok = allow_roots(a, config_path, &reloaded, &err);
    if (!ok) fprintf(stderr, "physical-server: %.*s\n", STR_ARG(err.msg));
    arena_free(a);
    return ok && reloaded ? 0 : 1;
}
