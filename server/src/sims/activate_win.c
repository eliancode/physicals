// Activation on Windows: a batch file for cmd.exe that sets what the packages declare and calls their activate.d
// scripts, as rattler writes it.
#include "sims/parts.h"

static bool add_set(Arena *a, Buf *b, Str name, Str value, Err *err) {
    bool ok = name.len > 0;
    for (size_t i = 0; ok && i < name.len; i++) {
        unsigned char c = (unsigned char)name.ptr[i];
        ok = c >= 32 && c != 127 && !strchr("=\"%", c);
    }
    if (!ok) return fail(a, err, SIM_DATA, "`%.*s` cannot name an environment variable", STR_ARG(name));
    // Within the quotes nothing but "%" has a meaning, and values may use that. A quote or a new line would end them.
    for (size_t i = 0; i < value.len; i++)
        if (!value.ptr[i] || strchr("\"\r\n", value.ptr[i]))
            return fail(a, err, SIM_DATA, "the value of `%.*s` cannot be set with cmd.exe", STR_ARG(name));
    buf_fmt(b, "@set \"%.*s=%.*s\"\r\n", STR_ARG(name), STR_ARG(value));
    return true;
}

Str activation_script(Arena *a, Str prefix, const StrMap *base, Err *err) {
    ActivationVars vars = {};
    StrList scripts;
    if (!activation_vars(a, prefix, &vars, err) ||
        !activation_files(a, path_join(a, prefix, S("etc/conda/activate.d")), "bat", &scripts, err))
        return STR_NONE;
    Buf b = {};
    bool ok = add_set(a, &b, S("PATH"), str_fmt(a, "%.*s;%%PATH%%", STR_ARG(env_path(a, prefix))), err) &&
              add_set(a, &b, S("CONDA_SHLVL"), S("1"), err) &&
              add_set(a, &b, S("CONDA_PREFIX"), native_path(a, prefix), err);
    for (size_t i = 0; ok && i < vars.len; i++) {
        Str old = strmap_get(base, vars.items[i].key);
        if (str_is_some(old))
            ok = add_set(a, &b, str_fmt(a, "CONDA_ENV_SHLVL_1_%.*s", STR_ARG(vars.items[i].key)), old, err);
        ok = ok && add_set(a, &b, vars.items[i].key, vars.items[i].value, err);
    }
    list_for(Str, script, &scripts) buf_fmt(&b, "@call \"%.*s\"\r\n", STR_ARG(native_path(a, *script)));
    if (ok) return buf_take(&b, a);
    buf_free(&b);
    return STR_NONE;
}

void activation_run(Arena *a, Str script, ActivationRun *out) {
    *out = (ActivationRun){.file = S("activation.bat"), .record_end = '\n'};
    // 65001 is UTF-8, for what is read from this file and for what `set` prints.
    out->text = str_fmt(a,
                        "@echo off\r\n\"%%SystemRoot%%\\System32\\chcp.com\" 65001 >nul 2>nul\r\nset\r\n"
                        "echo " ACTIVATION_SEPARATOR "\r\n%.*s@echo off\r\necho " ACTIVATION_SEPARATOR "\r\nset\r\n",
                        STR_ARG(script));
    static const char *const words[] = {"cmd.exe", "/d", "/c", ".\\activation.bat"};
    for (size_t i = 0; i < COUNT_OF(words); i++) list_push(a, &out->argv, str_from(words[i]));
}
