// Where things are in an environment. Conda lays one out differently on Windows: python.exe at the top, libraries and
// their programs in Library/, the programs of Python packages in Scripts/.
#include "sims/parts.h"

#ifdef _WIN32
// In the order conda has them on PATH; "" is the environment's folder itself.
static const char *const BINS[] = {"", "Library/mingw-w64/bin", "Library/usr/bin", "Library/bin", "Scripts", "bin"};
#define PYTHON "python.exe"
#else
static const char *const BINS[] = {"bin"};
#define PYTHON "bin/python"
#endif

static Str bin(Arena *a, Str prefix, size_t i) { return BINS[i][0] ? path_join(a, prefix, str_from(BINS[i])) : prefix; }

Str native_path(Arena *a, Str path) {
#ifdef _WIN32
    return str_replace(a, path, S("/"), S("\\"));
#else
    return str_dup(a, path);
#endif
}

Str env_path(Arena *a, Str prefix) {
    Str dirs[COUNT_OF(BINS)];
    for (size_t i = 0; i < COUNT_OF(BINS); i++) dirs[i] = native_path(a, bin(a, prefix, i));
    return str_join(a, dirs, COUNT_OF(dirs), S(PATH_SEP));
}

Str env_python(Arena *a, Str prefix) { return path_join(a, prefix, S(PYTHON)); }

static bool is_program(Arena *a, Str path) {
    struct stat st;
    return stat(str_c(a, path), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111);
}

bool env_program(Arena *a, Str prefix, Str name, StrList *argv) {
    *argv = (StrList){};
    for (size_t i = 0; i < COUNT_OF(BINS); i++) {
        Str path = str_fmt(a, "%.*s/%.*s" EXE, STR_ARG(bin(a, prefix, i)), STR_ARG(name));
        if (!is_program(a, path)) continue;
        list_push(a, argv, path);
        return true;
    }
#ifdef _WIN32
    // The command of a Python package. Conda and pip put a small program beside each such script to start it; here the
    // script itself is run.
    Str script = str_fmt(a, "%.*s/" ENV_SCRIPTS "%.*s" SCRIPT_END, STR_ARG(prefix), STR_ARG(name));
    if (file_exists(script)) {
        list_push(a, argv, env_python(a, prefix));
        list_push(a, argv, script);
        return true;
    }
#endif
    return false;
}

void env_programs(Arena *a, Str prefix, size_t max, StrList *out) {
    *out = (StrList){};
    for (size_t i = 0; i < COUNT_OF(BINS); i++) {
        Str dir = bin(a, prefix, i);
        StrList names;
        if (!list_dir(a, dir, &names, nullptr)) continue;
        list_for(Str, name, &names) {
            if (out->len == max) return;
            Str shown = utf8_lossy(a, *name);
#ifdef _WIN32
            if (str_ends(shown, S(SCRIPT_END)))
                shown = str_sub(shown, 0, shown.len - strlen(SCRIPT_END));
            else if (str_ends(shown, S(EXE)))
                shown = str_sub(shown, 0, shown.len - strlen(EXE));
            else
                continue;
            if (strlist_has(out, shown)) continue;
#else
            if (!is_program(a, path_join(a, dir, *name))) continue;
#endif
            list_push(a, out, shown);
        }
    }
}
