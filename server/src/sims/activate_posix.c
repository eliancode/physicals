// Activation on Linux and macOS: a script for bash, with the text rattler writes.
#include "sims/parts.h"

#include <ctype.h>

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
    ActivationVars vars = {};
    StrList scripts;
    if (!activation_vars(a, prefix, &vars, err) ||
        !activation_files(a, path_join(a, prefix, S("etc/conda/activate.d")), "sh", &scripts, err))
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

void activation_run(Arena *a, Str script, ActivationRun *out) {
    *out = (ActivationRun){.file = S("activation.sh"), .record_end = '\0'};
    out->text = str_fmt(
        a, "/usr/bin/env -0\necho " ACTIVATION_SEPARATOR "\n%.*secho " ACTIVATION_SEPARATOR "\n/usr/bin/env -0\n",
        STR_ARG(script));
    list_push(a, &out->argv, S("bash"));
    list_push(a, &out->argv, out->file);
}
